#pragma once

#include "SimpleCollision.h"
#include "SimplePrecision.h"

namespace shinkou::physics::simple {
namespace sweep_detail {

constexpr double roundoff = 64 * std::numeric_limits<double>::epsilon();

inline bool plane(const Primitive &base, Vec3 db, const Primitive &other, Vec3 travel,
                  float &fraction, Contact &out) {
    const D3 n = D3(Rotate(base.rotation, base.shape.planeNormal)).unit();
    const double speed = (D3(db) - travel).dot(n);
    if (!(speed > 0))
        return false;
    // Use a support point on the incident shape. Choose the middle of a
    // support face or line whenever the axis is parallel to the plane.
    D3 support;
    auto add = [&](D3 axis) {
        const double d = axis.dot(n);
        if (d != 0)
            support = support - axis * std::copysign(1., d);
    };
    if (other.shape.type == ShapeType::Box) {
        for (int i = 0; i < 3; ++i)
            add(D3(Rotate(other.rotation, basis[i])) * other.shape.halfExtents[i]);
    } else {
        add(other.segment());
        support = support - n * other.shape.radius;
    }
    const double gap = (D3(other.center) - base.center + support).dot(n);
    if (float(gap / speed) > 1)
        return false;
    const double t = std::clamp(gap / speed, 0., 1.);
    const double depth = std::max(0., -gap);
    fraction = float(t);
    out = {n.value(), float(depth), (D3(other.center) + D3(travel) * t + support + n * depth).value()};
    return true;
}

// Intersect the time intervals of positive overlap on all separating axes.
// A zero-width intersection is a graze, including a slide along a face.
inline bool boxes(const Primitive &a, Vec3 da, const Primitive &b, D3 p, D3 v,
                  float &fraction, Contact &out) {
    D3 x[3], y[3];
    for (int i = 0; i < 3; ++i) {
        x[i] = Rotate(a.rotation, basis[i]);
        y[i] = Rotate(b.rotation, basis[i]);
    }
    double enter = -std::numeric_limits<double>::infinity(), leave = -enter;
    D3 normal;
    auto intersect = [&](D3 axis) {
        if (axis.norm2() <= roundoff * roundoff)
            return true;
        double r = 0;
        for (int i = 0; i < 3; ++i)
            r += std::abs(x[i].dot(axis)) * a.shape.halfExtents[i] +
                 std::abs(y[i].dot(axis)) * b.shape.halfExtents[i];
        const double d = p.dot(axis), s = v.dot(axis);
        if (s == 0)
            return std::abs(d) < r;
        const double sign = std::copysign(1., -s);
        const double start = (sign * r - d) / s;
        if (start > enter) {
            enter = start;
            normal = axis * sign;
        }
        leave = std::min(leave, (-sign * r - d) / s);
        return float(enter) <= 1 && leave > std::max(enter, 0.);
    };
    for (int i = 0; i < 3; ++i)
        if (!intersect(x[i]) || !intersect(y[i]))
            return false;
    if (!a.aligned() || !b.aligned())
        for (D3 u : x)
            for (D3 w : y)
                if (!intersect(u.cross(w)))
                    return false;
    if (!std::isfinite(enter))
        return false;
    const double t = std::clamp(enter, 0., 1.);
    auto left = a, right = b;
    left.center = {};
    right.center = (p + v * t).value();
    Contact c;
    if (enter < 0) {
        if (!simple::boxes(left, right, c) || v.dot(c.normal) >= 0 || p.dot(c.normal) <= 0)
            return false;
        normal = c.normal;
    } else if (!simple::boxes(left, right, c))
        c.point = right.center * .5f;
    fraction = float(t);
    out = {normal.unit().value(), enter < 0 ? c.depth : 0,
           (D3(a.center) + D3(da) * t + c.point).value()};
    return true;
}

// A box is the sum of three centered line segments. A capsule is one
// segment plus a ball and a sphere is just a ball. For any pair with a
// rounded member the relative center must enter the sum of at most four
// segments, expanded by the sum of the radii. This tests the rounded edges
// and corners themselves, not the corners of an enlarged bounding box.
struct Rounded {
    D3 p, v, generators[4]{};
    unsigned count{}, split{};
    double radius{}, radiusA{};
    double time{};
    D3 normal{}, witness{};

    double append(const Primitive &s) {
        if (s.shape.type == ShapeType::Box) {
            for (int i = 0; i < 3; ++i)
                generators[count++] = D3(Rotate(s.rotation, basis[i])) * s.shape.halfExtents[i];
            return 0;
        }
        if (s.shape.type == ShapeType::Capsule && s.shape.halfHeight > 0)
            generators[count++] = s.segment();
        return s.shape.radius;
    }

    // On a boundary feature at most two independent segment coefficients
    // are free. Pin the others to either endpoint. The dual vectors recover
    // the free coefficients on the line or parallelogram of this feature.
    bool features(int i, int j) {
        const D3 u = i < 0 ? D3{} : generators[i];
        const D3 w = j < 0 ? D3{} : generators[j];
        D3 du, dw, face;
        if (j >= 0) {
            const auto axis = u.cross(w);
            const auto d = axis.norm2();
            if (d <= roundoff * roundoff * u.norm2() * w.norm2())
                return false;
            face = axis * (std::copysign(1., -axis.dot(v)) / std::sqrt(d));
            du = w.cross(axis) * (1. / d);
            dw = axis.cross(u) * (1. / d);
        } else if (i >= 0) {
            if (u.norm2() == 0)
                return false;
            du = u * (1. / u.norm2());
        }
        auto project = [&](D3 x) { return x - u * du.dot(x) - w * dw.dot(x); };
        const D3 speed = j >= 0 ? face * face.dot(v) : project(v);
        const double a = speed.norm2();
        if (a <= roundoff * roundoff * v.norm2())
            return false;
        const unsigned free = (i < 0 ? 0 : 1u << i) | (j < 0 ? 0 : 1u << j);
        for (unsigned signs = 0; signs < (1u << count); ++signs) {
            if (signs & free)
                continue;
            D3 fixedA, fixedB;
            for (unsigned k = 0; k < count; ++k) {
                if (free & (1u << k))
                    continue;
                auto &fixed = k < split ? fixedA : fixedB;
                fixed = fixed + generators[k] * (signs & (1u << k) ? 1. : -1.);
            }
            const D3 offset = p - fixedA - fixedB;
            double t;
            if (j >= 0) {
                normal = face;
                t = (radius - face.dot(offset)) / face.dot(v);
            } else {
                const D3 start = project(offset);
                // Intersect the projected path with the radius ball. Measuring
                // at closest approach avoids subtracting two large squared ranges.
                const double middle = -start.dot(speed) / a;
                if (middle <= 0)
                    continue;
                const D3 nearest = start + speed * middle;
                const double gap = radius * radius - nearest.norm2();
                if (gap <= roundoff * radius * radius)
                    continue;
                const double half = std::sqrt(gap / a);
                t = middle - half;
                normal = (nearest - speed * half).unit();
            }
            if (t < -roundoff || float(t) > 1)
                continue;
            const D3 relative = offset + v * t;
            const double s = du.dot(relative), r = dw.dot(relative);
            if (std::abs(s) > 1 + roundoff || std::abs(r) > 1 + roundoff)
                continue;
            // A true entry lies on the outside of every pinned segment.
            // This rejects interior features, so the first valid inward
            // crossing of this convex sum is also the earliest one.
            bool outside = true;
            for (unsigned k = 0; k < count; ++k) {
                if (free & (1u << k))
                    continue;
                const double side = normal.dot(generators[k]) * (signs & (1u << k) ? 1. : -1.);
                if (side < 0 && side * side > roundoff * generators[k].norm2()) {
                    outside = false;
                    break;
                }
            }
            if (!outside)
                continue;
            time = std::clamp(t, 0., 1.);
            witness = fixedA + normal * radiusA;
            if (i >= 0 && unsigned(i) < split)
                witness = witness + u * s;
            if (j >= 0 && unsigned(j) < split)
                witness = witness + w * r;
            return true;
        }
        return false;
    }

    bool intersect() {
        for (int i = 0; i < int(count); ++i)
            for (int j = i + 1; j < int(count); ++j)
                if (features(i, j))
                    return true;
        for (int i = 0; i < int(count); ++i)
            if (features(i, -1))
                return true;
        return features(-1, -1);
    }
};
} // namespace sweep_detail

// Fixed orientations. The deltas and fraction cover the entire step.
// Ignore resting, separating and grazing motion. A closing initial overlap
// reports its current penetration, a new entry has zero depth.
inline bool sweep(const Primitive &a, Vec3 deltaA, const Primitive &b, Vec3 deltaB,
                  float &fraction, Contact &contact) {
    const auto left = a.shape.type, right = b.shape.type;
    const D3 v = D3(deltaB) - deltaA;
    const D3 p = D3(b.center) - a.center;
    if (!(v.norm2() > 0) || !std::isfinite(v.norm2()) || !std::isfinite(p.norm2()) ||
        left > ShapeType::Plane || right > ShapeType::Plane)
        return false;
    if (left == ShapeType::Plane)
        return right != ShapeType::Plane &&
               sweep_detail::plane(a, deltaA, b, deltaB, fraction, contact);
    if (right == ShapeType::Plane) {
        if (!sweep_detail::plane(b, deltaB, a, deltaA, fraction, contact))
            return false;
        contact.normal = -contact.normal;
        return true;
    }
    if (left == ShapeType::Box && right == ShapeType::Box)
        return sweep_detail::boxes(a, deltaA, b, p, v, fraction, contact);
    Contact start;
    if (collide(a, b, start)) {
        // The discrete contact skin is deliberately wider than CCD's entry
        // tolerance. Only snap a support gap within float rounding error.
        const double radius = double(a.support_radius(start.normal)) + b.support_radius(start.normal);
        const double gap = p.dot(start.normal) - radius;
        if (start.depth > 0 || gap <= 2 * std::numeric_limits<float>::epsilon() * radius) {
            if (v.dot(start.normal) >= 0 || p.dot(start.normal) <= 0)
                return false;
            fraction = 0;
            contact = start;
            return true;
        }
    }
    sweep_detail::Rounded query{p, v};
    query.radiusA = query.append(a);
    query.split = query.count;
    query.radius = query.radiusA + query.append(b);
    if (!query.intersect())
        return false;
    fraction = float(query.time);
    contact = {query.normal.value(), 0,
               (D3(a.center) + D3(deltaA) * query.time + query.witness).value()};
    return true;
}
} // namespace shinkou::physics::simple
