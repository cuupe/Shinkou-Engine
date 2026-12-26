#pragma once

#include "shinkou/MathGeometry.h"
#include "shinkou/physics/PhysicsWorld.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace shinkou::physics::simple {
using namespace math;

// Preserve Simple's contact skin in world units. Bounds also include rounding
// allowance at the scale of the center and extents, never used for penetration.
constexpr float skin = 1.e-4f;
constexpr Vec3 basis[] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};

inline const ShapeDesc &ground_plane() {
    static const ShapeDesc plane = [] {
        ShapeDesc p;
        p.type = ShapeType::Plane;
        return p;
    }();
    return plane;
}

inline Vec3 absolute(Vec3 v) {
    return {std::abs(v.x), std::abs(v.y), std::abs(v.z)};
}

struct Primitive {
    const ShapeDesc &shape;
    Vec3 center;
    Quat rotation;

    Primitive(const BodyDesc &body, const ShapeDesc &s)
        : shape(s), center(body.position + s.localPosition), rotation(s.localRotation) {
        const auto q = body.rotation;
        if (q.x != 0 || q.y != 0 || q.z != 0) {
            center = body.position + Rotate(q, s.localPosition);
            rotation = q * s.localRotation;
        }
    }

    bool aligned() const {
        return rotation.x == 0 && rotation.y == 0 && rotation.z == 0;
    }
    Vec3 segment() const {
        return shape.type == ShapeType::Capsule ? Rotate(rotation, {0, shape.halfHeight, 0})
                                                : Vec3{};
    }
    Vec3 extents() const {
        if (shape.type == ShapeType::Sphere || shape.type == ShapeType::Capsule) {
            const float r = shape.radius;
            return absolute(segment()) + Vec3{r, r, r};
        }
        const auto h = shape.halfExtents;
        if (aligned())
            return h;
        return absolute(Rotate(rotation, basis[0])) * h.x +
               absolute(Rotate(rotation, basis[1])) * h.y +
               absolute(Rotate(rotation, basis[2])) * h.z;
    }
    Aabb bounds() const {
        if (shape.type == ShapeType::Plane) {
            constexpr float m = std::numeric_limits<float>::max();
            return {{-m, -m, -m}, {m, m, m}};
        }
        const auto h = extents();
        const auto pad = (absolute(center) + h) * (8 * std::numeric_limits<float>::epsilon());
        return MakeAabb(center, h + pad + Vec3{skin, skin, skin});
    }
    float support_radius(Vec3 axis) const {
        if (shape.type == ShapeType::Box)
            return Dot(absolute(Rotate(Conjugate(rotation), axis)), shape.halfExtents);
        return std::abs(Dot(segment(), axis)) + shape.radius;
    }
};

struct Contact {
    Vec3 normal{}; // A to B
    float depth{};
    Vec3 point{};
};

// Test axes in a fixed order so ties don't change the direction of correction.
struct MinimumAxis {
    Vec3 normal{};
    float depth{std::numeric_limits<float>::max()};

    bool test(Vec3 axis, float projection, float radii) {
        const float overlap = radii - std::abs(projection);
        if (overlap < -skin)
            return false;
        if (overlap < depth) {
            depth = overlap;
            normal = projection < 0 ? -axis : axis;
        }
        return true;
    }
};

inline bool boxes(const Primitive &a, const Primitive &b, Contact &out) {
    const auto d = b.center - a.center;
    MinimumAxis best;
    if (a.aligned() && b.aligned()) {
        const auto h = a.shape.halfExtents + b.shape.halfExtents;
        for (int i = 0; i < 3; ++i)
            if (!best.test(basis[i], d[i], h[i]))
                return false;
    } else {
        // The six face normals and nine non-degenerate edge cross products.
        auto test = [&](Vec3 axis) {
            return best.test(axis, Dot(d, axis), a.support_radius(axis) + b.support_radius(axis));
        };
        Vec3 x[3], y[3];
        for (int i = 0; i < 3; ++i) {
            x[i] = Rotate(a.rotation, basis[i]);
            y[i] = Rotate(b.rotation, basis[i]);
            if (!test(x[i]) || !test(y[i]))
                return false;
        }
        for (auto u : x)
            for (auto v : y) {
                const auto axis = Cross(u, v);
                const auto n2 = LengthSquared(axis);
                if (n2 > Epsilon * Epsilon && !test(axis * (1.f / std::sqrt(n2))))
                    return false;
            }
    }
    const auto h = best.normal;
    // Midpoint of the overlapping intervals along each world axis for AABBs.
    Vec3 point{};
    if (a.aligned() && b.aligned()) {
        const auto ha = a.shape.halfExtents, hb = b.shape.halfExtents;
        for (int i = 0; i < 3; ++i)
            point[i] = .5f * (std::max(a.center[i] - ha[i], b.center[i] - hb[i]) +
                              std::min(a.center[i] + ha[i], b.center[i] + hb[i]));
    } else {
        // Approximate one contact on the incident support feature. Tangential
        // coordinates follow the smaller box even on a much wider platform.
        auto support = [](const Primitive &box, Vec3 axis, Vec3 target, bool &face) {
            const auto n = Rotate(Conjugate(box.rotation), axis);
            auto local = Rotate(Conjugate(box.rotation), target - box.center);
            int free = 0;
            for (int i = 0; i < 3; ++i) {
                const auto extent = box.shape.halfExtents[i];
                if (std::abs(n[i]) <= Epsilon) {
                    local[i] = std::clamp(local[i], -extent, extent);
                    ++free;
                } else
                    local[i] = std::copysign(extent, n[i]);
            }
            face = free == 2;
            return box.center + Rotate(box.rotation, local);
        };
        bool faceA, faceB;
        const auto pa = support(a, h, b.center, faceA);
        const auto pb = support(b, -h, a.center, faceB);
        if (faceA && !faceB)
            point = pb + h * (.5f * best.depth);
        else if (!faceA && faceB)
            point = pa - h * (.5f * best.depth);
        else
            point = (pa + pb) * .5f;
    }
    out = {h, std::max(0.f, best.depth), point};
    return true;
}

inline bool rounded_pair(const Primitive &a, const Primitive &b, Contact &out) {
    const auto u = a.segment(), v = b.segment(), r = a.center - b.center;
    // Closest points of two finite segments. Handle zero-length axes as points.
    auto dot = [](Vec3 x, Vec3 y) {
        return double(x.x) * y.x + double(x.y) * y.y + double(x.z) * y.z;
    };
    const double uu = dot(u, u), vv = dot(v, v), uv = dot(u, v), ur = dot(u, r), vr = dot(v, r);
    const double det = uu * vv - uv * uv;
    double s = det > 8 * std::numeric_limits<double>::epsilon() * uu * vv
                   ? std::clamp((uv * vr - vv * ur) / det, -1., 1.)
                   : 0.;
    const double t = vv > 0 ? std::clamp((uv * s + vr) / vv, -1., 1.) : 0.;
    if (uu > 0)
        s = std::clamp((uv * t - ur) / uu, -1., 1.);
    const auto start = a.center + u * float(s), end = b.center + v * float(t);
    Vec3 delta;
    for (int i = 0; i < 3; ++i)
        delta[i] = float(v[i] * t - u[i] * s - r[i]);
    const float distance = float(std::sqrt(dot(delta, delta)));
    const float radii = a.shape.radius + b.shape.radius;
    if (distance > radii + skin)
        return false;
    Vec3 n;
    if (distance > 8 * std::numeric_limits<double>::epsilon() * std::sqrt(uu + vv))
        n = delta * (1.f / distance);
    else {
        // Coincident axes have no unique normal. Use a stable perpendicular.
        const auto axis = uu > vv ? u : v;
        const auto cross = Cross(u, v);
        if (dot(cross, cross) > Epsilon * Epsilon * uu * vv)
            n = cross * float(1. / std::sqrt(dot(cross, cross)));
        else if (uu + vv > 0) {
            const auto perpendicular =
                Cross(axis, std::abs(axis.x) < std::abs(axis.y) ? basis[0] : basis[1]);
            n = perpendicular * float(1. / std::sqrt(dot(perpendicular, perpendicular)));
        } else
            n = basis[0];
    }
    out = {n, std::max(0.f, radii - distance),
           (start + end + n * (a.shape.radius - b.shape.radius)) * .5f};
    return true;
}

// Squared distance from a moving point to an AABB is piecewise quadratic.
// Split at the six slab crossings and minimize on each interval, including ends.
inline Vec3 nearest_on_segment(Vec3 p, Vec3 v, Vec3 h) {
    if (LengthSquared(v) == 0)
        return p;
    std::array<float, 8> cuts{-1, 1};
    unsigned count = 2;
    for (int k = 0; k < 3; ++k) {
        if (v[k] == 0)
            continue;
        for (float edge : {-h[k], h[k]}) {
            const float t = (edge - p[k]) / v[k];
            if (t > -1 && t < 1)
                cuts[count++] = t;
        }
    }
    // At most eight entries, including the two endpoints.
    for (unsigned i = 1; i < count; ++i)
        for (unsigned j = i; j > 0 && cuts[j] < cuts[j - 1]; --j)
            std::swap(cuts[j], cuts[j - 1]);
    float best = std::numeric_limits<float>::max();
    Vec3 result = p;
    for (unsigned i = 1; i < count; ++i) {
        const auto mid = p + v * ((cuts[i - 1] + cuts[i]) * .5f);
        float numerator = 0, denominator = 0;
        for (int k = 0; k < 3; ++k) {
            if (std::abs(mid[k]) <= h[k])
                continue;
            numerator += v[k] * (std::copysign(h[k], mid[k]) - p[k]);
            denominator += v[k] * v[k];
        }
        const float t = denominator > 0 ? std::clamp(numerator / denominator, cuts[i - 1], cuts[i])
                                        : (cuts[i - 1] + cuts[i]) * .5f;
        const auto x = p + v * t;
        const float d2 = LengthSquared(x - ClosestPoint(Aabb{-h, h}, x));
        if (d2 < best) {
            best = d2;
            result = x;
        }
    }
    return result;
}

inline bool box_rounded(const Primitive &box, const Primitive &round, Contact &out) {
    const auto inverse = Conjugate(box.rotation);
    const auto p = Rotate(inverse, round.center - box.center), v = Rotate(inverse, round.segment());
    const auto h = box.shape.halfExtents;
    const auto x = nearest_on_segment(p, v, h);
    const auto closest = ClosestPoint(Aabb{-h, h}, x);
    const auto d = x - closest;
    const float distance = std::sqrt(LengthSquared(d)), radius = round.shape.radius;
    if (distance > radius + skin)
        return false;
    if (distance > 0) {
        out = {Rotate(box.rotation, d * (1.f / distance)), std::max(0.f, radius - distance),
               box.center + Rotate(box.rotation, closest)};
        return true;
    }
    // The centerline enters the box. Find the shortest way out of the box
    // extruded along the segment, then add the radius of its rounded boundary.
    MinimumAxis best;
    for (int i = 0; i < 3; ++i) {
        best.test(basis[i], p[i], h[i] + std::abs(v[i]));
        auto axis = Cross(basis[i], v);
        const float n2 = LengthSquared(axis);
        if (n2 > Epsilon * Epsilon * LengthSquared(v)) {
            axis *= 1.f / std::sqrt(n2);
            best.test(axis, Dot(axis, p), Dot(absolute(axis), h));
        }
    }
    out = {Rotate(box.rotation, best.normal), radius + std::max(0.f, best.depth),
           box.center +
               Rotate(box.rotation, ClosestPoint(Aabb{-h, h}, x + best.normal * best.depth))};
    return true;
}

inline bool collide(const Primitive &a, const Primitive &b, Contact &out) {
    const auto left = a.shape.type, right = b.shape.type;
    if (left == ShapeType::Plane || right == ShapeType::Plane) {
        if (left == right)
            return false;
        const auto &plane = left == ShapeType::Plane ? a : b;
        const auto &other = left == ShapeType::Plane ? b : a;
        const auto n = Rotate(plane.rotation, plane.shape.planeNormal);
        const float d = Dot(other.center - plane.center, n);
        const float depth = other.support_radius(n) - d;
        if (depth < -skin)
            return false;
        out = {left == ShapeType::Plane ? n : -n, std::max(0.f, depth), other.center - n * d};
        return true;
    }
    if (left == ShapeType::Box)
        return right == ShapeType::Box ? boxes(a, b, out) : box_rounded(a, b, out);
    if (right == ShapeType::Box) {
        if (!box_rounded(b, a, out))
            return false;
        out.normal = -out.normal;
        return true;
    }
    return rounded_pair(a, b, out);
}

} // namespace shinkou::physics::simple
