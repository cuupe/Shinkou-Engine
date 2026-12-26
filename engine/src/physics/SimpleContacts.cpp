#include "SimpleDynamics.h"
#include "SimpleManifold.h"
#include "shinkou/physics/SimplePhysicsWorld.h"

namespace shinkou::physics {
using namespace math;
namespace {
float extent(const ShapeDesc &s) {
    if (s.type == ShapeType::Plane)
        return std::numeric_limits<float>::max();
    if (s.type != ShapeType::Box)
        return s.radius;
    return std::min({s.halfExtents.x, s.halfExtents.y, s.halfExtents.z});
}
} // namespace

void SimplePhysicsWorld::SolverBody::impulse(Vec3 r, Vec3 value) {
    if (!weight)
        return;
    velocity += value * weight;
    omega += simple::transform(inverse, Cross(r, value));
}

SimplePhysicsWorld::ContactPoint SimplePhysicsWorld::corner(const Constraint &c, unsigned i) {
    const auto &r = c.rect;
    const bool right = i == 1 || i == 2, top = i >= 2;
    Vec3 offset{};
    offset[r.u] = right ? r.halfU : -r.halfU;
    offset[r.v] = top ? r.halfV : -r.halfV;
    ContactPoint p;
    p.armA = r.armA + offset;
    p.armB = r.armB + offset;
    const auto shift = c.normal * (.5f * r.depth);
    p.localA = p.armA + shift;
    p.localB = p.armB - shift;
    const float share =
        (right ? r.pressure.x : 1 - r.pressure.x) * (top ? r.pressure.y : 1 - r.pressure.y);
    p.lambda = c.lambda * share;
    p.tangent = c.tangent * share;
    p.bounce = c.bounce;
    return p;
}

void SimplePhysicsWorld::expand(Constraint &c, unsigned lane) {
    if (!c.rect)
        return;
    if (c.patch == none) {
        c.lane = lane;
        c.patch = patches_[lane].size();
        auto &patch = patches_[lane].emplace_back();
        for (unsigned i = 0; i < 4; ++i) {
            auto &p = patch[i];
            p = corner(c, i);
            if (c.cached < previous_.size()) {
                const auto old = corner(previous_[c.cached], i);
                p.lambda = old.lambda * warmScale_;
                p.tangent = old.tangent * warmScale_;
            }
        }
    }
    c.rect = {};
}

void SimplePhysicsWorld::constrain(Pair key, std::size_t a, std::size_t b, Vec3 normal, float depth,
                                   Vec3 point, std::size_t event) {
    const bool ground = a == bodies_.size();
    const auto &right = bodies_[b].desc;
    const auto &left = ground ? right : bodies_[a].desc;
    const auto &x = left.shapes[key.i], &y = right.shapes[key.j];
    const auto ca = ground ? Vec3{} : bodies_[a].center(), cb = bodies_[b].center();
    const auto v = (ground ? right.velocity : right.velocity - left.velocity);
    const auto va = ground ? Vec3{} : left.angularVelocity;
    const auto qa = ground ? Quat{} : Conjugate(left.rotation), qb = Conjugate(right.rotation);
    auto &c = constraints_.emplace_back();
    c.key = key;
    c.a = a;
    c.b = b;
    c.normal = normal;
    c.target = Dot(cb - ca, normal) + depth;
    c.event = event;
    c.staticFriction = std::min(x.material.staticFriction, y.material.staticFriction);
    c.dynamicFriction = std::min(x.material.dynamicFriction, y.material.dynamicFriction);
    const auto restitution = std::min(x.material.restitution, y.material.restitution);
    c.height = Dot(point, up_);
    // Stable shape keys survive compaction. Match local witnesses on BOTH
    // bodies one-to-one so a sliding corner cannot inherit a whole face load.
    while (previousCursor_ < previous_.size() && previous_[previousCursor_].key < key)
        ++previousCursor_;
    const auto *old = previousCursor_ < previous_.size() ? &previous_[previousCursor_] : nullptr;
    if (old && (key < old->key || config_.velocityIterations == 1 || warmScale_ < .5f ||
                warmScale_ > 2 || (!ground && bodies_[a].invalidateImpulse) ||
                bodies_[b].invalidateImpulse || Dot(normal, old->normal) < .995f))
        old = nullptr;
    const float scale = std::min(extent(x), extent(y));
    const float match = std::max(2 * simple::skin, .08f * scale);
    // Aligned boxes have the same separation and normal speed at every
    // corner. Keep the rectangle until a solver really needs the four rows.
    const auto aligned = [](const BodyDesc &d, const ShapeDesc &s) {
        return s.type == ShapeType::Box && d.rotation.x == 0 && d.rotation.y == 0 &&
               d.rotation.z == 0 && s.localRotation.x == 0 && s.localRotation.y == 0 &&
               s.localRotation.z == 0 && LengthSquared(d.angularVelocity) == 0;
    };
    if ((ground || aligned(left, x)) && aligned(right, y)) {
        const unsigned axis = normal.x ? 0 : normal.y ? 1 : 2;
        const unsigned u = (axis + 1) % 3, w = (axis + 2) % 3;
        const auto ax = left.position + x.localPosition;
        const auto by = right.position + y.localPosition;
        auto half = [&](unsigned t) {
            if (ground)
                return y.halfExtents[t];
            return .5f * (std::min(ax[t] + x.halfExtents[t], by[t] + y.halfExtents[t]) -
                          std::max(ax[t] - x.halfExtents[t], by[t] - y.halfExtents[t]));
        };
        const float hu = half(u), hv = half(w);
        if (hu > match && hv > match) {
            auto center = point;
            center[axis] =
                ground
                    ? -.5f * depth
                    : ax[axis] + .5f * ((by[axis] - ax[axis]) +
                                        normal[axis] * (x.halfExtents[axis] - y.halfExtents[axis]));
            auto &r = c.rect;
            r.armA = center - ca;
            r.armB = center - cb;
            r.depth = depth;
            r.halfU = hu;
            r.halfV = hv;
            r.u = u;
            r.v = w;
            const float speed = Dot(v, normal);
            c.bounce = speed < -.5f ? -restitution * speed : 0;
            // A single upper bound certifies all four one-to-one matches.
            // Smaller patches or partial overlap retain the per-point search.
            auto matched = [&] {
                if (!old->rect || old->bounce || c.bounce || old->rect.u != u)
                    return false;
                const auto &p = old->rect;
                Vec3 spread{};
                spread[u] = std::abs(p.halfU - hu);
                spread[w] = std::abs(p.halfV - hv);
                const auto shift = normal * (.5f * (depth - p.depth));
                const auto da = simple::absolute(r.armA - p.armA + shift) + spread;
                const auto db = simple::absolute(r.armB - p.armB - shift) + spread;
                return std::max(LengthSquared(da), LengthSquared(db)) < match * match;
            };
            if (!old || c.bounce || matched()) {
                const bool reused = old && !c.bounce && !old->bounce;
                c.cached = reused ? previousCursor_ : previous_.size();
                c.lambda = reused ? old->lambda * warmScale_ : 0.f;
                c.count = 4;
                statistics_.lastManifoldPoints += 4;
                statistics_.lastReusedPoints += reused ? 4 : 0;
                const float eps = std::max(1.e-6f, scale * 1.e-5f);
                c.centered = (ground || !left.dynamic || left.kinematic ||
                              LengthSquared(Cross(r.armA, normal)) <= eps * eps) &&
                             (!right.dynamic || right.kinematic ||
                              LengthSquared(Cross(r.armB, normal)) <= eps * eps);
                return;
            }
        }
    }
    const simple::Contact base{normal, depth, point};
    simple::Manifold patch{};
    if (ground) {
        patch = simple::manifold({BodyDesc{}, simple::ground_plane()}, {right, y}, base);
    } else
        patch = simple::manifold({left, x}, {right, y}, base);
    c.count = patch.count;
    statistics_.lastManifoldPoints += c.count;
    c.patch = patches_[0].size();
    auto &rows = patches_[0].emplace_back();
    // A change of feature or orientation can leave a subset of old corners.
    const Patch *cached = nullptr;
    if (old && old->rect) {
        auto &unpacked = oldPatches_[0].emplace_back();
        for (unsigned i = 0; i < 4; ++i)
            unpacked[i] = corner(*old, i);
        cached = &unpacked;
    } else if (old)
        cached = &oldPatches_[old->lane][old->patch];
    unsigned used = 0;
    Vec3 meanA{}, meanB{};
    for (unsigned i = 0; i < c.count; ++i) {
        const auto &hit = patch.points[i];
        auto &p = rows[i];
        const auto shift = normal * (.5f * hit.depth);
        p.armA = hit.point - ca;
        p.armB = hit.point - cb;
        p.localA = Rotate(qa, p.armA + shift);
        p.localB = Rotate(qb, p.armB - shift);
        meanA += p.armA;
        meanB += p.armB;
        const float speed =
            Dot(v + Cross(right.angularVelocity, p.armB) - Cross(va, p.armA), normal);
        p.bounce = speed < -.5f ? -restitution * speed : 0;
        c.bounce = std::max(c.bounce, p.bounce);
        if (!old || p.bounce)
            continue;
        unsigned best = old->count;
        float distance = match * match;
        for (unsigned j = 0; j < old->count; ++j) {
            const auto &q = (*cached)[j];
            if ((used & (1u << j)) || q.bounce)
                continue;
            const float error =
                std::max(LengthSquared(q.localA - p.localA), LengthSquared(q.localB - p.localB));
            if (error < distance) {
                best = j;
                distance = error;
            }
        }
        if (best == old->count)
            continue;
        used |= 1u << best;
        const auto &q = (*cached)[best];
        p.lambda = q.lambda * warmScale_;
        p.tangent = (q.tangent - normal * Dot(q.tangent, normal)) * warmScale_;
        c.lambda += p.lambda;
        ++statistics_.lastReusedPoints;
    }
    const float tolerance = std::max(1.e-6f, scale * 1.e-5f) * c.count;
    c.centered = (ground || !left.dynamic || left.kinematic ||
                  LengthSquared(Cross(meanA, normal)) <= tolerance * tolerance) &&
                 (!right.dynamic || right.kinematic ||
                  LengthSquared(Cross(meanB, normal)) <= tolerance * tolerance);
}

void SimplePhysicsWorld::solve_velocities(Island range, std::size_t firstJoint, unsigned lane) {
    const auto first = order_.begin() + range.first, end = order_.begin() + firstJoint;
    // Aligned, central impacts admit a single exact normal row. Keeping this
    // symmetric avoids artificial spin from the order of the four corners.
    bool axial = firstJoint == range.end;
    Vec3 axis{};
    if (axial && first != end)
        axis = constraints_[*first].normal;
    for (auto it = first; axial && it != end; ++it) {
        const auto &c = constraints_[*it];
        const auto &a = solverBodies_[c.a], &b = solverBodies_[c.b];
        axial = c.centered && LengthSquared(Cross(axis, c.normal)) < 1.e-12f &&
                LengthSquared(a.omega) == 0 && LengthSquared(b.omega) == 0 &&
                LengthSquared(Cross(axis, b.velocity - a.velocity)) < 1.e-14f;
    }
    // Sum kinetic work including angular cross terms. A stale estimate must
    // never turn last frame's inelastic impact into an active energy source.
    double work = 0;
    for (auto it = first; it != end; ++it) {
        auto &c = constraints_[*it];
        auto &a = solverBodies_[c.a], &b = solverBodies_[c.b];
        if (axial) {
            const auto j = c.normal * c.lambda;
            work += Dot(b.velocity - a.velocity, j) + .5 * (a.weight + b.weight) * LengthSquared(j);
            if (a.weight)
                a.velocity -= j * a.weight;
            if (b.weight)
                b.velocity += j * b.weight;
            continue;
        }
        expand(c, lane);
        for (unsigned i = 0; i < c.count; ++i) {
            auto &p = points(c)[i];
            p.normalMass =
                1.f / (a.weight + b.weight + simple::angular_weight(a.inverse, p.armA, c.normal) +
                       simple::angular_weight(b.inverse, p.armB, c.normal));
            if (p.lambda <= 0)
                continue;
            const auto j = c.normal * p.lambda + p.tangent;
            const auto before = b.velocity_at(p.armB) - a.velocity_at(p.armA);
            a.impulse(p.armA, -j);
            b.impulse(p.armB, j);
            work += .5 * Dot(j, before + b.velocity_at(p.armB) - a.velocity_at(p.armA));
        }
    }
    if (work > 0 || !std::isfinite(work)) {
        for (auto it = first; it != end; ++it) {
            auto &c = constraints_[*it];
            for (auto k : {c.a, c.b}) {
                auto &s = solverBodies_[k];
                if (s.weight) {
                    s.velocity = bodies_[k].desc.velocity;
                    s.omega = bodies_[k].desc.angularVelocity;
                }
            }
            c.lambda = 0;
            if (c.rect)
                continue;
            for (unsigned i = 0; i < c.count; ++i) {
                points(c)[i].lambda = 0;
                points(c)[i].tangent = {};
            }
        }
    }
    for (unsigned pass = 0; pass < config_.velocityIterations; ++pass) {
        bool changed = false;
        for (auto it = first; it != end; ++it) {
            auto &c = constraints_[*it];
            auto &a = solverBodies_[c.a], &b = solverBodies_[c.b];
            if (axial) {
                const auto closing = c.bounce - Dot(b.velocity - a.velocity, c.normal);
                const float next = std::max(0.f, c.lambda + closing / (a.weight + b.weight));
                const auto delta = c.normal * (next - c.lambda);
                if (a.weight)
                    a.velocity -= delta * a.weight;
                if (b.weight)
                    b.velocity += delta * b.weight;
                changed |= next != c.lambda;
                c.lambda = next;
                continue;
            }
            for (unsigned k = 0; k < c.count; ++k) {
                auto &p = points(c)[(pass & 1) ? c.count - 1 - k : k];
                const auto relative = b.velocity_at(p.armB) - a.velocity_at(p.armA);
                const float closing = p.bounce - Dot(relative, c.normal);
                const float next = std::max(0.f, p.lambda + closing * p.normalMass);
                if (next == 0 && p.lambda == 0)
                    continue;
                const auto j = c.normal * (next - p.lambda);
                a.impulse(p.armA, -j);
                b.impulse(p.armB, j);
                changed |= p.lambda != next;
                p.lambda = next;
                const auto v = b.velocity_at(p.armB) - a.velocity_at(p.armA);
                const auto slip = v - c.normal * Dot(v, c.normal);
                auto friction = p.tangent;
                const float speed2 = LengthSquared(slip);
                if (speed2 > 1.e-18f) {
                    const float rot = simple::angular_weight(a.inverse, p.armA, slip) +
                                      simple::angular_weight(b.inverse, p.armB, slip);
                    friction -= slip * (1.f / (a.weight + b.weight + rot / speed2));
                }
                const float f2 = LengthSquared(friction), hold = next * c.staticFriction;
                if (f2 > hold * hold)
                    friction *= std::min(1.f, next * c.dynamicFriction / std::sqrt(f2));
                const auto delta = friction - p.tangent;
                if (LengthSquared(delta) > 0) {
                    a.impulse(p.armA, -delta);
                    b.impulse(p.armB, delta);
                    changed = true;
                }
                p.tangent = friction;
            }
        }
        for (auto i = firstJoint; i < range.end; ++i)
            solve_joint(constraints_[order_[i]], false);
        if (firstJoint == range.end && !changed)
            break;
    }
    for (auto it = first; it != end; ++it) {
        auto &c = constraints_[*it];
        if (c.rect) {
            c.rect.pressure = {.5f, .5f};
            continue;
        }
        if (!axial)
            c.lambda = 0;
        for (unsigned i = 0; i < c.count; ++i) {
            auto &p = points(c)[i];
            if (axial) {
                p.lambda = c.lambda / c.count;
                p.tangent = {};
            } else {
                c.lambda += p.lambda;
                c.tangent += p.tangent;
            }
        }
    }
}
} // namespace shinkou::physics
