#include "shinkou/physics/ClothSurface.h"
#include <array>
#include <cmath>
#include <limits>

namespace shinkou::physics {
namespace {
// CCD works in relative double precision. Small clearance can disappear when
// interpolating long trajectories in the float coordinates of the final pose.
struct D3 {
    double x{}, y{}, z{};
    D3 operator+(D3 b) const { return {x + b.x, y + b.y, z + b.z}; }
    D3 operator-(D3 b) const { return {x - b.x, y - b.y, z - b.z}; }
    D3 operator*(double s) const { return {x * s, y * s, z * s}; }
};
D3 wide(math::Vec3 p) { return {p.x, p.y, p.z}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double squared(D3 v) { return dot(v, v); }
double unit(double x) { return std::clamp(x, 0., 1.); }
double on_segment(D3 p, D3 edge) {
    const double d = squared(edge);
    return d > 0 ? unit(dot(p, edge) / d) : 0;
}

using Weights = std::array<double, 4>;
using Points = std::array<D3, 4>;
enum class Kind { Capsule, Face, Edges };

// Signed interpolation weights on both closest features. Closed features
// include edges and corners, even when a triangle collapses during the sweep.
Weights closest(const Points &p, Kind kind) {
    if (kind == Kind::Capsule) {
        const double t = on_segment(p[0] - p[1], p[2] - p[1]);
        return {1, t - 1, -t, 0};
    }
    if (kind == Kind::Edges) {
        const auto u = p[1] - p[0], v = p[3] - p[2], w = p[0] - p[2];
        const double uu = squared(u), vv = squared(v), uv = dot(u, v);
        const double du = dot(w, u), dv = dot(w, v);
        const double det = uu * vv - uv * uv;
        double s = 0;
        if (det > 1.e-14 * uu * vv)
            s = unit((uv * dv - vv * du) / det);
        else if (uu > 0) {
            const double a = unit(-du / uu), b = unit((uv - du) / uu);
            s = (a + b) * .5;
        }
        const double t = vv > 0 ? unit((dv + uv * s) / vv) : 0;
        if ((t == 0 || t == 1) && uu > 0)
            s = unit((uv * t - du) / uu);
        return {1 - s, s, t - 1, -t};
    }
    const auto u = p[2] - p[1], v = p[3] - p[1], w = p[0] - p[1];
    const double uu = squared(u), vv = squared(v), uv = dot(u, v);
    const double det = uu * vv - uv * uv;
    if (det > 1.e-14 * uu * vv) {
        const double a = (vv * dot(w, u) - uv * dot(w, v)) / det;
        const double b = (uu * dot(w, v) - uv * dot(w, u)) / det;
        if (a >= 0 && b >= 0 && a + b <= 1)
            return {1, a + b - 1, -a, -b};
    }
    Weights result{1, -1, 0, 0};
    double best = squared(w);
    for (int i = 1; i <= 3; ++i) {
        const int j = i == 3 ? 1 : i + 1;
        const auto d = p[0] - p[i], axis = p[j] - p[i];
        const double t = on_segment(d, axis);
        const double dist = squared(d - axis * t);
        if (dist < best) {
            best = dist;
            result = {1, 0, 0, 0};
            result[i] = t - 1;
            result[j] = -t;
        }
    }
    return result;
}

struct Hit {
    Weights weights{};
    D3 normal{};
    double time{}, depth{};
};

// Advance to the first time any pair of endpoints could invalidate the
// current separating plane. Each projected endpoint gap is linear in time,
// so this does not rely on a fixed number of temporal samples.
bool sweep(Kind kind, const Points &start, const Points &end, const Weights &radii,
           double radiusChange, Hit &hit) {
    const int count = kind == Kind::Capsule ? 3 : 4;
    const int split = kind == Kind::Edges ? 2 : 1;
    const double initialRadius = kind == Kind::Capsule ? radii[0] + radii[1] :
        kind == Kind::Edges ? std::min(radii[0], radii[1]) + std::min(radii[2], radii[3]) :
                             radii[0] + std::min({radii[1], radii[2], radii[3]});
    // Translate into the first endpoint's moving frame, removing whole-cloth
    // translation. A common velocity cannot create a new contact.
    Points origin{}, velocity{};
    double scale2 = 0, speed2 = 0;
    for (int j = 1; j < count; ++j) {
        origin[j] = start[j] - start[0];
        velocity[j] = end[j] - end[0] - origin[j];
        speed2 = std::max(speed2, squared(velocity[j]));
        scale2 = std::max(scale2, squared(origin[j]));
    }
    if (!(speed2 > 0 || radiusChange > 0))
        return false;
    const double roundoff = 128 * std::numeric_limits<double>::epsilon() *
                            std::sqrt(std::max(scale2, speed2));
    for (int iteration = 0; iteration < 48; ++iteration) {
        Points p{};
        for (int j = 1; j < count; ++j)
            p[j] = origin[j] + velocity[j] * hit.time;
        hit.weights = closest(p, kind);
        D3 delta{};
        for (int j = 1; j < count; ++j)
            delta = delta + p[j] * hit.weights[j];
        const double distance = std::sqrt(squared(delta));
        const double radius = initialRadius + radiusChange * hit.time;
        const double tolerance = std::max(roundoff, radius * 1.e-7);
        if (distance > roundoff)
            hit.normal = delta * (1. / distance);
        if (distance <= radius + tolerance) {
            if (squared(hit.normal) == 0)
                return false;
            // The smallest thickness advances the search. Interpolate actual
            // thickness at contact and keep tangential motion unconstrained.
            double target = radiusChange;
            for (int j = 0; j < count; ++j)
                target += radii[j] * std::abs(hit.weights[j]) -
                          dot(hit.normal, end[j] - end[0]) * hit.weights[j];
            hit.depth = target;
            return target > tolerance;
        }
        double increment = 1 - hit.time;
        for (int i = 0; i < split; ++i) {
            for (int j = split; j < count; ++j) {
                const double closing = radiusChange - dot(hit.normal, velocity[i] - velocity[j]);
                if (closing > 0) {
                    const double gap = dot(hit.normal, p[i] - p[j]) - radius;
                    increment = std::min(increment, gap / closing);
                }
            }
        }
        if (!(increment > 0 && hit.time + increment < 1))
            return false;
        hit.time += increment;
    }
    return false;
}

math::Vec3 displacement(const Hit &hit, double factor) {
    const auto d = hit.normal * (hit.depth * factor);
    return {float(d.x), float(d.y), float(d.z)};
}
} // namespace

bool ClothSurface::sweep_capsule(std::size_t i, std::size_t j) {
    const auto &c = capsules_[j];
    const auto p = previous_[i], q = positions_[i];
    const float r = c.radius + nodes_[i].thickness;
    for (int axis = 0; axis < 3; ++axis)
        if (std::max(p[axis], q[axis]) < c.lo[axis] - r ||
            std::min(p[axis], q[axis]) > c.hi[axis] + r)
            return false;
    const auto &a = stepStart_[j], &b = stepEnd_[j];
    ++report_.ccdCandidates;
    Hit hit;
    if (!sweep(Kind::Capsule, {wide(p), wide(a.a), wide(a.b), {}},
               {wide(q), wide(b.a), wide(b.b), {}}, {nodes_[i].thickness, a.radius, a.radius, 0},
               double(b.radius) - a.radius, hit))
        return false;
    positions_[i] += displacement(hit, 1);
    if (refine_) {
        const auto k = static_cast<std::uint32_t>(i);
        const auto n = hit.normal;
        contactPlanes_.push_back({{k, k, k, k}, {1, 0, 0, 0}, {float(n.x), float(n.y), float(n.z)},
                                  b.radius + nodes_[i].thickness,
                                  math::Lerp(b.a, b.b, float(-hit.weights[2]))});
    }
    ++report_.ccdCapsuleContacts;
    report_.ccdFirstTime = std::min(report_.ccdFirstTime, sweepBegin_ + float(hit.time) * sweepLength_);
    return true;
}

void ClothSurface::sweep_self(std::uint32_t a, std::uint32_t b, std::uint32_t c,
                              std::uint32_t d, bool edges) {
    const std::uint32_t ids[]{a, b, c, d};
    Points start{}, end{};
    Weights radii{};
    for (unsigned j = 0; j < 4; ++j) {
        start[j] = wide(previous_[ids[j]]);
        end[j] = wide(positions_[ids[j]]);
        radii[j] = nodes_[ids[j]].thickness;
    }
    ++report_.ccdCandidates;
    Hit hit;
    if (!sweep(edges ? Kind::Edges : Kind::Face, start, end, radii, 0, hit))
        return;
    double denominator = 0;
    for (unsigned j = 0; j < 4; ++j)
        denominator += nodes_[ids[j]].mobility * hit.weights[j] * hit.weights[j];
    if (!(denominator > 0))
        return;
    for (unsigned j = 0; j < 4; ++j) {
        const double factor = nodes_[ids[j]].mobility * hit.weights[j] / denominator;
        // A tiny mobile weight near a pinned corner must not launch an endpoint.
        positions_[ids[j]] += displacement(hit, std::clamp(factor, -4., 4.));
    }
    if (refine_) {
        ContactPlane plane{{a, b, c, d}, {}, {float(hit.normal.x), float(hit.normal.y),
                                               float(hit.normal.z)}, 0, {}};
        for (unsigned j = 0; j < 4; ++j) {
            plane.weights[j] = float(hit.weights[j]);
            plane.margin += float(radii[j] * std::abs(hit.weights[j]));
        }
        contactPlanes_.push_back(plane);
    }
    if (edges)
        ++report_.ccdEdgeContacts;
    else
        ++report_.ccdFaceContacts;
    report_.ccdFirstTime = std::min(report_.ccdFirstTime, sweepBegin_ + float(hit.time) * sweepLength_);
}
} // namespace shinkou::physics
