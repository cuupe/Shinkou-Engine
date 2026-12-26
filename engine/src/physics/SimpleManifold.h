#pragma once

#include "SimpleCollision.h"

namespace shinkou::physics::simple {

struct Manifold {
    std::array<Contact, 4> points{};
    unsigned count{};
};

namespace manifold_detail {
constexpr float tolerance = 16 * std::numeric_limits<float>::epsilon();

inline int dominant(Vec3 n) {
    const auto d = absolute(n);
    const int i = d.x >= d.y ? 0 : 1;
    return d[i] >= d.z ? i : 2;
}

inline bool face(Vec3 n, int i) {
    return std::abs(n[(i + 1) % 3]) <= tolerance && std::abs(n[(i + 2) % 3]) <= tolerance;
}

// The four incident vertices, relative to the center of their box. Start
// at the same local corner and walk the perimeter in the same order.
inline void incident(const Primitive &box, Vec3 n, Vec3 *vertices) {
    const auto axis = Rotate(Conjugate(box.rotation), n);
    const int i = dominant(axis), j = (i + 1) % 3, k = (i + 2) % 3;
    const auto h = box.shape.halfExtents;
    const auto center = Rotate(box.rotation, basis[i] * -std::copysign(h[i], axis[i]));
    const auto u = Rotate(box.rotation, basis[j] * h[j]), v = Rotate(box.rotation, basis[k] * h[k]);
    vertices[0] = center - u - v;
    vertices[1] = center + u - v;
    vertices[2] = center + u + v;
    vertices[3] = center - u + v;
}

inline void aligned_boxes(const Primitive &a, const Primitive &b, Vec3 n, Manifold &out) {
    const int i = dominant(n), j = (i + 1) % 3, k = (i + 2) % 3;
    const auto x = a.shape.halfExtents, y = b.shape.halfExtents, d = b.center - a.center;
    Vec3 lo, hi;
    for (int t : {j, k}) {
        lo[t] = std::max(-x[t], d[t] - y[t]);
        hi[t] = std::min(x[t], d[t] + y[t]);
        if (hi[t] <= lo[t])
            hi[t] = lo[t] = (lo[t] + hi[t]) * .5f;
    }
    const float depth = std::max(0.f, x[i] + y[i] - std::abs(d[i]));
    auto add = [&](float u, float v) {
        Vec3 p;
        p[i] = (d[i] + n[i] * (x[i] - y[i])) * .5f;
        p[j] = u;
        p[k] = v;
        out.points[out.count++] = {n, depth, a.center + p};
    };
    add(lo[j], lo[k]);
    if (hi[j] > lo[j])
        add(hi[j], lo[k]);
    if (hi[k] > lo[k]) {
        if (hi[j] > lo[j])
            add(hi[j], hi[k]);
        add(lo[j], hi[k]);
    }
}

// A convex quadrilateral acquires at most one vertex per clipping plane.
// Strict crossings avoid inserting an on-plane vertex twice.
inline unsigned clip(const Vec3 *src, unsigned count, Vec3 *dst, int axis, float sign, float h) {
    if (!count)
        return 0;
    unsigned next = 0;
    auto a = src[count - 1];
    auto da = h - sign * a[axis];
    for (unsigned i = 0; i < count; ++i) {
        const auto b = src[i];
        const auto db = h - sign * b[axis];
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            auto p = a + (b - a) * (da / (da - db));
            p[axis] = sign * h;
            dst[next++] = p;
        }
        if (db >= 0)
            dst[next++] = b;
        a = b;
        da = db;
    }
    return next;
}

// Points are in the reference face's tangent coordinates and z is depth.
// Maximize projected area while keeping a deepest contact. Equal depths
// must not force an arbitrary clipping intersection near the middle of an
// edge into a flat support patch. There are at most 70 quadrilaterals.
inline unsigned reduce(Vec3 *p, unsigned count) {
    if (count > 4) {
        float deepest = p[0].z;
        for (unsigned i = 1; i < count; ++i)
            deepest = std::max(deepest, p[i].z);
        double best = -1;
        Vec3 selected[4]{};
        for (unsigned i = 0; i + 3 < count; ++i)
            for (unsigned j = i + 1; j + 2 < count; ++j)
                for (unsigned k = j + 1; k + 1 < count; ++k)
                    for (unsigned l = k + 1; l < count; ++l) {
                        if (std::max({p[i].z, p[j].z, p[k].z, p[l].z}) < deepest)
                            continue;
                        const auto u = p[k] - p[i], v = p[l] - p[j];
                        const double area = std::abs(double(u.x) * v.y - double(u.y) * v.x);
                        if (area > best * (1 + tolerance)) {
                            best = area;
                            selected[0] = p[i];
                            selected[1] = p[j];
                            selected[2] = p[k];
                            selected[3] = p[l];
                        }
                    }
        std::copy_n(selected, 4, p);
        count = 4;
    }
    // Keep cyclic order and start at the negative diagonal corner, as in
    // the AABB path, even when clipping changes the first input vertex.
    unsigned first = 0;
    for (unsigned i = 1; i < count; ++i)
        if (p[i].x + p[i].y < p[first].x + p[first].y)
            first = i;
    if (first)
        std::rotate(p, p + first, p + count);
    return count;
}

inline void faces(const Primitive &ref, const Primitive &other, Vec3 n, int axis, Vec3 normal,
                  Manifold &out) {
    const int j = (axis + 1) % 3, k = (axis + 2) % 3;
    const auto u = Rotate(ref.rotation, basis[j]), v = Rotate(ref.rotation, basis[k]);
    const auto h = ref.shape.halfExtents;
    const auto delta = other.center - ref.center;
    Vec3 p[8], temp[8];
    incident(other, n, p);
    for (int i = 0; i < 4; ++i) {
        const auto d = delta + p[i];
        p[i] = {Dot(d, u), Dot(d, v), h[axis] - Dot(d, n)};
    }
    unsigned count = 4;
    for (int i = 0; i < 2; ++i) {
        const float extent = i == 0 ? h[j] : h[k];
        count = clip(p, count, temp, i, 1, extent);
        count = clip(temp, count, p, i, -1, extent);
    }
    unsigned kept = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (p[i].z < -skin)
            continue;
        bool duplicate = false;
        for (unsigned l = 0; l < kept; ++l) {
            const auto d = absolute(p[i] - p[l]);
            if (d.x <= tolerance * std::abs(p[i].x) && d.y <= tolerance * std::abs(p[i].y)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            p[kept++] = p[i];
    }
    out.count = reduce(p, kept);
    for (unsigned i = 0; i < out.count; ++i) {
        const auto offset = u * p[i].x + v * p[i].y + n * (h[axis] - .5f * p[i].z);
        out.points[i] = {normal, std::max(0.f, p[i].z), ref.center + offset};
    }
}

// A cross-product SAT axis selects one supporting edge on each box.
// Recover the perpendicular connector with clamped finite edge parameters.
inline Vec3 edge(const Primitive &box, Vec3 n, Vec3 &half) {
    const auto d = absolute(n);
    int i = d.x < d.y ? 0 : 1;
    if (d.z < d[i])
        i = 2;
    auto p = box.shape.halfExtents;
    half = Rotate(box.rotation, basis[i] * p[i]);
    for (int k = 0; k < 3; ++k)
        p[k] = k == i ? 0 : std::copysign(p[k], n[k]);
    return Rotate(box.rotation, p);
}

inline bool edges(const Primitive &a, const Primitive &b, Vec3 na, Vec3 nb, Vec3 &point) {
    Vec3 u, v;
    const auto x = edge(a, na, u), y = edge(b, -nb, v);
    const auto r = a.center - b.center + x - y;
    auto dot = [](Vec3 l, Vec3 r) {
        return double(l.x) * r.x + double(l.y) * r.y + double(l.z) * r.z;
    };
    const auto uu = dot(u, u), vv = dot(v, v), uv = dot(u, v), ur = dot(u, r), vr = dot(v, r);
    const auto det = uu * vv - uv * uv;
    if (det <= 8 * std::numeric_limits<double>::epsilon() * uu * vv)
        return false;
    auto s = std::clamp((uv * vr - vv * ur) / det, -1., 1.);
    const auto t = std::clamp((uv * s + vr) / vv, -1., 1.);
    s = std::clamp((uv * t - ur) / uu, -1., 1.);
    point = a.center + (x + u * float(s) + (b.center - a.center) + y + v * float(t)) * .5f;
    return true;
}

// A segment parallel to a box face can rest at both clipped ends. A tilted
// capsule or an edge contact has a single witness from the narrow phase.
inline void box_capsule(const Primitive &box, const Primitive &cap, Vec3 n, const Contact &base,
                        Manifold &out) {
    const auto inv = Conjugate(box.rotation);
    const auto axis = Rotate(inv, n);
    const int i = dominant(axis);
    const auto seg = cap.segment();
    if (!face(axis, i) || std::abs(Dot(seg, n)) > tolerance * cap.shape.halfHeight)
        return;
    const auto p = Rotate(inv, cap.center - box.center), v = Rotate(inv, seg);
    const auto h = box.shape.halfExtents;
    float lo = -1, hi = 1;
    for (int k = 0; k < 3; ++k) {
        if (k == i)
            continue;
        if (v[k] == 0) {
            if (std::abs(p[k]) > h[k])
                return;
            continue;
        }
        auto a = (-h[k] - p[k]) / v[k], b = (h[k] - p[k]) / v[k];
        lo = std::max(lo, std::min(a, b));
        hi = std::min(hi, std::max(a, b));
    }
    if (hi <= lo)
        return;
    for (float t : {lo, hi}) {
        const auto d = cap.center - box.center + seg * t;
        const float depth = h[i] + cap.shape.radius - Dot(d, n);
        if (depth >= -skin)
            out.points[out.count++] = {base.normal, std::max(0.f, depth),
                cap.center + seg * t + n * (.5f * depth - cap.shape.radius)};
    }
}
} // namespace manifold_detail

// Call after collide(). All points share its A-to-B normal. Each point is
// halfway between the surface witnesses: A = point + normal * depth / 2,
// B = point - normal * depth / 2. Small positive skin gaps have zero depth.
inline Manifold manifold(const Primitive &a, const Primitive &b, const Contact &base) {
    using namespace manifold_detail;
    Manifold out;
    const Vec3 n = base.normal;
    const auto x = a.shape.type, y = b.shape.type;
    Contact fallback = base;
    if (x == ShapeType::Plane || y == ShapeType::Plane) {
        const auto &plane = x == ShapeType::Plane ? a : b;
        const auto &shape = x == ShapeType::Plane ? b : a;
        const auto normal = x == ShapeType::Plane ? n : -n;
        auto add = [&](Vec3 offset) {
            const float depth = Dot(plane.center - shape.center - offset, normal);
            if (depth >= -skin)
                out.points[out.count++] = {n, std::max(0.f, depth),
                    shape.center + (offset + normal * (.5f * depth))};
        };
        if (shape.shape.type == ShapeType::Box) {
            Vec3 vertices[4];
            incident(shape, normal, vertices);
            for (auto p : vertices)
                add(p);
        } else {
            const auto seg = shape.segment();
            const auto r = normal * -shape.shape.radius;
            const auto projection = Dot(seg, normal);
            if (shape.shape.type == ShapeType::Capsule && shape.shape.halfHeight > 0 &&
                std::abs(projection) <= tolerance * shape.shape.halfHeight) {
                add(r - seg);
                add(r + seg);
            } else
                add(r + seg * (projection < 0 ? 1.f : -1.f));
        }
    } else if (x == ShapeType::Box && y == ShapeType::Box) {
        if (a.aligned() && b.aligned())
            aligned_boxes(a, b, n, out);
        else {
            const auto na = Rotate(Conjugate(a.rotation), n), nb = Rotate(Conjugate(b.rotation), n);
            const int i = dominant(na), j = dominant(nb);
            if (face(na, i))
                faces(a, b, n, i, n, out);
            else if (face(nb, j))
                faces(b, a, -n, j, n, out);
            else
                edges(a, b, na, nb, fallback.point);
        }
    } else if (x == ShapeType::Box || y == ShapeType::Box) {
        const auto &box = x == ShapeType::Box ? a : b;
        const auto &round = x == ShapeType::Box ? b : a;
        const auto normal = x == ShapeType::Box ? n : -n;
        // box_rounded reports the box witness.
        fallback.point -= normal * (.5f * base.depth);
        if (round.shape.type == ShapeType::Capsule && round.shape.halfHeight > 0) {
            box_capsule(box, round, normal, base, out);
            if (!out.count && base.depth > round.shape.radius) {
                // The axis crosses the box, so its nearest point inside is
                // not necessarily the contact witness. Translate the whole
                // segment to tangency and recover the touching point there.
                const auto inverse = Conjugate(box.rotation);
                const auto p = round.center - box.center +
                               normal * (base.depth - round.shape.radius);
                const auto q = nearest_on_segment(Rotate(inverse, p),
                    Rotate(inverse, round.segment()), box.shape.halfExtents);
                fallback.point = box.center + Rotate(box.rotation, q) - normal * (.5f * base.depth);
            }
        }
    } else if (x == ShapeType::Capsule && y == ShapeType::Capsule) {
        const auto axis = Rotate(a.rotation, basis[1]), other = Rotate(b.rotation, basis[1]);
        if (std::abs(Dot(axis, n)) <= tolerance &&
            LengthSquared(Cross(axis, other)) <= tolerance * tolerance) {
            const auto d = Dot(b.center - a.center, axis);
            const auto lo = std::max(-a.shape.halfHeight, d - b.shape.halfHeight);
            const auto hi = std::min(a.shape.halfHeight, d + b.shape.halfHeight);
            if (hi > lo) {
                const auto origin = a.center + n * (a.shape.radius - .5f * base.depth);
                for (float t : {lo, hi})
                    out.points[out.count++] = {n, base.depth, origin + axis * t};
            }
        }
    }
    if (!out.count)
        out.points[out.count++] = fallback;
    return out;
}
} // namespace shinkou::physics::simple
