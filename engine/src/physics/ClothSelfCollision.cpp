#include "shinkou/physics/ClothSurface.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace shinkou::physics {
namespace {
using math::Vec3;
using Index = std::uint32_t;
constexpr Index empty = std::numeric_limits<Index>::max();

// Return barycentric weights as well as the closest point. A collapsed face
// falls back to its segments. The area threshold is relative to edge length.
Vec3 closest_weights(Vec3 p, Vec3 ab, Vec3 ac, Vec3 normal, float normal2) {
    const auto bc = ac - ab;
    const float edge2 = std::max({math::LengthSquared(ab), math::LengthSquared(ac),
                                  math::LengthSquared(bc)});
    if (normal2 > 1.e-12f * edge2 * edge2) {
        const float v = math::Dot(math::Cross(p, ac), normal) / normal2;
        const float w = math::Dot(math::Cross(ab, p), normal) / normal2;
        const float u = 1.f - v - w;
        if (u >= 0 && v >= 0 && w >= 0)
            return {u, v, w};
    }
    Vec3 result{1, 0, 0};
    float best = math::LengthSquared(p);
    const auto edge = [&](Vec3 offset, Vec3 axis, unsigned i, unsigned j) {
        const float l2 = math::LengthSquared(axis);
        if (!(l2 > 0))
            return;
        const float t = math::Clamp01(math::Dot(offset, axis) / l2);
        const float d2 = math::LengthSquared(offset - axis * t);
        if (d2 < best) {
            best = d2;
            result = {};
            result[i] = 1.f - t;
            result[j] = t;
        }
    };
    edge(p, ab, 0, 1);
    edge(p, ac, 0, 2);
    edge(p - ab, bc, 1, 2);
    return result;
}

// Clamping collapses extreme coordinates into boundary cells, so no finite
// point is dropped and neither conversion nor the inclusive loops overflow.
int cell(float coordinate, float inverseWidth) {
    constexpr float limit = 67108864.f;
    const float scaled = std::min(limit, std::max(-limit, coordinate * inverseWidth));
    const int i = static_cast<int>(scaled);
    return i - int(scaled < float(i));
}

Index hash_cell(int x, int y, int z) {
    return Index(x) * 73856093u ^ Index(y) * 19349663u ^ Index(z) * 83492791u;
}

template <class Grid>
void insert_point(Grid &grid, std::vector<Index> &heads, Index i, Vec3 p, float inverseWidth) {
    auto &entry = grid[i];
    entry = {cell(p.x, inverseWidth), cell(p.y, inverseWidth), cell(p.z, inverseWidth), empty};
    auto &head = heads[hash_cell(entry.x, entry.y, entry.z) & (heads.size() - 1)];
    entry.next = head;
    head = i;
}

// A full scan bounds the cost for unusually long primitives. Return true
// if that scan already visited all items, including any outside the grid.
template <class Grid, class Test>
bool query_grid(const Grid &grid, const std::vector<Index> &heads, Vec3 lo, Vec3 hi,
                float inverseWidth, std::size_t count, const Test &test) {
    const int x0 = cell(lo.x, inverseWidth), x1 = cell(hi.x, inverseWidth);
    const int y0 = cell(lo.y, inverseWidth), y1 = cell(hi.y, inverseWidth);
    const int z0 = cell(lo.z, inverseWidth), z1 = cell(hi.z, inverseWidth);
    if (double(x1 - x0 + 1) * (y1 - y0 + 1) * (z1 - z0 + 1) > double(count)) {
        for (Index i = 0; i < count; ++i)
            test(i);
        return true;
    }
    for (int z = z0; z <= z1; ++z)
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                auto i = heads[hash_cell(x, y, z) & (heads.size() - 1)];
                while (i != empty) {
                    const auto &entry = grid[i];
                    if (entry.x == x && entry.y == y && entry.z == z)
                        test(i);
                    i = entry.next;
                }
            }
    return false;
}

// At coincidence use the previous side. If both frames coincide, choose a
// stable sign independent of winding. A collapsed face or parallel pair can
// still use a perpendicular to its surviving edge.
Vec3 contact_normal(Vec3 normal, Vec3 axis, Vec3 priorDelta, bool negative) {
    const float n2 = math::LengthSquared(normal);
    if (!(n2 > 0 && std::isfinite(n2))) {
        const bool useY = axis.y * axis.y < .8f * math::LengthSquared(axis);
        normal = math::Cross(axis, useY ? Vec3{0, 1, 0} : Vec3{1, 0, 0});
    }
    const float length = math::Length(normal);
    normal = length > 0 ? normal * (1.f / length) : Vec3{0, 0, 1};
    const float prior = math::Dot(priorDelta, normal);
    if (prior < 0)
        return -normal;
    if (prior == 0) {
        const float dominant = std::abs(normal.x) > std::abs(normal.y) ? normal.x : normal.y;
        const float sign = std::abs(dominant) > std::abs(normal.z) ? dominant : normal.z;
        if ((sign < 0) != negative)
            return -normal;
    }
    return normal;
}
} // namespace

void ClothSurface::prepare_self_collision() {
    // Include pinned edges and zero-rest edges, both absent from the stretch
    // constraints. This one-ring exclusion prevents a face repelling its seam.
    neighborOffsets_.assign(nodes_.size() + 1, 0);
    for (auto i : triangles_)
        neighborOffsets_[i + 1] += 2;
    std::partial_sum(neighborOffsets_.begin(), neighborOffsets_.end(), neighborOffsets_.begin());
    neighbors_.resize(neighborOffsets_.back());
    for (std::size_t f = 0; f < triangles_.size(); f += 3) {
        for (unsigned j = 0; j < 3; ++j) {
            const auto i = triangles_[f + j];
            neighbors_[neighborOffsets_[i]++] = triangles_[f + (j + 1) % 3];
            neighbors_[neighborOffsets_[i]++] = triangles_[f + (j + 2) % 3];
        }
    }
    std::move_backward(neighborOffsets_.begin(), neighborOffsets_.end() - 1, neighborOffsets_.end());
    neighborOffsets_.front() = 0;
    maxThickness_ = 0;
    for (const auto &node : nodes_)
        maxThickness_ = std::max(maxThickness_, node.thickness);
    // Two typical edges per cell keep triangle queries short without letting
    // one outlier determine the resolution of the entire sheet.
    std::vector<float> lengths;
    lengths.reserve(edges_.size());
    for (const auto &e : edges_)
        lengths.push_back(e.limit);
    auto median = lengths.begin() + lengths.size() / 2;
    std::nth_element(lengths.begin(), median, lengths.end());
    gridWidth_ = 2.f * std::max(*median, maxThickness_);
    gridPoints_.resize(nodes_.size());
    std::size_t capacity = 1;
    while (capacity < nodes_.size() * 2)
        capacity *= 2;
    gridHeads_.resize(capacity);
}

void ClothSurface::project_vertex_face(Index i, Index a, Index b, Index c) {
    for (auto k = neighborOffsets_[i]; k < neighborOffsets_[i + 1]; ++k) {
        const auto j = neighbors_[k];
        if (j == a || j == b || j == c)
            return;
    }
    if (!measuring_ || !report_.layers.measured)
        ++report_.selfCandidates;
    if (sweepSelf_)
        sweep_self(i, a, b, c, false);
    const auto ab = positions_[b] - positions_[a], ac = positions_[c] - positions_[a];
    const auto p = positions_[i] - positions_[a];
    // Quartic area tests can overflow or underflow even with finite edges.
    // Rescale extreme faces only. Position correction stays in model space.
    const float extent2 = std::max(math::LengthSquared(ab), math::LengthSquared(ac));
    float scale = 1.f;
    if (extent2 > 1.e16f || (extent2 > 0.f && extent2 < 1.e-16f)) {
        const float extent = std::max(math::Length(ab), math::Length(ac));
        if (extent > 0 && std::isfinite(extent))
            scale = 1.f / extent;
    }
    Vec3 normal = math::Cross(ab * scale, ac * scale);
    const float normal2 = math::LengthSquared(normal);
    const auto w = closest_weights(p * scale, ab * scale, ac * scale, normal, normal2);
    const float margin = nodes_[i].thickness + nodes_[a].thickness * w.x +
                         nodes_[b].thickness * w.y + nodes_[c].thickness * w.z;
    const auto d = p - (ab * w.y + ac * w.z);
    const float d2 = math::LengthSquared(d);
    if (!(d2 < margin * margin) && !(measuring_ && d2 == margin * margin))
        return;
    const float wi = nodes_[i].mobility;
    const Vec3 scaled{nodes_[a].mobility * w.x, nodes_[b].mobility * w.y, nodes_[c].mobility * w.z};
    const float denominator = wi + math::Dot(scaled, w);
    if (!(denominator > 0) && !measuring_)
        return;
    const float distance = std::sqrt(d2);
    if (distance > margin * 1.e-6f) {
        normal = d * (1.f / distance);
    } else {
        const Vec3 axis = math::LengthSquared(ab) > math::LengthSquared(ac) ? ab : ac;
        normal = contact_normal(normal, axis, previous_[i] - previous_[a], i < std::min({a, b, c}));
    }
    // Gradient weights are squared in the effective inverse mass. Cap a
    // single displacement at one margin near a nearly fixed triangle corner.
    const float depth = margin - distance;
    if (measuring_) {
        auto &r = report_.layers;
        r.depth = std::max(r.depth, depth);
        r.facePairs += depth > r.tolerance;
        if (refinementPasses_ && denominator > 0)
            contactPlanes_.push_back({{i, a, b, c}, {1, -w.x, -w.y, -w.z}, normal, margin, {}});
        return;
    }
    const float largest = std::max({wi, scaled.x, scaled.y, scaled.z});
    const auto correction = normal * std::min(depth * (largest / denominator), margin);
    positions_[i] += correction * (wi / largest);
    positions_[a] -= correction * (scaled.x / largest);
    positions_[b] -= correction * (scaled.y / largest);
    positions_[c] -= correction * (scaled.z / largest);
    ++report_.selfContacts;
    report_.selfDepth = std::max(report_.selfDepth, depth);
}

void ClothSurface::project_self_collision() {
    // Store every point once, including pins (a mobile triangle can hit a pin).
    // Rebuild for each pass, reusing O(vertices) storage even for dense folds.
    std::fill(gridHeads_.begin(), gridHeads_.end(), empty);
    sweepWidth_ = gridWidth_;
    if (sweepSelf_) {
        // Increase cell width for coherent fast motion. Excluding a bounded
        // tail keeps one outlier from degrading every query to a full scan.
        const auto span = [&](Index i) {
            const auto d = positions_[i] - previous_[i];
            return std::max({std::abs(d.x), std::abs(d.y), std::abs(d.z)});
        };
        fastPoints_.clear();
        fastPoints_.reserve(positions_.size());
        for (Index i = 0; i < positions_.size(); ++i)
            if (span(i) > gridWidth_)
                fastPoints_.push_back(i);
        constexpr unsigned tail = 32;
        if (fastPoints_.size() > tail) {
            auto limit = fastPoints_.end() - tail - 1;
            std::nth_element(fastPoints_.begin(), limit, fastPoints_.end(),
                             [&](Index a, Index b) { return span(a) < span(b); });
            sweepWidth_ = span(*limit);
        }
    }
    const float inverseWidth = 1.f / sweepWidth_;
    Vec3 pointReach{};
    fastPoints_.clear();
    if (!sweepSelf_) {
        for (Index i = 0; i < positions_.size(); ++i)
            insert_point(gridPoints_, gridHeads_, i, positions_[i], inverseWidth);
    } else {
        // Bound the swept segments by their midpoints. Isolate exceptional
        // motions so one fast vertex cannot inflate every triangle query.
        for (Index i = 0; i < positions_.size(); ++i) {
            const auto a = previous_[i], b = positions_[i];
            const auto center = a * .5f + b * .5f;
            const auto span = b - a;
            if (std::max({std::abs(span.x), std::abs(span.y), std::abs(span.z)}) > 2 * sweepWidth_) {
                fastPoints_.push_back(i);
                continue;
            }
            insert_point(gridPoints_, gridHeads_, i, center, inverseWidth);
            for (unsigned k = 0; k < 3; ++k)
                pointReach[k] = std::max({pointReach[k], std::abs(a[k] - center[k]),
                                          std::abs(b[k] - center[k])});
        }
    }
    for (std::size_t f = 0; f < triangles_.size(); f += 3) {
        const auto a = triangles_[f], b = triangles_[f + 1], c = triangles_[f + 2];
        if (a == b || a == c || b == c)
            continue;
        const auto pa = positions_[a], pb = positions_[b], pc = positions_[c];
        Vec3 lo{std::min({pa.x, pb.x, pc.x}), std::min({pa.y, pb.y, pc.y}),
                      std::min({pa.z, pb.z, pc.z})};
        Vec3 hi{std::max({pa.x, pb.x, pc.x}), std::max({pa.y, pb.y, pc.y}),
                      std::max({pa.z, pb.z, pc.z})};
        if (sweepSelf_) {
            for (unsigned k = 0; k < 3; ++k) {
                lo[k] = std::min({lo[k], previous_[a][k], previous_[b][k], previous_[c][k]});
                hi[k] = std::max({hi[k], previous_[a][k], previous_[b][k], previous_[c][k]});
            }
        }
        const float radius = std::max({nodes_[a].thickness, nodes_[b].thickness, nodes_[c].thickness});
        const float padding = radius + maxThickness_;
        const bool fixed = nodes_[a].mobility + nodes_[b].mobility + nodes_[c].mobility == 0;
        const auto test = [&](Index i) {
            if (i == a || i == b || i == c || (fixed && !nodes_[i].mobility))
                return;
            const float r = radius + nodes_[i].thickness;
            const auto p = positions_[i];
            if (sweepSelf_) {
                for (unsigned k = 0; k < 3; ++k)
                    if (std::min(p[k], previous_[i][k]) > hi[k] + r ||
                        std::max(p[k], previous_[i][k]) < lo[k] - r)
                        return;
            } else if (p.x < lo.x - r || p.x > hi.x + r || p.y < lo.y - r || p.y > hi.y + r ||
                       p.z < lo.z - r || p.z > hi.z + r)
                return;
            project_vertex_face(i, a, b, c);
        };
        const auto pad = pointReach + Vec3{padding, padding, padding};
        if (!query_grid(gridPoints_, gridHeads_, lo - pad, hi + pad, inverseWidth, nodes_.size(), test))
            for (auto i : fastPoints_)
                test(i);
    }
    if (selfEdgeEnabled_)
        project_self_edges();
}

void ClothSurface::project_edge_pair(Index a, Index b, Index c, Index d) {
    for (const auto i : {a, b})
        for (auto k = neighborOffsets_[i]; k < neighborOffsets_[i + 1]; ++k)
            if (neighbors_[k] == c || neighbors_[k] == d)
                return;
    if (!measuring_ || !report_.layers.measured)
        ++report_.selfEdgeCandidates;
    if (sweepSelf_)
        sweep_self(a, b, c, d, true);
    const auto u = positions_[b] - positions_[a], v = positions_[d] - positions_[c];
    const auto offset = positions_[a] - positions_[c];
    // The segment determinant can lose nearly all of its bits on close folds.
    const auto dot = [](Vec3 x, Vec3 y) {
        return double(x.x) * y.x + double(x.y) * y.y + double(x.z) * y.z;
    };
    const double uu = dot(u, u), uv = dot(u, v), vv = dot(v, v);
    if (!(uu > 0 && vv > 0))
        return;
    const double du = dot(offset, u), dv = dot(offset, v);
    const double det = uu * vv - uv * uv;
    const bool parallel = det <= 1.e-12 * uu * vv;
    double s;
    if (!parallel) {
        s = (uv * dv - vv * du) / det;
    } else {
        // Parallel segments have no unique closest pair. Choose the middle
        // of their overlap, keeping forces away from coincident endpoints.
        const double from = -du / uu, to = (uv - du) / uu;
        const double lo = std::max(0., std::min(from, to));
        const double hi = std::min(1., std::max(from, to));
        if (lo >= hi)
            return;
        s = (lo + hi) * .5;
    }
    const double t = (dv + uv * s) / vv;
    if (!(s > 0 && s < 1 && t > 0 && t < 1))
        return; // Endpoints are covered by vertex/face projection.
    const float x = float(s), y = float(t);
    const float margin = math::Lerp(nodes_[a].thickness, nodes_[b].thickness, x) +
                         math::Lerp(nodes_[c].thickness, nodes_[d].thickness, y);
    const Vec3 delta = offset + u * x - v * y;
    const float d2 = math::LengthSquared(delta);
    if (!(d2 < margin * margin) && !(measuring_ && d2 == margin * margin))
        return;
    const float wa = nodes_[a].mobility * (1 - x), wb = nodes_[b].mobility * x;
    const float wc = nodes_[c].mobility * (1 - y), wd = nodes_[d].mobility * y;
    const float denominator = wa * (1 - x) + wb * x + wc * (1 - y) + wd * y;
    if (!(denominator > 0) && !measuring_)
        return;
    const float distance = std::sqrt(d2);
    Vec3 normal;
    if (distance > margin * 1.e-6f) {
        normal = delta * (1.f / distance);
    } else {
        const auto prior = math::Lerp(previous_[a], previous_[b], x) -
                           math::Lerp(previous_[c], previous_[d], y);
        const auto axis = u * float(1. / std::sqrt(uu));
        const auto crossed = parallel ? Vec3{} : math::Cross(axis, v * float(1. / std::sqrt(vv)));
        normal = contact_normal(crossed, axis, prior, a > c);
    }
    const float depth = margin - distance;
    if (measuring_) {
        auto &r = report_.layers;
        r.depth = std::max(r.depth, depth);
        r.edgePairs += depth > r.tolerance;
        if (refinementPasses_ && denominator > 0)
            contactPlanes_.push_back({{a, b, c, d}, {1 - x, x, y - 1, -y}, normal, margin, {}});
        return;
    }
    const float largest = std::max({wa, wb, wc, wd});
    const auto correction = normal * std::min(depth * (largest / denominator), margin);
    positions_[a] += correction * (wa / largest);
    positions_[b] += correction * (wb / largest);
    positions_[c] -= correction * (wc / largest);
    positions_[d] -= correction * (wd / largest);
    ++report_.selfEdgeContacts;
    report_.selfEdgeDepth = std::max(report_.selfEdgeDepth, depth);
}

void ClothSurface::project_self_edges() {
    if (selfEdges_.empty()) {
        // Extract unique edges from the complete one-ring, including fixed
        // edges absent from the stretch solver. Build only on first use.
        for (Index i = 0; i < nodes_.size(); ++i) {
            auto first = neighbors_.begin() + neighborOffsets_[i];
            auto end = neighbors_.begin() + neighborOffsets_[i + 1];
            std::sort(first, end);
            for (auto j = first; j != end; ++j)
                if (*j > i && (j == first || *j != *(j - 1)))
                    selfEdges_.push_back({i, *j, {}, {}});
        }
        longEdges_.reserve(selfEdges_.size());
        gridPoints_.resize(std::max(gridPoints_.size(), selfEdges_.size()));
        auto capacity = gridHeads_.size();
        while (capacity < selfEdges_.size() * 2)
            capacity *= 2;
        gridHeads_.resize(capacity);
    }
    // Reuse the point grid after the face pass. Each midpoint is inserted
    // once, after its query. Expand queries by the largest half extent seen
    // on each axis, handling unusually long edges outside the grid.
    std::fill(gridHeads_.begin(), gridHeads_.end(), empty);
    const float inverseWidth = 1.f / sweepWidth_;
    longEdges_.clear();
    Vec3 reach{};
    for (Index i = 0; i < selfEdges_.size(); ++i) {
        auto &e = selfEdges_[i];
        const auto a = positions_[e.a], b = positions_[e.b];
        const float r = std::max(nodes_[e.a].thickness, nodes_[e.b].thickness);
        for (unsigned k = 0; k < 3; ++k) {
            e.lo[k] = std::min(a[k], b[k]) - r;
            e.hi[k] = std::max(a[k], b[k]) + r;
            if (sweepSelf_) {
                e.lo[k] = std::min(e.lo[k], std::min(previous_[e.a][k], previous_[e.b][k]) - r);
                e.hi[k] = std::max(e.hi[k], std::max(previous_[e.a][k], previous_[e.b][k]) + r);
            }
        }
        const bool fixed = nodes_[e.a].mobility + nodes_[e.b].mobility == 0;
        const auto test = [&](Index j) {
            const auto &other = selfEdges_[j];
            if (e.a == other.a || e.a == other.b || e.b == other.a || e.b == other.b ||
                e.lo.x > other.hi.x || e.hi.x < other.lo.x ||
                e.lo.y > other.hi.y || e.hi.y < other.lo.y ||
                e.lo.z > other.hi.z || e.hi.z < other.lo.z ||
                (fixed && nodes_[other.a].mobility + nodes_[other.b].mobility == 0))
                return;
            project_edge_pair(e.a, e.b, other.a, other.b);
        };
        const auto span = e.hi - e.lo;
        if (std::max({span.x, span.y, span.z}) > 2 * sweepWidth_) {
            for (Index j = 0; j < i; ++j)
                test(j);
            longEdges_.push_back(i);
            continue;
        }
        if (!query_grid(gridPoints_, gridHeads_, e.lo - reach, e.hi + reach, inverseWidth, i, test))
            for (auto j : longEdges_)
                test(j);
        const auto center = e.lo * .5f + e.hi * .5f;
        insert_point(gridPoints_, gridHeads_, i, center, inverseWidth);
        for (unsigned k = 0; k < 3; ++k)
            reach[k] = std::max({reach[k], center[k] - e.lo[k], e.hi[k] - center[k]});
    }
}
} // namespace shinkou::physics
