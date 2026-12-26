#include "SimpleAngularSweep.h"
#include "SimpleDynamics.h"
#include "SimpleManifold.h"
#include "SimpleSweep.h"
#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <cmath>

namespace shinkou::physics {

// Intersect the two timelines. This preserves turns longer than 2*pi on a
// principal axis and every intermediate axis of the free-top integrator.
bool SimplePhysicsWorld::angular_impact(Impact &hit, float start, float dt) {
    const auto a = hit.a, b = hit.b;
    auto next = [&](std::size_t i, std::size_t k) {
        const auto &m = motions_[i];
        if (!m.rotates())
            return m.end;
        while (k < m.end && spins_[k].until <= start)
            ++k;
        return k;
    };
    auto ka = next(a, motions_[a].first), kb = next(b, motions_[b].first);
    while (start < dt) {
        auto end = dt;
        if (ka != motions_[a].end)
            end = std::min(end, spins_[ka].until);
        if (kb != motions_[b].end)
            end = std::min(end, spins_[kb].until);
        auto sample = [&](std::size_t i, std::size_t k, ShapeIndex shape,
                          simple::AngularMotion &path) {
            if (i == bodies_.size())
                return simple::Primitive(BodyDesc{}, simple::ground_plane());
            const auto &body = bodies_[i];
            const auto &m = motions_[i];
            const auto &d = body.desc;
            const auto &s = d.shapes[shape];
            const auto v = m.stopped ? math::Vec3{} : d.velocity;
            path.pivot = body.center() + v * (start - m.time);
            path.delta = v * (end - start);
            const auto rotation = orientation_at(i, k, start);
            if (k != m.end) {
                const float from = k == m.first ? m.time : spins_[k - 1].until;
                path.turn = spins_[k].turn * ((end - start) / (spins_[k].until - from));
            }
            simple::Primitive p(d, s);
            p.center = path.pivot + math::Rotate(rotation, s.localPosition - body.localCenter);
            p.rotation = rotation * s.localRotation;
            return p;
        };
        simple::AngularMotion ma{}, mb{};
        const auto left = sample(a, ka, hit.key.i, ma), right = sample(b, kb, hit.key.j, mb);
        simple::Contact c;
        float t;
        const auto result = simple::angular_trace(left, ma, right, mb, t, c);
        if (result == simple::AngularResult::Inconclusive)
            ++statistics_.lastAngularCcdUnresolved;
        if (result == simple::AngularResult::Hit) {
            hit.time = std::clamp(start + t * (end - start), start, end);
            hit.normal = c.normal;
            hit.point = c.point;
            hit.depth = c.depth;
            return true;
        }
        start = end;
        ka = next(a, ka);
        kb = next(b, kb);
    }
    return false;
}

// Each trajectory starts at its last impact time. A hit invalidates only
// predictions involving either moving endpoint. Unrelated shots retain their
// full step and their own impact budgets, even on a common static wall.
void SimplePhysicsWorld::advance_continuous(float dt) {
    const auto floor = bodies_.size();
    auto velocity = [&](std::size_t i) {
        return i == floor || motions_[i].stopped ? math::Vec3{} : bodies_[i].desc.velocity;
    };
    auto spinning = [&](std::size_t i) {
        return bodies_[i].sweepRadius > 0 && motions_[i].rotates() && motions_[i].travel > 0;
    };
    auto envelope = [&](std::size_t i) {
        auto &body = bodies_[i];
        update_bounds(body);
        const auto delta = velocity(i) * (dt - motions_[i].time);
        auto &box = body.bounds;
        if (spinning(i)) {
            // Maximum displacement of any support under rotation, capped
            // at the diameter. Endpoint bounds alone miss a spinning rod.
            const auto r = body.sweepRadius * std::min(2.f, motions_[i].travel);
            const math::Vec3 pad{r, r, r};
            box.min -= pad;
            box.max += pad;
        }
        box = math::Merge(box, {box.min + delta, box.max + delta});
    };
    for (std::size_t i = 0; i < bodies_.size(); ++i)
        if (bodies_[i].simulateShapes && bodies_[i].awake && !bodies_[i].desc.kinematic)
            envelope(i);
    prepare_tree();
    auto later = [](const Impact &a, const Impact &b) {
        return a.time == b.time ? b.key < a.key : a.time > b.time;
    };
    auto search = [&](std::size_t slot, const Impact *prior, float tolerance, std::size_t skip) {
        const auto bounds = bodies_[slot].bounds;
        // The compatibility floor has no BVH leaf or actor. Queue it at
        // its actual impact time so an earlier obstacle can change the path.
        const auto &body = bodies_[slot];
        const auto &motion = motions_[slot];
        if (config_.simpleGroundPlane && bounds.min.y <= 0 && body.desc.shapes.size() == 1 &&
            body.desc.shapes.front().type == ShapeType::Box && motion.time < dt &&
            (spinning(slot) || velocity(slot).y < 0)) {
            Impact hit{{InvalidBodyId, body.id, 0, 0},
                       floor,
                       slot,
                       {},
                       {},
                       0,
                       0,
                       0,
                       motion.revision,
                       spinning(slot)};
            ++statistics_.lastCcdTests;
            statistics_.lastAngularCcdTests += hit.angular;
            if (angular_impact(hit, motion.time, dt) &&
                !(prior && prior->a == floor && prior->b == slot && hit.time == motion.time &&
                  math::LengthSquared(hit.point - prior->point) <= simple::skin * simple::skin)) {
                impacts_.push_back(hit);
                std::push_heap(impacts_.begin(), impacts_.end(), later);
            }
        }
        for (std::size_t k = 0; k < tree_.size();) {
            const auto &node = tree_[k];
            if (!math::Overlaps(bounds, node.bounds)) {
                k = node.escape;
                continue;
            }
            ++k;
            if (node.escape != k)
                continue;
            const auto other = node.lastBody;
            if (other == slot || other == skip || !bodies_[other].simulateShapes ||
                (!prior && other < slot && bodies_[other].continuous()))
                continue;
            const auto a = std::min(slot, other), b = std::max(slot, other);
            const auto va = velocity(a), vb = velocity(b);
            const bool angular = spinning(a) || spinning(b);
            if (!angular && math::LengthSquared(vb - va) == 0)
                continue;
            const auto &ma = motions_[a], &mb = motions_[b];
            const float start = std::max(ma.time, mb.time);
            if (start >= dt)
                continue;
            const auto &left = bodies_[a], &right = bodies_[b];
            if (suppressed(left.id, right.id))
                continue;
            const auto &x = left.desc, &y = right.desc;
            for (std::size_t i = 0; i < x.shapes.size(); ++i) {
                const auto &sx = x.shapes[i];
                if (!sx.simulationEnabled)
                    continue;
                simple::Primitive p(x, sx);
                p.center += va * (start - ma.time);
                for (std::size_t j = 0; j < y.shapes.size(); ++j) {
                    const auto &sy = y.shapes[j];
                    if (!sy.simulationEnabled || !(sx.filter.layer & sy.filter.mask) ||
                        !(sy.filter.layer & sx.filter.mask))
                        continue;
                    // A convex pair cannot re-enter while its separating plane
                    // is opening. Only forgive roundoff for that exact pair
                    // immediately after its impulse. Other faces remain live.
                    const bool repeat = prior && a == prior->a && b == prior->b &&
                                        i == prior->key.i && j == prior->key.j;
                    if (!angular && repeat && math::Dot(vb - va, prior->normal) >= -tolerance)
                        continue;
                    ++statistics_.lastCcdTests;
                    const Pair key{left.id, right.id, ShapeIndex(i), ShapeIndex(j)};
                    if (angular) {
                        ++statistics_.lastAngularCcdTests;
                        Impact hit{key, a, b, {}, {}, 0, 0, ma.revision, mb.revision, true};
                        if (!angular_impact(hit, start, dt))
                            continue;
                        if (repeat && hit.time == start &&
                            math::Dot(hit.normal, prior->normal) > .9999f &&
                            math::LengthSquared(hit.point - prior->point) <=
                                simple::skin * simple::skin)
                            continue;
                        impacts_.push_back(hit);
                    } else {
                        simple::Primitive q(y, sy);
                        q.center += vb * (start - mb.time);
                        float t;
                        simple::Contact c;
                        if (!simple::sweep(p, va * (dt - start), q, vb * (dt - start), t, c) ||
                            math::Dot(vb - va, c.normal) >= 0)
                            continue;
                        impacts_.push_back({key, a, b, c.normal, c.point,
                                            std::min(dt, start + t * (dt - start)), c.depth,
                                            ma.revision, mb.revision});
                    }
                    std::push_heap(impacts_.begin(), impacts_.end(), later);
                }
            }
        }
    };
    for (std::size_t i = 0; i < bodies_.size(); ++i)
        if (bodies_[i].continuous())
            search(i, nullptr, 0, none);
    while (!impacts_.empty()) {
        std::pop_heap(impacts_.begin(), impacts_.end(), later);
        const auto hit = impacts_.back();
        impacts_.pop_back();
        if (hit.revisionA != motions_[hit.a].revision || hit.revisionB != motions_[hit.b].revision)
            continue;
        auto advance = [&](std::size_t i) {
            if (i == floor)
                return false;
            auto &body = bodies_[i];
            auto &m = motions_[i];
            if (!body.desc.dynamic || body.desc.kinematic || m.stopped)
                return false;
            advance_pose(i, hit.time);
            ++m.revision;
            body.invalidateImpulse = true;
            set_awake(body, true);
            return true;
        };
        const bool a = advance(hit.a), b = advance(hit.b);
        const float tolerance =
            8 * std::numeric_limits<float>::epsilon() *
            std::max(math::Length(velocity(hit.a)), math::Length(velocity(hit.b)));
        resolve_impact(hit);
        ++statistics_.lastCcdHits;
        statistics_.lastAngularCcdHits += hit.angular;
        auto refit = [&](std::size_t i) {
            auto &m = motions_[i];
            if (m.revision >= config_.maxCcdPasses && m.time < dt) {
                m.stopped = true;
                if (math::LengthSquared(bodies_[i].desc.velocity) > 0 ||
                    math::LengthSquared(bodies_[i].desc.angularVelocity) > 0)
                    ++statistics_.lastCcdClamps;
            } else if (m.time < dt)
                integrate_rotation(bodies_[i], dt - m.time, &m);
            envelope(i);
            auto node = bodies_[i].leaf;
            tree_[node].bounds = bodies_[i].bounds;
            while (node) {
                node = tree_[node].parent;
                refit_node(node);
            }
        };
        if (a)
            refit(hit.a);
        if (b)
            refit(hit.b);
        // Revisit compound endpoints once. A different shape on the same
        // actor may be the very next wall on a ricochet.
        if (a)
            search(hit.a, &hit, tolerance, none);
        if (b)
            search(hit.b, &hit, tolerance, a ? hit.a : none);
    }
    for (std::size_t i = 0; i < bodies_.size(); ++i)
        if (bodies_[i].awake && !bodies_[i].desc.kinematic)
            advance_pose(i, dt);
}

void SimplePhysicsWorld::resolve_impact(const Impact &hit) {
    auto *a = hit.a == bodies_.size() ? nullptr : &bodies_[hit.a].desc;
    auto &b = bodies_[hit.b].desc;
    const auto &sx = a ? a->shapes[hit.key.i] : simple::ground_plane();
    const auto &sy = b.shapes[hit.key.j];
    const auto &x = a ? sx.material : sy.material, &y = sy.material;
    const float wa =
        a && a->dynamic && !a->kinematic && !motions_[hit.a].stopped ? 1.f / a->mass : 0.f;
    const float wb = b.dynamic && !b.kinematic && !motions_[hit.b].stopped ? 1.f / b.mass : 0.f;
    // Impact face centroids avoid spurious torque at a symmetric box hit.
    auto point = hit.point;
    if (a && !hit.angular &&
        (sx.type == ShapeType::Box || sy.type == ShapeType::Box || sx.type == ShapeType::Capsule ||
         sy.type == ShapeType::Capsule)) {
        const auto patch = simple::manifold({*a, sx}, {b, sy}, {hit.normal, hit.depth, hit.point});
        if (patch.count > 1) {
            point = {};
            for (unsigned i = 0; i < patch.count; ++i)
                point += patch.points[i].point;
            point *= 1.f / patch.count;
        }
    }
    const auto ra = wa ? point - bodies_[hit.a].center() : math::Vec3{};
    const auto rb = point - bodies_[hit.b].center();
    const auto ia =
        wa ? simple::rotate_tensor(bodies_[hit.a].inverseInertia, a->rotation) : math::Mat3{};
    const auto ib =
        wb ? simple::rotate_tensor(bodies_[hit.b].inverseInertia, b.rotation) : math::Mat3{};
    const auto relative = (wb ? b.velocity + math::Cross(b.angularVelocity, rb) : math::Vec3{}) -
                          (wa ? a->velocity + math::Cross(a->angularVelocity, ra) : math::Vec3{});
    const float speed = math::Dot(relative, hit.normal);
    auto response = [&](math::Vec3 n) {
        return wa + wb + simple::angular_weight(ia, ra, n) + simple::angular_weight(ib, rb, n);
    };
    const float bounce = speed < -.5f ? std::min(x.restitution, y.restitution) : 0.f;
    const float normal = std::max(0.f, -(1 + bounce) * speed / response(hit.normal));
    auto impulse = hit.normal * normal;
    const auto tangent = relative - hit.normal * speed;
    const float slip = math::Length(tangent);
    if (slip > 0 && normal > 0) {
        const auto direction = tangent * (1.f / slip);
        const float stop = slip / response(direction);
        const float friction =
            stop <= normal * std::min(x.staticFriction, y.staticFriction)
                ? stop
                : std::min(stop, normal * std::min(x.dynamicFriction, y.dynamicFriction));
        impulse -= direction * friction;
    }
    if (wa) {
        a->position -= hit.normal * (hit.depth * (wa / (wa + wb)));
        a->velocity = limit_speed(a->velocity - impulse * wa, a->maxLinearVelocity);
        set_spin(bodies_[hit.a],
                 limit_speed(a->angularVelocity - simple::transform(ia, math::Cross(ra, impulse)),
                             a->maxAngularVelocity));
    }
    if (wb) {
        b.position += hit.normal * (hit.depth * (wb / (wa + wb)));
        b.velocity = limit_speed(b.velocity + impulse * wb, b.maxLinearVelocity);
        set_spin(bodies_[hit.b],
                 limit_speed(b.angularVelocity + simple::transform(ib, math::Cross(rb, impulse)),
                             b.maxAngularVelocity));
    }
    if (a && config_.enableContactEvents && sweptEvents_.size() < config_.contactEventCapacity) {
        ContactEvent event;
        event.bodyA = hit.key.a;
        event.bodyB = hit.key.b;
        event.shapeA = hit.key.i;
        event.shapeB = hit.key.j;
        if (config_.collectContactPoints) {
            event.normal = hit.normal;
            event.point = point;
            event.separation = -hit.depth;
            event.impulse = impulse;
        }
        sweptEvents_.push_back(event);
    }
}

void SimplePhysicsWorld::merge_impacts(std::size_t first) {
    // A bounced body can be far from its impact at the discrete endpoint.
    // Publish one event per shape pair, even if it also has a resting contact.
    auto key = [](const ContactEvent &e) { return Pair{e.bodyA, e.bodyB, e.shapeA, e.shapeB}; };
    auto less = [&](const ContactEvent &a, const ContactEvent &b) { return key(a) < key(b); };
    std::sort(sweptEvents_.begin(), sweptEvents_.end(), less);
    const auto discrete = currentPairs_.size();
    const auto cap = config_.contactEventCapacity;
    for (std::size_t i = 0; i < sweptEvents_.size();) {
        auto event = sweptEvents_[i++];
        const auto pair = key(event);
        while (i < sweptEvents_.size() && !(pair < key(sweptEvents_[i])))
            event.impulse += sweptEvents_[i++].impulse;
        const auto end = currentPairs_.begin() + discrete;
        const auto found = std::lower_bound(currentPairs_.begin(), end, pair);
        if (found != end && !(pair < *found)) {
            const auto index = first + std::size_t(found - currentPairs_.begin());
            if (index < contactEvents_.size()) {
                event.phase = contactEvents_[index].phase;
                event.impulse += contactEvents_[index].impulse;
                contactEvents_[index] = event;
            }
        } else if (currentPairs_.size() < cap) {
            currentPairs_.push_back(pair);
            event.phase = std::binary_search(activePairs_.begin(), activePairs_.end(), pair)
                              ? ContactPhase::Persist
                              : ContactPhase::Begin;
            if (contactEvents_.size() < cap)
                contactEvents_.push_back(event);
        }
    }
    std::sort(currentPairs_.begin(), currentPairs_.end());
    std::sort(contactEvents_.begin() + first, contactEvents_.end(), less);
    sweptEvents_.clear();
}

} // namespace shinkou::physics
