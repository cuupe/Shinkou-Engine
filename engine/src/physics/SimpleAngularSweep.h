#pragma once
#include "SimpleManifold.h"
#include "SimpleSweep.h"

namespace shinkou::physics::simple {

// World-space pivot at time zero, its linear displacement, and the signed
// rotation vector for the whole interval. A turn can exceed one revolution.
struct AngularMotion {
    Vec3 pivot{}, delta{}, turn{};
};

namespace angular_detail {

struct Path {
    const Primitive &start;
    D3 pivot, delta, turn, axis, offset, direction[3]{};
    double angle{}, radius{}, speed{}, reach{};
    unsigned count{};

    Path(const Primitive &s, const AngularMotion &motion)
        : start(s), pivot(motion.pivot), delta(motion.delta), turn(motion.turn),
          offset(D3(s.center) - pivot) {
        angle = std::sqrt(turn.norm2());
        if (angle > 0)
            axis = turn * (1 / angle);
        const auto q = s.rotation;
        const D3 v{q.x, q.y, q.z};
        auto rotate = [&](D3 x) {
            return x + v.cross(v.cross(x) + x * q.w) * (2 / (v.norm2() + double(q.w) * q.w));
        };
        speed = std::sqrt(turn.cross(offset).norm2());
        reach = speed > 0 ? std::sqrt(offset.norm2()) : 0;
        if (s.shape.type == ShapeType::Plane) {
            direction[0] = rotate(s.shape.planeNormal).unit();
            if (turn.cross(direction[0]).norm2() == 0)
                speed = angle = 0;
            return;
        }
        auto add = [&](D3 edge) {
            direction[count++] = edge;
            speed += std::sqrt(turn.cross(edge).norm2());
            reach += std::sqrt(edge.norm2());
        };
        if (s.shape.type == ShapeType::Box) {
            for (int i = 0; i < 3; ++i)
                add(rotate(basis[i]) * s.shape.halfExtents[i]);
        } else {
            radius = s.shape.radius;
            if (s.shape.type == ShapeType::Capsule && s.shape.halfHeight > 0)
                add(rotate(basis[1]) * s.shape.halfHeight);
        }
        if (speed == 0)
            angle = 0;
    }
};

struct Pose {
    const Path &path;
    D3 center, offset, edge[3]{};

    Pose(const Path &p, double t) : path(p) {
        const double s = std::sin(t * p.angle), c = std::cos(t * p.angle);
        auto rotate = [&](D3 x) {
            const auto v = p.axis.cross(x);
            return x + v * s + p.axis.cross(v) * (1 - c);
        };
        offset = rotate(p.offset);
        center = p.pivot + p.delta * t + offset;
        for (unsigned i = 0; i < p.count; ++i)
            edge[i] = rotate(p.direction[i]);
        if (plane())
            edge[0] = rotate(p.direction[0]);
    }
    bool plane() const {
        return path.start.shape.type == ShapeType::Plane;
    }
    double support(D3 n) const {
        double r = path.radius;
        for (unsigned i = 0; i < path.count; ++i)
            r += std::abs(n.dot(edge[i]));
        return r;
    }
    Primitive primitive(double t, D3 origin) const {
        auto p = path.start;
        p.center = (center - origin).value();
        const double half = .5 * t * path.angle;
        const auto v = path.axis * std::sin(half);
        p.rotation =
            Normalize(Quat{float(v.x), float(v.y), float(v.z), float(std::cos(half))} * p.rotation);
        return p;
    }
};

struct Gap {
    double distance;
    D3 normal;
    D3 coreA{}; // closest unrounded point relative to A's center
};

// The largest signed SAT gap is a lower bound on separation and the
// negative minimum translation distance for overlapping boxes.
inline Gap axes(const Pose &a, const Pose &b) {
    const auto p = b.center - a.center;
    Gap best{-std::numeric_limits<double>::infinity(), {}};
    auto test = [&](D3 n) {
        n = n.unit();
        const auto d = n.dot(p);
        const auto g = std::abs(d) - a.support(n) - b.support(n);
        if (g > best.distance)
            best = {g, n * std::copysign(1., d)};
    };
    for (const auto *s : {&a, &b})
        if (s->path.count == 3)
            for (auto e : s->edge)
                test(e);
    for (unsigned i = 0; i < a.path.count; ++i)
        for (unsigned j = 0; j < b.path.count; ++j) {
            const auto u = a.edge[i], v = b.edge[j], n = u.cross(v);
            if (n.norm2() > 1.e-24 * u.norm2() * v.norm2())
                test(n);
        }
    return best;
}

// Closest point pair on two capsule axes. A sphere is a zero-length axis.
inline D3 segments(const Pose &a, const Pose &b, D3 &coreA) {
    const auto u = a.edge[0], v = b.edge[0], p = b.center - a.center;
    const double uu = u.norm2(), vv = v.norm2(), uv = u.dot(v);
    const auto n = u.cross(v);
    double s =
        n.norm2() > 1.e-24 * uu * vv ? std::clamp(p.cross(v).dot(n) / n.norm2(), -1., 1.) : 0;
    const double t = vv > 0 ? std::clamp((uv * s - v.dot(p)) / vv, -1., 1.) : 0;
    if (uu > 0)
        s = std::clamp((uv * t + u.dot(p)) / uu, -1., 1.);
    coreA = u * s;
    return p + v * t - coreA;
}

// Minimize squared distance to the box along the capsule axis. Splitting
// at slab crossings leaves a quadratic on each of at most seven intervals.
inline D3 box_segment(const Pose &box, const Pose &other, D3 &coreOther) {
    const auto h = box.path.start.shape.halfExtents;
    D3 n[3];
    double p[3], v[3], cuts[8]{-1, 1};
    unsigned count = 2;
    for (int i = 0; i < 3; ++i) {
        n[i] = box.edge[i] * (1. / h[i]);
        p[i] = n[i].dot(other.center - box.center);
        v[i] = n[i].dot(other.edge[0]);
        if (v[i] != 0)
            for (double face : {-h[i], h[i]}) {
                const double t = (face - p[i]) / v[i];
                if (t > -1 && t < 1)
                    cuts[count++] = t;
            }
    }
    for (unsigned i = 1; i < count; ++i)
        for (unsigned j = i; j && cuts[j] < cuts[j - 1]; --j)
            std::swap(cuts[j], cuts[j - 1]);
    D3 best;
    for (unsigned k = 1; k < count; ++k) {
        const double mid = .5 * (cuts[k - 1] + cuts[k]);
        double num = 0, den = 0;
        for (int i = 0; i < 3; ++i) {
            const auto d = p[i] + mid * v[i];
            if (std::abs(d) > h[i]) {
                num += v[i] * (std::copysign(double(h[i]), d) - p[i]);
                den += v[i] * v[i];
            }
        }
        const double t = den > 0 ? std::clamp(num / den, cuts[k - 1], cuts[k]) : mid;
        D3 delta;
        for (int i = 0; i < 3; ++i) {
            const double d = p[i] + t * v[i];
            delta = delta + n[i] * (d - std::clamp(d, -double(h[i]), double(h[i])));
        }
        if (k == 1 || delta.norm2() < best.norm2()) {
            best = delta;
            coreOther = other.edge[0] * t;
        }
    }
    return best;
}

inline Gap separation(const Pose &a, const Pose &b) {
    if (a.plane() || b.plane()) {
        const auto n = a.plane() ? a.edge[0] : b.edge[0] * -1;
        return {n.dot(b.center - a.center) - a.support(n) - b.support(n), n};
    }
    const bool x = a.path.count == 3, y = b.path.count == 3;
    if (x && y)
        return axes(a, b);
    D3 coreA, delta;
    if (x) {
        D3 coreB;
        delta = box_segment(a, b, coreB);
        coreA = b.center - a.center + coreB - delta;
    } else if (y)
        delta = box_segment(b, a, coreA) * -1;
    else
        delta = segments(a, b, coreA);
    if (delta.norm2() == 0) {
        if (x || y)
            return axes(a, b);
        return {-a.path.radius - b.path.radius, {}};
    }
    const double length = std::sqrt(delta.norm2());
    return {length - a.path.radius - b.path.radius, delta * (1 / length), coreA};
}

inline double root(double g, double rate, double acceleration, double span) {
    if (g + span * (rate - .5 * acceleration * span) >= 0)
        return span;
    const double d = std::sqrt(rate * rate + 2 * acceleration * g);
    return rate < 0 ? 2 * g / (d - rate) : (d + rate) / acceleration;
}

// On the current separating axis each shape is an interval with half-width
// r + sum |n.edge|. Linearize every term, bounding its Taylor remainder
// with the maximum projected angular acceleration. The resulting concave
// lower bound cannot cross zero before its first positive root.
inline double advance(const Pose &a, const Pose &b, Gap gap, double margin, double span,
                      double speed, D3 dn, double angle) {
    const auto n = gap.normal, p = b.center - a.center;
    const auto v =
        b.path.delta - a.path.delta + b.path.turn.cross(b.offset) - a.path.turn.cross(a.offset);
    double rate = n.dot(v) + dn.dot(p), acceleration = 0;
    struct Switch {
        double time, value, slope;
    } changes[6];
    unsigned count = 0;
    for (const auto *s : {&a, &b}) {
        const auto &path = s->path;
        acceleration +=
            path.speed * (dn.norm2() > 0 ? path.angle : std::sqrt(path.turn.cross(n).norm2()));
        for (unsigned i = 0; i < path.count; ++i) {
            const auto e = s->edge[i];
            const double d = n.dot(e), r = n.dot(path.turn.cross(e)) + dn.dot(e);
            rate -= d == 0 ? std::abs(r) : std::copysign(1., d) * r;
            if (d * r < 0 && std::abs(d) < span * std::abs(r)) {
                unsigned j = count++;
                while (j && changes[j - 1].time > -d / r) {
                    changes[j] = changes[j - 1];
                    --j;
                }
                changes[j] = {-d / r, std::abs(d), std::abs(r)};
            }
        }
    }
    if (dn.norm2() > 0) {
        const double reach = std::sqrt(p.norm2()) + a.path.reach + b.path.reach + span * speed;
        acceleration += std::sqrt(dn.norm2()) * (2 * speed + angle * reach);
    }
    double g = gap.distance + margin;
    for (unsigned i = 0; i < count; ++i) {
        const auto &s = changes[i];
        if (g + s.time * (rate - .5 * acceleration * s.time) <= 0)
            break;
        g += 2 * s.value;
        rate -= 2 * s.slope;
    }
    return root(g, rate, acceleration, span);
}

inline double safe_step(const Pose &a, const Pose &b, Gap gap, double margin, double span,
                        double speed) {
    const auto n = gap.normal;
    if (a.plane() || b.plane()) {
        const auto &path = a.plane() ? a.path : b.path;
        return advance(a, b, gap, margin, span, speed, path.turn.cross(n), path.angle);
    }
    const auto fixed = advance(a, b, gap, margin, span, speed, {}, 0);
    if (fixed >= span)
        return span;
    // A fixed axis near a rotating face sees the fastest corner, even
    // when the actual contact is near the hinge. Also test a rotating
    // separating axis, tangent to the supporting edges to first order:
    // n'.e = -n.(omega x e). Each bound independently certifies its span.
    D3 dn, tangent;
    unsigned rank = 0;
    for (const auto *s : {&a, &b}) {
        for (unsigned i = 0; i < s->path.count && rank < 2; ++i) {
            auto e = s->edge[i];
            if (std::abs(n.dot(e)) > 1.e-8 * std::sqrt(e.norm2()))
                continue;
            e = e.unit();
            const auto slope = -n.dot(s->path.turn.cross(e));
            if (!rank) {
                tangent = n.cross(e).unit();
                dn = tangent.cross(n) * slope;
            } else {
                const auto d = tangent.dot(e);
                if (std::abs(d) < 1.e-5)
                    continue;
                dn = dn + tangent * ((slope - dn.dot(e)) / d);
            }
            ++rank;
        }
    }
    if (dn.norm2() == 0)
        return fixed;
    return std::max(fixed, advance(a, b, gap, margin, span, speed, dn, std::sqrt(dn.norm2())));
}

// An initially separating overlap may return later in the same turn.
// Bound the first possible exit, then resume the ordinary entry search.
inline double exit_step(const Pose &a, const Pose &b, Gap gap, double margin, double span,
                        double speed, double bound) {
    const auto &x = a.path, &y = b.path;
    const auto p = b.center - a.center;
    const double floor = (margin - gap.distance) / bound;
    const bool plane = a.plane() || b.plane();
    if (!plane && (x.radius > 0 || y.radius > 0)) {
        // Transport a pair of material points inside the two swept balls.
        // Distance to this fixed pair bounds minimum distance from above.
        const double d = gap.distance + x.radius + y.radius;
        if (d <= 0)
            return floor;
        const auto va = x.turn.cross(a.offset + gap.coreA);
        const auto vb = y.turn.cross(b.offset - p + gap.coreA + gap.normal * d);
        const auto v = y.delta - x.delta + vb - va;
        const double accel =
            x.angle * std::sqrt(va.norm2()) + y.angle * std::sqrt(vb.norm2()) + v.norm2() / d;
        return std::max(floor, root(margin - gap.distance, -gap.normal.dot(v), accel, span));
    }

    // A box overlap persists while every SAT interval overlaps. Use the
    // unnormalized edge cross products so parallelism has no singularity.
    const auto v = y.delta - x.delta + y.turn.cross(b.offset) - x.turn.cross(a.offset);
    const double accel = x.speed * x.angle + y.speed * y.angle;
    const double reach = std::sqrt(p.norm2()) + x.reach + y.reach + span * speed;
    auto limit = [&](D3 n, D3 dn, double dnMax, double ddnMax) {
        double r = x.radius + y.radius + margin, dr = 0;
        for (const auto *s : {&a, &b})
            for (unsigned i = 0; i < s->path.count; ++i) {
                const auto e = s->edge[i];
                const auto q = n.dot(e), dq = dn.dot(e) + n.dot(s->path.turn.cross(e));
                r += std::abs(q);
                dr += q == 0 ? std::abs(dq) : std::copysign(1., q) * dq;
            }
        const double h = n.dot(p), dh = dn.dot(p) + n.dot(v);
        const double curvature = accel + 2 * dnMax * speed + ddnMax * reach;
        span = root(std::max(0., r - h), dr - dh, curvature, span);
        if (!plane)
            span = root(std::max(0., r + h), dr + dh, curvature, span);
    };
    auto face = [&](D3 n, const Path &path) {
        const auto dn = path.turn.cross(n);
        const auto rate = std::sqrt(dn.norm2());
        limit(n, dn, rate, rate * path.angle);
    };
    if (plane)
        face(gap.normal, a.plane() ? x : y);
    else {
        for (const auto *s : {&a, &b})
            for (auto edge : s->edge)
                face(edge.unit(), s->path);
        for (auto left : a.edge)
            for (auto right : b.edge) {
                const auto u = left.unit(), w = right.unit(), axis = u.cross(w);
                const auto du = x.turn.cross(u), dw = y.turn.cross(w);
                const double ru = std::sqrt(du.norm2()), rw = std::sqrt(dw.norm2());
                if (axis.norm2() == 0 && (ru + rw == 0 || (x.turn - y.turn).norm2() == 0))
                    continue;
                limit(axis, du.cross(w) + u.cross(dw), ru + rw,
                      ru * x.angle + rw * y.angle + 2 * ru * rw);
            }
    }
    return std::max(floor, span);
}

// Recover witnesses only for candidate impacts. Work near the first shape
// to keep torque arms precise. At a simultaneous edge/face contact choose
// the fastest inward point, averaging ties for a symmetric impact.
inline bool inward(const Pose &a, const Pose &b, Gap gap, double t, double threshold,
                   Contact &contact) {
    if (gap.normal.norm2() == 0)
        return false;
    const auto x = a.primitive(t, a.center), y = b.primitive(t, a.center);
    Contact base;
    if (!collide(x, y, base))
        return false;
    base.normal = gap.normal.value();
    base.depth = float(std::max(0., -gap.distance));
    const auto patch = manifold(x, y, base);
    const auto va = a.path.delta + a.path.turn.cross(a.offset);
    const auto vb = b.path.delta + b.path.turn.cross(a.center - b.center + b.offset);
    // The discrete manifold admits neighboring points within the contact
    // skin. Only the leading surface witnesses belong to the first impact.
    const double projection = a.support(gap.normal) + .5 * gap.distance;
    auto error = [&](unsigned i) {
        return std::abs(gap.normal.dot(patch.points[i].point) - projection);
    };
    double closest = error(0);
    for (unsigned i = 1; i < patch.count; ++i)
        closest = std::min(closest, error(i));
    const double tolerance = 2 * std::numeric_limits<float>::epsilon() *
                             (a.path.radius + b.path.radius + a.path.reach + b.path.reach);
    double best = -threshold;
    D3 point;
    unsigned count = 0;
    for (unsigned i = 0; i < patch.count; ++i) {
        if (error(i) > closest + tolerance)
            continue;
        const D3 r = patch.points[i].point;
        const double speed = gap.normal.dot(vb - va + (b.path.turn - a.path.turn).cross(r));
        if (speed < best - threshold || (!count && speed < best)) {
            best = speed;
            point = r;
            count = 1;
        } else if (count && std::abs(speed - best) <= threshold) {
            point = point + r;
            ++count;
        }
    }
    if (!count)
        return false;
    contact = {base.normal, t == 0 ? base.depth : 0.f, (a.center + point * (1. / count)).value()};
    return true;
}
} // namespace angular_detail

// Only a completed search may discard a native speculative contact.
enum class AngularResult { Miss, Hit, Inconclusive };

inline AngularResult angular_trace(const Primitive &a, const AngularMotion &ma, const Primitive &b,
                                   const AngularMotion &mb, float &fraction, Contact &contact) {
    using namespace angular_detail;
    if (a.shape.type > ShapeType::Plane || b.shape.type > ShapeType::Plane ||
        (a.shape.type == ShapeType::Plane && b.shape.type == ShapeType::Plane))
        return AngularResult::Inconclusive;
    const Path x(a, ma), y(b, mb);
    if (x.angle == 0 && y.angle == 0)
        return sweep(a, ma.delta, b, mb.delta, fraction, contact) ? AngularResult::Hit
                                                                  : AngularResult::Miss;
    const double speed = std::sqrt((y.delta - x.delta).norm2()) + x.speed + y.speed;
    const double scale = x.radius + y.radius + x.reach + y.reach;
    double bound = speed;
    if (a.shape.type == ShapeType::Plane || b.shape.type == ShapeType::Plane)
        bound += (a.shape.type == ShapeType::Plane ? x.angle : y.angle) *
                 (scale + speed + std::sqrt((x.pivot - y.pivot).norm2()));
    if (!(bound > 0) || !std::isfinite(bound + scale + x.angle + y.angle))
        return AngularResult::Inconclusive;
    const double margin = 1.e-12 * scale;
    const double slop = 2 * std::numeric_limits<float>::epsilon() * scale;
    const double threshold = 2 * std::numeric_limits<float>::epsilon() * bound;
    // Search for verified entries, including re-entry after an initially
    // separating contact. A tangent never penetrates the roundoff margin.
    bool inside = false;
    double t = 0;
    const unsigned budget = 192 + unsigned(std::min(4096., 32 * (x.angle + y.angle)));
    for (unsigned i = 0; i < budget; ++i) {
        const Pose left(x, t), right(y, t);
        const auto gap = separation(left, right);
        if (t == 0) {
            // For a touching box corner one axis can close as a second
            // opens. Require entry on all axes before snapping back to 0.
            inside = gap.distance < -.5 * margin;
            if (inside && inward(left, right, gap, t, threshold, contact)) {
                fraction = 0;
                return AngularResult::Hit;
            }
        }
        if (gap.distance >= 0)
            inside = false;
        if (!inside && (gap.distance < -.5 * margin || (t == 1 && gap.distance <= margin))) {
            if (inward(left, right, gap, t, threshold, contact)) {
                fraction = t * bound <= slop ? 0.f : float(t);
                return AngularResult::Hit;
            }
            inside = true;
        }
        if (t == 1)
            return AngularResult::Miss;
        const double step = inside ? exit_step(left, right, gap, margin, 1 - t, speed, bound)
                                   : safe_step(left, right, gap, margin, 1 - t, speed);
        if (!(step > 0) || t + step == t)
            return AngularResult::Inconclusive;
        t = std::min(1., t + step);
    }
    return AngularResult::Inconclusive;
}
} // namespace shinkou::physics::simple
