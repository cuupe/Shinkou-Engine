#include "shinkou/physics/ClothSurface.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

namespace shinkou::physics {
using math::Vec3;
namespace {
bool finite_point(Vec3 p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}
Vec3 bounded(Vec3 v, float limit) {
    const float s = math::LengthSquared(v);
    return s > limit*limit ? v*(limit/std::sqrt(s)) : v;
}
struct Bounds {
    Vec3 lo, hi;
    void expand(Vec3 p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    bool outside(Vec3 a, Vec3 b, float radius) const {
        return hi.x < a.x - radius || lo.x > b.x + radius ||
               hi.z < a.z - radius || lo.z > b.z + radius ||
               hi.y < a.y - radius || lo.y > b.y + radius;
    }
};

// The general Vec3 divide treats scales <= 1e-6 as zero. A valid contact
// normal can be shorter, so use the capsule-relative cutoff in project().
Vec3 direction(Vec3 d, float length) {
    return {d.x / length, d.y / length, d.z / length};
}
}

Vec3 ClothSurface::PreparedCapsule::separation(Vec3 point) const {
    Vec3 d = point - a;
    d -= axis * math::Clamp01(math::Dot(d, axis) * inverseLengthSquared);
    return d;
}

// A depth-first hierarchy over consecutive capsule ranges. Never sort shapes:
// when one projection pushes a particle into another, order affects the pose.
void ClothSurface::build_ranges(std::size_t first, std::size_t end) {
    const auto index = ranges_.size();
    ranges_.emplace_back();
    const auto &c = capsules_[first];
    Bounds box{c.lo, c.hi};
    float radius = c.radius;
    const auto include = [&](const auto &item) {
        box.expand(item.lo);
        box.expand(item.hi);
        radius = std::max(radius, item.radius);
    };
    if (end - first <= leafSize) {
        for (auto i = first + 1; i < end; ++i)
            include(capsules_[i]);
    } else {
        const auto mid = first + (end - first) / 2;
        build_ranges(first, mid);
        include(ranges_[index + 1]);
        const auto right = ranges_.size();
        build_ranges(mid, end);
        include(ranges_[right]);
    }
    ranges_[index] = {box.lo, box.hi, radius, first, end, ranges_.size()};
}

void ClothSurface::group_particles(const std::vector<Node> &nodes) {
    collisionOrder_.clear();
    const auto blocks = 1 + (nodes.size() - 1) / blockSize;
    blockThickness_.assign(blocks, -1.f);
    // Most input meshes already follow their surface. Only pay for indirect
    // indexing when typical blocks cover over half the mesh's axis spans.
    if (blocks > 1) {
        Bounds mesh{nodes.front().rest, nodes.front().rest};
        float total = 0;
        const auto span = [](const Bounds &box) {
            const auto d = box.hi - box.lo;
            return d.x + d.y + d.z;
        };
        for (std::size_t first = 0; first < nodes.size(); first += blockSize) {
            Bounds local{nodes[first].rest, nodes[first].rest};
            for (auto i = first + 1; i < std::min(first + blockSize, nodes.size()); ++i)
                local.expand(nodes[i].rest);
            mesh.expand(local.lo);
            mesh.expand(local.hi);
            total += span(local);
        }
        if (total > .5f * float(blocks) * span(mesh)) {
            collisionOrder_.resize(nodes.size());
            std::iota(collisionOrder_.begin(), collisionOrder_.end(), std::size_t{0});
            const auto split = [&](auto &&self, auto first, auto last) -> void {
                const auto count = static_cast<std::size_t>(last - first);
                if (count <= blockSize)
                    return;
                Bounds box{nodes[*first].rest, nodes[*first].rest};
                for (auto i = first + 1; i < last; ++i)
                    box.expand(nodes[*i].rest);
                const auto d = box.hi - box.lo;
                const int axis = d.x > d.y ? (d.x > d.z ? 0 : 2) : (d.y > d.z ? 1 : 2);
                // Split on a block boundary so only the final block can be partial.
                const auto leftBlocks = (1 + (count - 1) / blockSize) / 2;
                const auto mid = first + leftBlocks * blockSize;
                std::nth_element(first, mid, last, [&](auto a, auto b) {
                    return nodes[a].rest[axis] < nodes[b].rest[axis];
                });
                self(self, first, mid);
                self(self, mid, last);
            };
            split(split, collisionOrder_.begin(), collisionOrder_.end());
        }
    }
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto &node = nodes[collisionOrder_.empty() ? i : collisionOrder_[i]];
        if (node.mobility > 0) {
            auto &maxThickness = blockThickness_[i / blockSize];
            maxThickness = std::max(maxThickness, node.thickness);
        }
    }
}

bool ClothSurface::bind(const std::vector<Node> &nodes, const std::vector<std::uint32_t> &tris) {
    if (nodes.empty() || tris.empty() || tris.size()%3) return false;
    for (auto &n : nodes)
        if (!finite_point(n.rest) || !(n.mobility>=0 && n.mobility<=1) ||
            !(n.thickness>=0 && std::isfinite(n.thickness))) return false;
    std::vector<std::uint64_t> pairs;
    pairs.reserve(tris.size());
    for (std::size_t i=0; i<tris.size(); ++i) {
        auto a = tris[i], b = tris[i%3==2 ? i-2 : i+1];
        if (a>=nodes.size() || b>=nodes.size()) return false;
        if (a==b || nodes[a].mobility+nodes[b].mobility==0) continue;
        if (a>b) std::swap(a,b);
        pairs.push_back((std::uint64_t(a)<<32)|b);
    }
    std::sort(pairs.begin(),pairs.end());
    pairs.erase(std::unique(pairs.begin(),pairs.end()),pairs.end());
    std::vector<Edge> edges;
    edges.reserve(pairs.size());
    for (auto pair : pairs) {
        const auto a=std::uint32_t(pair>>32), b=std::uint32_t(pair);
        const float l = math::Length(nodes[a].rest-nodes[b].rest);
        if (!std::isfinite(l)) return false;
        if (l>0) edges.push_back({a,b,l*1.08f,nodes[a].mobility/(nodes[a].mobility+nodes[b].mobility)});
    }
    if (edges.empty()) return false;
    nodes_.resize(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i)
        nodes_[i] = {nodes[i].mobility, nodes[i].thickness};
    group_particles(nodes);
    edges_ = std::move(edges);
    triangles_ = tris;
    neighborOffsets_.clear();
    selfEdges_.clear();
    positions_.resize(nodes.size());
    previous_.resize(nodes.size());
    velocity_.resize(nodes.size());
    goals_.resize(nodes.size());
    retry_.resize(nodes.size());
    report_ = {};
    reset();
    return true;
}

bool ClothSurface::prepare_capsules(const std::vector<Capsule> &shapes,
                                    const std::vector<Capsule> *start) {
    capsules_.clear();
    capsules_.reserve(shapes.size());
    const float maxThickness = shapes.empty() ? 0.f :
        *std::max_element(blockThickness_.begin(), blockThickness_.end());
    for (const auto &c : shapes) {
        if (!finite_point(c.a) || !finite_point(c.b) || !(c.radius>0 && std::isfinite(c.radius)))
            return false;
        const Vec3 axis = c.b - c.a;
        const float l2 = math::LengthSquared(axis);
        const float r2 = c.radius * c.radius;
        const float padded = c.radius + maxThickness;
        if (!std::isfinite(l2) || !(r2 > 0) || !std::isfinite(padded * padded))
            return false;
        const float inv = l2 > r2 * 1.e-10f ? 1.f / l2 : 0;
        if (!std::isfinite(inv))
            return false;
        Bounds bounds{c.a, c.a};
        bounds.expand(c.b);
        if (start) {
            const auto &old = (*start)[capsules_.size()];
            const float extra = std::max(0.f, old.radius - c.radius);
            const Vec3 pad{extra, extra, extra};
            bounds.expand(old.a - pad);
            bounds.expand(old.a + pad);
            bounds.expand(old.b - pad);
            bounds.expand(old.b + pad);
        }
        capsules_.push_back({c.a, axis, bounds.lo, bounds.hi, c.radius, inv});
    }
    ranges_.clear();
    if (capsules_.size() > 2 * leafSize)
        build_ranges(0, capsules_.size());
    return true;
}

bool ClothSurface::solve(double seconds, const std::vector<Vec3> &input,
                         const std::vector<Capsule> &shapes, float travel, Vec3 gravity) {
    if (nodes_.empty() || input.size()!=nodes_.size() || !finite_point(gravity) ||
        !(travel>0 && std::isfinite(travel)) || !std::isfinite(seconds) || seconds<0) return false;
    for (auto p : input) if (!finite_point(p)) return false;
    if ((selfPasses_ || refine_) && (nodes_.size() > std::numeric_limits<std::uint32_t>::max() ||
        (selfEdgeEnabled_ && triangles_.size() > std::numeric_limits<std::uint32_t>::max())))
        return false;
    if (selfPasses_ && neighborOffsets_.empty())
        prepare_self_collision();
    if (selfPasses_ && !std::isfinite(maxThickness_ * maxThickness_ * 4.f))
        return false;
    // solve(..., positions(), ...) must keep its targets stable across substeps.
    if (&input == &positions_)
        targetCopy_ = input;
    const auto &targets = &input == &positions_ ? targetCopy_ : input;
    if (!prepare_capsules(shapes, nullptr))
        return false;
    report_ = {};
    // Substep a continuous interval, but never carry velocities over a seek.
    const double dt = seconds-last_;
    const bool restart = last_<0 || dt<0 || dt>.10001;
    const int steps = restart ? 1 : std::clamp(int(std::ceil(dt*60-.001)),1,6);
    const float h = restart ? 0.f : float(dt/steps);
    const bool sweep = continuous_ && h > 0;
    const float drag = std::exp(-13.f*h);
    const float tetherFree = std::exp(-11.f * h), tetherPinned = std::exp(-23.f * h);
    const float tolerance = travel*1.e-4f;
    // Contacts on distinct nodes are independent. Keep the authored capsule
    // order within a block and expand its bound immediately on every push,
    // since a particle can enter a later capsule in this same pass.
    const auto visitBlocks = [&](const std::vector<Vec3> &points, bool thickness, auto contact,
                                 auto index, bool swept) {
        for (std::size_t block = 0; block < blockThickness_.size(); ++block) {
            if (blockThickness_[block] < 0) continue;
            const auto first = block * blockSize;
            const auto end = std::min(first + blockSize, points.size());
            Bounds box{points[index(first)], points[index(first)]};
            for (auto i = first + 1; i < end; ++i)
                box.expand(points[index(i)]);
            if (swept)
                for (auto i = first; i < end; ++i)
                    box.expand(previous_[index(i)]);
            const float padding = thickness ? blockThickness_[block] : 0.f;
            const auto visitRange = [&](std::size_t start, std::size_t stop) {
                for (auto j = start; j < stop; ++j) {
                    const auto &c = capsules_[j];
                    if (box.outside(c.lo, c.hi, c.radius + padding)) continue;
                    for (auto k = first; k < end; ++k) {
                        const auto i = index(k);
                        if (nodes_[i].mobility && contact(i, c))
                            box.expand(points[i]);
                    }
                }
            };
            if (ranges_.empty())
                visitRange(0, capsules_.size());
            for (std::size_t j = 0; j < ranges_.size();) {
                const auto &range = ranges_[j++];
                if (box.outside(range.lo, range.hi, range.radius + padding))
                    j = range.skip;
                else if (j == range.skip)
                    visitRange(range.first, range.end);
            }
        }
    };
    const auto visit = [&](const std::vector<Vec3> &points, bool thickness, auto contact,
                           bool swept = false) {
        if (capsules_.empty()) return;
        if (collisionOrder_.empty())
            visitBlocks(points, thickness, contact, [](std::size_t i) { return i; }, swept);
        else
            visitBlocks(points, thickness, contact, [&](std::size_t i) { return collisionOrder_[i]; }, swept);
    };
    const auto inspect = [&](Vec3 point, const PreparedCapsule &c, std::size_t &count, float &depth) {
        const float s = math::LengthSquared(c.separation(point));
        if (!(s < c.radius * c.radius)) return false;
        const float gap = c.radius - std::sqrt(s);
        if (gap <= tolerance) return false;
        ++count;
        depth = std::max(depth, gap);
        return true;
    };
    const auto project = [&](std::size_t i, const PreparedCapsule &c) {
        const float radius = c.radius+nodes_[i].thickness;
        const auto d = c.separation(positions_[i]);
        const float s = math::LengthSquared(d);
        if (!(s < radius * radius)) return false;
        Vec3 n;
        if (s>radius*radius*1.e-12f) n=direction(d,std::sqrt(s));
        else if (c.inverseLengthSquared == 0) n = {0,0,-1};
        else {
            const auto axis = c.axis;
            const bool useY = axis.y * axis.y < .8f * math::LengthSquared(axis);
            const Vec3 side = math::Cross(axis, useY ? Vec3{0,1,0} : Vec3{1,0,0});
            n = direction(side, math::Length(side));
        }
        positions_[i] += n*radius-d;
        ++report_.contacts;
        return true;
    };
    visit(targets, false, [&](std::size_t i, const PreparedCapsule &c) {
        inspect(targets[i], c, report_.insideBefore, report_.depthBefore);
        return false;
    });
    if (restart) {
        positions_ = goals_ = targets;
        std::fill(velocity_.begin(),velocity_.end(),Vec3{});
    }
    for (int step=1; step<=steps; ++step) {
        const float alpha=float(step)/steps;
        if (refine_)
            contactPlanes_.clear();
        if (sweep) {
            sweepBegin_ = float(step - 1) / steps;
            sweepLength_ = 1.f / steps;
            if (step == 1)
                stepEnd_ = previousCapsules_.size() == shapes.size() ? previousCapsules_ : shapes;
            stepStart_.swap(stepEnd_);
            stepEnd_ = shapes;
            if (step < steps && previousCapsules_.size() == shapes.size()) {
                for (std::size_t j = 0; j < shapes.size(); ++j) {
                    const auto &a = previousCapsules_[j], &b = shapes[j];
                    stepEnd_[j] = {math::Lerp(a.a, b.a, alpha), math::Lerp(a.b, b.b, alpha),
                                   math::Lerp(a.radius, b.radius, alpha)};
                }
            }
            if (!shapes.empty() && !prepare_capsules(stepEnd_, &stepStart_)) {
                reset();
                return false;
            }
        }
        if (h > 1.e-5f || selfPasses_ || sweep)
            previous_ = positions_;
        for (std::size_t i=0; i<nodes_.size(); ++i) {
            const float w = nodes_[i].mobility;
            const Vec3 aim = math::Lerp(goals_[i],targets[i],alpha);
            if (w==0 || restart) { positions_[i]=aim; continue; }
            if (h==0) { positions_[i] += targets[i]-goals_[i]; continue; }
            const Vec3 drift = (targets[i]-goals_[i])*(1.f/steps);
            Vec3 p = positions_[i]+velocity_[i]*(drag*h)+drift*(1-.22f*w)+gravity*(h*h*w);
            positions_[i] = aim+bounded((p-aim)*math::Lerp(tetherPinned,tetherFree,w),travel*w);
        }
        for (int iteration=0; iteration<3; ++iteration) {
            if (h>0 || restart) for (const auto &e : edges_) {
                Vec3 delta = positions_[e.b]-positions_[e.a];
                const float s = math::LengthSquared(delta);
                // Allow folds and a small amount of stretch. A slack edge
                // cannot push an already-folded skirt away from the body.
                const float limit = e.limit;
                if (s<=limit*limit) continue;
                const Vec3 d = delta*(.78f*(1-limit/std::sqrt(s)));
                positions_[e.a] += d*e.share;
                positions_[e.b] -= d*(1-e.share);
            }
            const bool sweepNow = sweep && iteration == 2;
            if (unsigned(iteration) + selfPasses_ >= 3u && (maxThickness_ > 0 || sweepNow)) {
                sweepSelf_ = sweepNow;
                // Snapshot the first contact normals before projecting. A
                // heavily compressed layer could otherwise move through its
                // neighbour before that neighbour gets its first query.
                const bool snapshot = refine_ && refinementPasses_ && !sweepNow &&
                                      unsigned(iteration) + selfPasses_ == 3u;
                if (snapshot) {
                    report_.layers = {};
                    measuring_ = true;
                }
                project_self_collision();
                if (snapshot) {
                    measuring_ = false;
                    for (const auto &plane : contactPlanes_)
                        project_plane(plane);
                    contactPlanes_.clear();
                }
            }
            if (sweepNow)
                visit(positions_, true, [&](std::size_t i, const PreparedCapsule &c) {
                    return sweep_capsule(i, std::size_t(&c - capsules_.data()));
                }, true);
            visit(positions_, true, project);
        }
        // A projection against a wrist or knee may put the same particle
        // back inside the neighbouring thigh. Iterate only those contacts.
        std::fill(retry_.begin(), retry_.end(), std::uint8_t{});
        report_.insideAfter=0;
        report_.depthAfter=0;
        visit(positions_, false, [&](std::size_t i, const PreparedCapsule &c) {
            if (inspect(positions_[i], c, report_.insideAfter, report_.depthAfter))
                retry_[i] = 1;
            return false;
        });
        if (report_.insideAfter) {
            // Only marked nodes can move or contribute a residual.
            report_.insideAfter=0;
            report_.depthAfter=0;
            for (std::size_t i=0; i<positions_.size(); ++i) if (retry_[i]) {
                for (int pass=0; pass<20; ++pass) {
                    bool moved=false;
                    for (const auto &c : capsules_)
                        moved |= project(i,c);
                    if (!moved) break;
                }
                for (const auto &c : capsules_)
                    inspect(positions_[i], c, report_.insideAfter, report_.depthAfter);
            }
        }
        if (refine_) {
            refine_contacts(travel);
            if (report_.layers.passes && !capsules_.empty()) {
                // Keep the original unpadded capsule report about the actual
                // final pose, including a compromise in an infeasible gap.
                report_.insideAfter = 0;
                report_.depthAfter = 0;
                visit(positions_, false, [&](std::size_t i, const PreparedCapsule &c) {
                    inspect(positions_[i], c, report_.insideAfter, report_.depthAfter);
                    return false;
                });
            }
        }
        if (h>1.e-5f) for (std::size_t i=0; i<positions_.size(); ++i) {
            const auto drift = (targets[i]-goals_[i])*(1.f/steps);
            velocity_[i] = bounded((positions_[i]-previous_[i]-drift)/h,travel*6.f);
        }
    }
    for (auto p : positions_) if (!finite_point(p)) { reset(); return false; }
    goals_ = targets;
    if (continuous_)
        previousCapsules_ = shapes;
    last_ = seconds;
    return true;
}

float ClothSurface::plane_depth(const ContactPlane &plane) const {
    const auto base = positions_[plane.ids[0]];
    Vec3 delta{};
    if (plane.weights[1] == 0 && plane.weights[2] == 0 && plane.weights[3] == 0)
        delta = base - plane.origin;
    else
        for (unsigned j = 1; j < 4; ++j)
            delta += (positions_[plane.ids[j]] - base) * plane.weights[j];
    return plane.margin - math::Dot(plane.normal, delta);
}

void ClothSurface::project_plane(const ContactPlane &plane) {
    const float depth = plane_depth(plane);
    if (depth <= report_.layers.tolerance * .25f)
        return;
    float weight = 0, largest = 0;
    float gradient[4];
    for (unsigned j = 0; j < 4; ++j) {
        gradient[j] = nodes_[plane.ids[j]].mobility * plane.weights[j];
        weight += gradient[j] * plane.weights[j];
        largest = std::max(largest, std::abs(gradient[j]));
    }
    if (!(weight > 0))
        return;
    if (!report_.layers.measured) {
        if (plane.weights[1] > 0) {
            ++report_.selfEdgeContacts;
            report_.selfEdgeDepth = std::max(report_.selfEdgeDepth, depth);
        } else {
            ++report_.selfContacts;
            report_.selfDepth = std::max(report_.selfDepth, depth);
        }
    }
    // Cap individual motion when only a small barycentric weight is free.
    const auto correction = plane.normal * (depth * std::min(largest / weight, 4.f));
    for (unsigned j = 0; j < 4; ++j)
        if (gradient[j] != 0)
            positions_[plane.ids[j]] += correction * (gradient[j] / largest);
}

void ClothSurface::measure_contacts(std::size_t sweptCount) {
    auto &r = report_.layers;
    r.capsulePairs = r.facePairs = r.edgePairs = r.sweepPairs = 0;
    r.depth = 0;
    // Keep the original CCD side as a unilateral constraint throughout the
    // substep. A discrete distance alone cannot distinguish a side switch.
    contactPlanes_.resize(sweptCount);
    for (const auto &plane : contactPlanes_) {
        const float depth = plane_depth(plane);
        r.depth = std::max(r.depth, depth);
        r.sweepPairs += depth > r.tolerance;
    }
    if (selfPasses_ && maxThickness_ > 0) {
        measuring_ = true;
        sweepSelf_ = false;
        project_self_collision();
        measuring_ = false;
    }
    if (capsules_.empty())
        return;
    for (std::size_t block = 0; block < blockThickness_.size(); ++block) {
        if (blockThickness_[block] < 0)
            continue;
        const auto first = block * blockSize;
        const auto end = std::min(first + blockSize, positions_.size());
        const auto index = [&](std::size_t j) {
            return collisionOrder_.empty() ? j : collisionOrder_[j];
        };
        Bounds box{positions_[index(first)], positions_[index(first)]};
        for (auto j = first + 1; j < end; ++j)
            box.expand(positions_[index(j)]);
        for (const auto &c : capsules_) {
            if (box.outside(c.lo, c.hi, c.radius + blockThickness_[block]))
                continue;
            for (auto j = first; j < end; ++j) {
                const auto i = static_cast<std::uint32_t>(index(j));
                if (nodes_[i].mobility == 0)
                    continue;
                const float margin = c.radius + nodes_[i].thickness;
                const auto d = c.separation(positions_[i]);
                const float d2 = math::LengthSquared(d);
                if (!(d2 <= margin * margin))
                    continue;
                const float l = std::sqrt(d2);
                const float depth = margin - l;
                r.depth = std::max(r.depth, depth);
                r.capsulePairs += depth > r.tolerance;
                if (refinementPasses_) {
                    Vec3 normal{0, 0, -1};
                    if (l > margin * 1.e-6f)
                        normal = direction(d, l);
                    else if (c.inverseLengthSquared > 0) {
                        const bool useY = c.axis.y * c.axis.y < .8f * math::LengthSquared(c.axis);
                        const auto side = math::Cross(c.axis, useY ? Vec3{0, 1, 0} : Vec3{1, 0, 0});
                        normal = direction(side, math::Length(side));
                    }
                    contactPlanes_.push_back({{i, i, i, i}, {1, 0, 0, 0}, normal, margin,
                                              positions_[i] - d});
                }
            }
        }
    }
}

void ClothSurface::refine_contacts(float travel) {
    auto &r = report_.layers;
    const bool clearSnapshot = !r.measured && r.depth == 0 && refinementPasses_ &&
                               !sweepSelf_ && selfPasses_ == 1;
    r = {};
    r.measured = true;
    r.tolerance = travel * refinementTolerance_;
    if (!report_.contacts && (clearSnapshot || (!report_.selfCandidates && !report_.selfEdgeCandidates)) &&
        contactPlanes_.empty())
        return;
    const auto sweptCount = contactPlanes_.size();
    measure_contacts(sweptCount);
    r.initialDepth = r.depth;
    if (r.converged() || !refinementPasses_)
        return;

    // Reuse local tangent planes for short batches of symmetric projections.
    // Rebuild from the true geometry before accepting a batch. Conflicting
    // constraints can oscillate, so try the midpoint and keep the better pose.
    while (r.passes < refinementPasses_) {
        const auto before = r;
        bestPositions_ = positions_;
        const unsigned stop = std::min(refinementPasses_, r.passes + 4);
        const auto improved = [&] {
            if (r.depth != before.depth)
                return r.depth < before.depth;
            // An immovable pinch in one area may set the same maximum while
            // other, independent regions of the sheet are still recovering.
            const auto remaining = [](const auto &s) {
                return s.capsulePairs + s.facePairs + s.edgePairs + s.sweepPairs;
            };
            return remaining(r) < remaining(before);
        };
        for (; r.passes < stop; ++r.passes) {
            if (r.passes % 2 == 0)
                for (const auto &plane : contactPlanes_)
                    project_plane(plane);
            else
                for (auto it = contactPlanes_.rbegin(); it != contactPlanes_.rend(); ++it)
                    project_plane(*it);
        }
        measure_contacts(sweptCount);
        if (!improved()) {
            for (std::size_t i = 0; i < positions_.size(); ++i)
                positions_[i] = math::Lerp(bestPositions_[i], positions_[i], .5f);
            measure_contacts(sweptCount);
        }
        if (!improved()) {
            positions_ = bestPositions_;
            r = before;
            r.passes = stop;
            r.stalled = true;
            break;
        }
        if (r.converged())
            break;
    }
}
} // namespace shinkou::physics
