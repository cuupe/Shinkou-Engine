#include "shinkou/physics/SimplePhysicsWorld.h"
#include "PhysicsCommon.h"
#include "SimpleCollision.h"
#include "SimpleDynamics.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace shinkou::physics {
namespace {

bool simulates(const ShapeDesc &shape) {
    return shape.simulationEnabled && shape.filter.layer && shape.filter.mask;
}

// The Simple backend uses an oriented local bounds proxy for mesh queries.
// Cache it once and drop the mesh storage. Mesh simulation requires PhysX.
void prepare_mesh(ShapeDesc &s) {
    math::Aabb box{s.vertices.front(), s.vertices.front()};
    for (auto v : s.vertices)
        box = math::Merge(box, {v, v});
    s.localPosition += math::Rotate(s.localRotation, box.min * .5f + box.max * .5f);
    s.halfExtents = box.max * .5f - box.min * .5f;
    s.simulationEnabled = false;
    std::vector<math::Vec3>().swap(s.vertices);
    std::vector<std::uint32_t>().swap(s.indices);
}

} // namespace

math::Vec3 SimplePhysicsWorld::limit_speed(math::Vec3 velocity, float limit) {
    const auto squared = math::LengthSquared(velocity);
    if (!std::isfinite(squared)) {
        const double length =
            std::hypot(double(velocity.x), double(velocity.y), double(velocity.z));
        return std::isfinite(length) ? velocity * float(std::min(1., limit / length))
                                     : math::Vec3{};
    }
    return squared > limit * limit ? velocity * (limit / std::sqrt(squared)) : velocity;
}

SimplePhysicsWorld::SimplePhysicsWorld(const PhysicsWorldConfig &config)
    : config_(detail::sanitize(config)) {
    gravity_ = config_.gravity;
    if (config_.enableContactEvents) {
        contactEvents_.reserve(config_.contactEventCapacity);
        currentPairs_.reserve(config_.contactEventCapacity);
        activePairs_.reserve(config_.contactEventCapacity);
    }
}

SimplePhysicsWorld::Body *SimplePhysicsWorld::find_body(BodyId id) noexcept {
    const auto it = bodyLookup_.find(id);
    if (it == bodyLookup_.end() || it->second >= bodies_.size())
        return nullptr;
    Body &body = bodies_[it->second];
    return body.alive ? &body : nullptr;
}

const SimplePhysicsWorld::Body *SimplePhysicsWorld::find_body(BodyId id) const noexcept {
    const auto it = bodyLookup_.find(id);
    if (it == bodyLookup_.end() || it->second >= bodies_.size())
        return nullptr;
    const Body &body = bodies_[it->second];
    return body.alive ? &body : nullptr;
}

BodyId SimplePhysicsWorld::create_body(const BodyDesc &input) {
    if (!detail::valid_body(input) || !detail::finite_vec3(input.halfExtents)) {
        lastError_ = "invalid body description";
        return InvalidBodyId;
    }
    BodyDesc desc = input;
    if (desc.shapes.empty()) {
        desc.shapes.push_back(ShapeDesc::box(desc.halfExtents));
        desc.shapes.front().material = config_.defaultMaterial;
    }
    desc.rotation = math::Normalize(desc.rotation);
    if (desc.dynamic && !desc.kinematic && desc.mass <= math::Epsilon)
        desc.mass = 1.0f;
    if (!desc.dynamic)
        desc.kinematic = false;
    if (!desc.dynamic || !desc.enabled || desc.kinematic || !desc.startAwake) {
        desc.velocity = {};
        desc.angularVelocity = {};
    }
    if (!math::IsFinite(desc.linearDamping) || desc.linearDamping < 0.0f)
        desc.linearDamping = 0.05f;
    if (!math::IsFinite(desc.angularDamping) || desc.angularDamping < 0.0f)
        desc.angularDamping = 0.05f;
    if (!math::IsFinite(desc.maxLinearVelocity) || desc.maxLinearVelocity < 0.0f)
        desc.maxLinearVelocity = 1000.0f;
    if (!math::IsFinite(desc.maxAngularVelocity) || desc.maxAngularVelocity < 0.0f)
        desc.maxAngularVelocity = 1000.0f;
    bool simulation = false, queries = false;
    for (ShapeDesc &shape : desc.shapes) {
        if (!detail::valid_shape(shape) || (shape.type == ShapeType::Plane && desc.dynamic)) {
            lastError_ = "invalid shape description or non-static plane";
            return InvalidBodyId;
        }
        shape.localRotation = math::Normalize(shape.localRotation);
        if (shape.type == ShapeType::Plane)
            shape.planeNormal = math::Normalize(shape.planeNormal);
        if (shape.type == ShapeType::ConvexMesh || shape.type == ShapeType::TriangleMesh)
            prepare_mesh(shape);
        shape.filter = detail::combined_filter(desc.filter, shape.filter);
        if (!shape.material.valid())
            shape.material = config_.defaultMaterial;
        simulation |= simulates(shape);
        queries |= shape.queryEnabled && shape.filter.layer;
    }
    // Monotonic ids also give a stable contact order after compaction.
    if (nextId_ == InvalidBodyId) {
        lastError_ = "body id space exhausted";
        return InvalidBodyId;
    }
    Body body{nextId_,
              std::move(desc),
              {},
              {},
              true,
              false,
              input.enabled && simulation,
              input.enabled && queries};
    if (!simple::mass_properties(body.desc, body.localCenter, body.inertia, body.inverseInertia)) {
        lastError_ = "body inertia is outside the representable range";
        return InvalidBodyId;
    }
    set_spin(body, body.desc.angularVelocity);
    body.offsetCenter = body.localCenter.x != 0 || body.localCenter.y != 0 || body.localCenter.z != 0;
    // Only the centerline of a rounded solid moves with rotation. A centered
    // sphere keeps using the exact linear sweep even when it spins rapidly.
    if (body.simulateShapes && body.desc.dynamic && !body.desc.kinematic) {
        for (const auto &shape : body.desc.shapes) {
            if (!simulates(shape))
                continue;
            const float offset = math::Length(shape.localPosition - body.localCenter);
            const float radius = shape.type == ShapeType::Box ? math::Length(shape.halfExtents)
                                 : shape.type == ShapeType::Capsule ? shape.halfHeight : 0.f;
            body.sweepRadius = std::max(body.sweepRadius, offset + radius);
        }
    }
    if (body.simulateShapes || body.queryShapes) {
        update_bounds(body);
        if (!math::IsValidAabb(body.bounds)) {
            lastError_ = "shape bounds exceed world coordinates";
            return InvalidBodyId;
        }
    }
    const auto id = nextId_++;
    bodyLookup_.emplace(id, bodies_.size());
    bodies_.push_back(std::move(body));
    topologyDirty_ = true;
    simulatedBodies_ += bodies_.back().simulateShapes;
    continuousBodies_ += bodies_.back().continuous();
    ++statistics_.bodyCount;
    if (input.dynamic)
        ++statistics_.dynamicBodyCount;
    set_awake(bodies_.back(), input.startAwake);
    lastError_.clear();
    return id;
}

void SimplePhysicsWorld::set_awake(Body &body, bool awake) {
    awake &= body.desc.dynamic && body.desc.enabled;
    if (awake == body.awake)
        return;
    body.awake = awake;
    if (awake)
        ++statistics_.activeDynamicBodyCount;
    else
        --statistics_.activeDynamicBodyCount;
}

void SimplePhysicsWorld::destroy_body(BodyId id) {
    auto *body = find_body(id);
    if (!body)
        return;
    set_awake(*body, false);
    remove_body_joints(id);
    --statistics_.bodyCount;
    statistics_.dynamicBodyCount -= body->desc.dynamic;
    simulatedBodies_ -= body->simulateShapes;
    continuousBodies_ -= body->continuous();
    body->alive = false;
    body->simulateShapes = body->queryShapes = false;
    std::vector<ShapeDesc>().swap(body->desc.shapes);
    bodyLookup_.erase(id);
    topologyDirty_ = true;
    activePairs_.erase(std::remove_if(activePairs_.begin(), activePairs_.end(),
                                      [id](const Pair &p) { return p.a == id || p.b == id; }),
                       activePairs_.end());
    // Keep creation order for both bulk reads and the sequential solver.
    // Amortize compaction instead of moving the tail for every destruction.
    if (bodies_.size() - statistics_.bodyCount > statistics_.bodyCount / 3) {
        bodies_.erase(
            std::remove_if(bodies_.begin(), bodies_.end(), [](const Body &b) { return !b.alive; }),
            bodies_.end());
        for (std::size_t i = 0; i < bodies_.size(); ++i)
            bodyLookup_.at(bodies_[i].id) = i;
    }
}

bool SimplePhysicsWorld::is_valid(BodyId id) const noexcept {
    return find_body(id) != nullptr;
}

bool SimplePhysicsWorld::get_body_state(BodyId id, BodyState &output) const noexcept {
    const Body *body = find_body(id);
    if (!body)
        return false;
    output.body = body->id;
    output.position = body->desc.position;
    output.rotation = body->desc.rotation;
    output.linearVelocity = body->desc.velocity;
    output.angularVelocity = body->desc.angularVelocity;
    output.centerOfMass = body->center();
    output.angularMomentum = body->momentum;
    output.userData = body->desc.userData;
    output.dynamic = body->desc.dynamic;
    output.kinematic = body->desc.kinematic;
    output.awake = body->awake;
    output.enabled = body->desc.enabled;
    return true;
}

void SimplePhysicsWorld::get_body_ids(std::vector<BodyId> &output) const {
    output.clear();
    output.reserve(statistics_.bodyCount);
    for (const Body &body : bodies_)
        if (body.alive)
            output.push_back(body.id);
}

void SimplePhysicsWorld::get_body_states(std::vector<BodyState> &output) const {
    output.clear();
    output.reserve(statistics_.bodyCount);
    for (const Body &body : bodies_) {
        if (!body.alive)
            continue;
        BodyState state;
        state.body = body.id;
        state.position = body.desc.position;
        state.rotation = body.desc.rotation;
        state.linearVelocity = body.desc.velocity;
        state.angularVelocity = body.desc.angularVelocity;
        state.centerOfMass = body.center();
        state.angularMomentum = body.momentum;
        state.userData = body.desc.userData;
        state.dynamic = body.desc.dynamic;
        state.kinematic = body.desc.kinematic;
        state.awake = body.awake;
        state.enabled = body.desc.enabled;
        output.push_back(state);
    }
}

bool SimplePhysicsWorld::set_body_transform(BodyId id, math::Vec3 position, math::Quat rotation,
                                            bool wake) {
    if (!detail::finite_vec3(position) || !detail::finite_quat(rotation)) {
        lastError_ = "invalid body transform";
        return false;
    }
    Body *body = find_body(id);
    if (!body)
        return false;
    const auto oldPosition = body->desc.position;
    const auto oldRotation = body->desc.rotation;
    body->desc.position = position;
    body->desc.rotation = math::Normalize(rotation);
    if (body->simulateShapes || body->queryShapes) {
        refit_body(*body);
        if (!math::IsValidAabb(body->bounds)) {
            body->desc.position = oldPosition;
            body->desc.rotation = oldRotation;
            refit_body(*body);
            lastError_ = "shape bounds exceed world coordinates";
            return false;
        }
    }
    set_spin(*body, body->desc.angularVelocity);
    body->invalidateImpulse = true;
    if (wake)
        set_awake(*body, true);
    return true;
}

bool SimplePhysicsWorld::set_linear_velocity(BodyId id, math::Vec3 velocity) {
    if (!detail::finite_vec3(velocity))
        return false;
    Body *body = find_body(id);
    if (!body || !body->desc.enabled || !body->desc.dynamic || body->desc.kinematic)
        return false;
    body->desc.velocity = velocity;
    body->invalidateImpulse = true;
    set_awake(*body, true);
    return true;
}

bool SimplePhysicsWorld::set_angular_velocity(BodyId id, math::Vec3 velocity) {
    if (!detail::finite_vec3(velocity))
        return false;
    Body *body = find_body(id);
    if (!body || !body->desc.enabled || !body->desc.dynamic || body->desc.kinematic)
        return false;
    set_spin(*body, velocity);
    body->invalidateImpulse = true;
    set_awake(*body, true);
    return true;
}

bool SimplePhysicsWorld::add_force(BodyId id, math::Vec3 force) {
    if (!detail::finite_vec3(force))
        return false;
    Body *body = find_body(id);
    if (!body || !body->desc.enabled || !body->desc.dynamic || body->desc.kinematic)
        return false;
    if (!detail::finite_vec3(body->force + force))
        return false;
    body->force += force;
    set_awake(*body, true);
    return true;
}

bool SimplePhysicsWorld::add_torque(BodyId id, math::Vec3 torque) {
    if (!detail::finite_vec3(torque))
        return false;
    Body *body = find_body(id);
    if (!body || !body->desc.enabled || !body->desc.dynamic || body->desc.kinematic)
        return false;
    if (!detail::finite_vec3(body->torque + torque))
        return false;
    body->torque += torque;
    set_awake(*body, true);
    return true;
}

bool SimplePhysicsWorld::set_kinematic_target(BodyId id, math::Vec3 position, math::Quat rotation) {
    Body *body = find_body(id);
    if (!body || !body->desc.enabled || !body->desc.dynamic || !body->desc.kinematic ||
        !detail::finite_vec3(position) || !detail::finite_quat(rotation))
        return false;
    return set_body_transform(id, position, rotation, true);
}

void SimplePhysicsWorld::update_bounds(Body &body) {
    bool first = true;
    for (const auto &shape : body.desc.shapes) {
        if (!simulates(shape) && !shape.queryEnabled)
            continue;
        const auto box = simple::Primitive(body.desc, shape).bounds();
        body.bounds = first ? box : math::Merge(body.bounds, box);
        first = false;
    }
}

void SimplePhysicsWorld::rebuild_tree(std::size_t begin, std::size_t end, std::size_t parent) {
    const auto node = tree_.size();
    const auto slot = slots_[begin];
    const Body &body = bodies_[slot];
    tree_.push_back({body.bounds, parent, node + 1, slot, body.desc.dynamic});
    if (end - begin == 1) {
        bodies_[slot].leaf = node;
        return;
    }
    auto center = [&](std::size_t i) {
        const auto &box = bodies_[i].bounds;
        return box.min * .5f + box.max * .5f;
    };
    math::Aabb centers{center(slot), center(slot)};
    for (auto i = begin + 1; i < end; ++i) {
        const auto c = center(slots_[i]);
        centers = math::Merge(centers, {c, c});
    }
    const auto size = centers.max - centers.min;
    int axis = size.x >= size.y ? 0 : 1;
    if (size.z > size[axis])
        axis = 2;
    const auto middle = begin + (end - begin) / 2;
    std::nth_element(slots_.begin() + begin, slots_.begin() + middle, slots_.begin() + end,
                     [&](std::size_t i, std::size_t j) {
                         const auto a = center(i)[axis], b = center(j)[axis];
                         return a == b ? i < j : a < b;
                     });
    rebuild_tree(begin, middle, node);
    rebuild_tree(middle, end, node);
    tree_[node].escape = tree_.size();
    const auto &left = tree_[node + 1], &right = tree_[left.escape];
    tree_[node].lastBody = std::max(left.lastBody, right.lastBody);
    tree_[node].dynamic = left.dynamic || right.dynamic;
    refit_node(node);
}

void SimplePhysicsWorld::refit_node(std::size_t index) {
    const auto &left = tree_[index + 1];
    tree_[index].bounds = math::Merge(left.bounds, tree_[left.escape].bounds);
}

void SimplePhysicsWorld::refit_body(Body &body) {
    update_bounds(body);
    if (topologyDirty_)
        return;
    auto node = body.leaf;
    tree_[node].bounds = body.bounds;
    while (node) {
        node = tree_[node].parent;
        refit_node(node);
    }
}

void SimplePhysicsWorld::prepare_tree() {
    // Sum finite internal spans as a cheap signal for a degraded partition.
    // Exclude infinite planes and their ancestors from this heuristic.
    auto treeCost = [&]() {
        double cost = 0;
        for (std::size_t i = tree_.size(); i-- > 0;) {
            auto &node = tree_[i];
            if (node.escape == i + 1) {
                node.bounds = bodies_[node.lastBody].bounds;
            } else {
                refit_node(i);
                const auto span = node.bounds.max - node.bounds.min;
                const double sum = double(span.x) + span.y + span.z;
                if (std::isfinite(sum))
                    cost += sum;
            }
        }
        return cost;
    };
    if (!topologyDirty_ && treeCost() <= 2. * buildCost_)
        return;
    slots_.clear();
    for (std::size_t i = 0; i < bodies_.size(); ++i)
        if (bodies_[i].simulateShapes || bodies_[i].queryShapes)
            slots_.push_back(i);
    tree_.clear();
    if (!slots_.empty()) {
        tree_.reserve(2 * slots_.size() - 1);
        rebuild_tree(0, slots_.size(), 0);
    }
    topologyDirty_ = false;
    buildCost_ = treeCost();
}

void SimplePhysicsWorld::solve_contacts() {
    for (std::size_t i = 0; i < bodies_.size(); ++i) {
        auto &a = bodies_[i];
        if (!a.simulateShapes)
            continue;
        auto first = i + 1;
        unsigned retries = 0;
        while (first < bodies_.size()) {
            // For small worlds and very dense chains, bound the re-query cost
            // by scanning the remaining suffix once in the original order.
            if (bodies_.size() <= 16 || retries >= 3) {
                for (auto j = first; j < bodies_.size(); ++j) {
                    auto &b = bodies_[j];
                    if (b.simulateShapes && (a.desc.dynamic || b.desc.dynamic) &&
                        math::Overlaps(a.bounds, b.bounds))
                        solve_pair(a, b);
                }
                break;
            }
            candidates_.clear();
            for (std::size_t k = 0; k < tree_.size();) {
                const auto &node = tree_[k];
                if (node.lastBody < first || (!a.desc.dynamic && !node.dynamic) ||
                    !math::Overlaps(a.bounds, node.bounds)) {
                    k = node.escape;
                    continue;
                }
                if (node.escape == k + 1 && bodies_[node.lastBody].simulateShapes)
                    candidates_.push_back(node.lastBody);
                ++k;
            }
            std::sort(candidates_.begin(), candidates_.end());
            first = bodies_.size();
            for (const auto j : candidates_) {
                if (solve_pair(a, bodies_[j])) {
                    // A moved. Previously disjoint higher slots may now touch.
                    first = j + 1;
                    ++retries;
                    break;
                }
            }
        }
    }
}

bool SimplePhysicsWorld::solve_pair(Body &left, Body &right) {
    if (suppressed(left.id, right.id))
        return false;
    auto &a = left.desc, &b = right.desc;
    const float wa = a.dynamic && !a.kinematic ? 1.f / a.mass : 0.f;
    const float wb = b.dynamic && !b.kinematic ? 1.f / b.mass : 0.f;
    const float sum = wa + wb;
    bool moved = false;
    for (std::size_t i = 0; i < a.shapes.size(); ++i) {
        const auto &x = a.shapes[i];
        if (!simulates(x))
            continue;
        for (std::size_t j = 0; j < b.shapes.size(); ++j) {
            const auto &y = b.shapes[j];
            if (!y.simulationEnabled || !(x.filter.layer & y.filter.mask) ||
                !(y.filter.layer & x.filter.mask))
                continue;
            simple::Contact c;
            if (!simple::collide({a, x}, {b, y}, c))
                continue;
            const Pair pair{left.id, right.id, ShapeIndex(i), ShapeIndex(j)};
            const bool report =
                config_.enableContactEvents && currentPairs_.size() < config_.contactEventCapacity;
            const auto eventIndex = report && contactEvents_.size() < config_.contactEventCapacity
                                        ? contactEvents_.size()
                                        : none;
            if (sum > 0 && (left.awake || right.awake || c.depth > 0)) {
                constrain(pair, &left - bodies_.data(), &right - bodies_.data(), c.normal, c.depth,
                          c.point, eventIndex);
                // A new penetration may bring a previously disjoint leaf into
                // the query. Defer small resting loads to their island so that
                // every box in a stack need not refit the same tree branches.
                const bool resting = config_.positionIterations > 1 &&
                                     constraints_.back().lambda > 0 && c.depth <= restingDepth_;
                if (c.depth > 0 && !resting) {
                    if (wa) {
                        a.position -= c.normal * (c.depth * (wa / sum));
                        set_awake(left, true);
                    }
                    if (wb) {
                        b.position += c.normal * (c.depth * (wb / sum));
                        set_awake(right, true);
                    }
                    moved = true;
                }
            }
            if (!report)
                continue;
            currentPairs_.push_back(pair);
            if (contactEvents_.size() >= config_.contactEventCapacity)
                continue;
            ContactEvent event;
            event.bodyA = pair.a;
            event.bodyB = pair.b;
            event.shapeA = pair.i;
            event.shapeB = pair.j;
            if (config_.collectContactPoints) {
                event.point = c.point;
                event.normal = c.normal;
                event.separation = -c.depth;
            }
            event.phase = std::binary_search(activePairs_.begin(), activePairs_.end(), pair)
                              ? ContactPhase::Persist
                              : ContactPhase::Begin;
            contactEvents_.push_back(event);
        }
    }
    if (moved && wb)
        refit_body(right);
    if (moved && wa)
        refit_body(left);
    return moved && wa;
}

void SimplePhysicsWorld::finish_contacts() {
    // Both buffers are in body/shape order, so End events are deterministic.
    auto next = currentPairs_.begin();
    for (const auto &old : activePairs_) {
        if (contactEvents_.size() >= config_.contactEventCapacity)
            break;
        while (next != currentPairs_.end() && *next < old)
            ++next;
        if (next == currentPairs_.end() || old < *next) {
            ContactEvent event;
            event.bodyA = old.a;
            event.bodyB = old.b;
            event.shapeA = old.i;
            event.shapeB = old.j;
            event.phase = ContactPhase::End;
            contactEvents_.push_back(event);
        }
    }
    activePairs_.swap(currentPairs_);
    currentPairs_.clear();
}

void SimplePhysicsWorld::set_gravity(math::Vec3 gravity) noexcept {
    if (!detail::finite_vec3(gravity) ||
        (gravity.x == gravity_.x && gravity.y == gravity_.y && gravity.z == gravity_.z))
        return;
    gravity_ = gravity;
    previous_.clear();
    for (auto &body : bodies_)
        if (body.alive && !body.desc.kinematic)
            set_awake(body, true);
}

void SimplePhysicsWorld::set_spin(Body &body, math::Vec3 velocity) {
    body.desc.angularVelocity = velocity;
    body.momentum = simple::rotated_product(body.inertia, body.desc.rotation, velocity);
}

bool SimplePhysicsWorld::add_impulse_at_point(BodyId id, math::Vec3 impulse,
                                              math::Vec3 worldPoint) {
    Body *body = find_body(id);
    if (!body || !body->desc.enabled || !body->desc.dynamic || body->desc.kinematic ||
        !detail::finite_vec3(impulse) || !detail::finite_vec3(worldPoint))
        return false;
    auto &d = body->desc;
    const auto momentum = body->momentum + math::Cross(worldPoint - body->center(), impulse);
    const auto v = d.velocity + impulse * (1.f / d.mass);
    const auto omega = simple::rotated_product(body->inverseInertia, d.rotation, momentum);
    if (!detail::finite_vec3(momentum) || !detail::finite_vec3(v) || !detail::finite_vec3(omega))
        return false;
    d.velocity = v;
    d.angularVelocity = omega;
    body->momentum = momentum;
    body->invalidateImpulse = true;
    set_awake(*body, true);
    return true;
}

void SimplePhysicsWorld::integrate_motion(Body &body, float dt) {
    auto &d = body.desc;
    d.velocity *= std::exp(-d.linearDamping * dt);
    if (body.simulateShapes || body.queryShapes) {
        const auto &shape = d.shapes.front();
        if (config_.simpleGroundPlane && d.shapes.size() == 1 && simulates(shape) &&
            shape.type == ShapeType::Box) {
            const simple::Primitive box(d, shape);
            const float depth = box.extents().y - box.center.y;
            if (depth >= 0) {
                if (body.simulateShapes)
                    constrain({InvalidBodyId, body.id, 0, 0}, bodies_.size(),
                              &body - bodies_.data(), {0, 1, 0}, depth,
                              {box.center.x, 0, box.center.z}, none);
                d.position.y += depth;
            }
        }
        update_bounds(body);
    }
    // A body at the apex of a jump remains active.
    if (math::LengthSquared(gravity_) == 0 && math::LengthSquared(d.velocity) == 0 &&
        math::LengthSquared(d.angularVelocity) == 0)
        set_awake(body, false);
}

void SimplePhysicsWorld::simulate(float dt) {
    stepSeconds_ = dt;
    statistics_.lastManifoldPoints = statistics_.lastReusedPoints = 0;
    statistics_.lastCompactManifolds = 0;
    previousCursor_ = 0;
    restingDepth_ = math::Length(gravity_) * dt * dt + simple::skin;
    warmScale_ = previousDt_ > 0 ? dt / previousDt_ : 0;
    statistics_.lastIslandCount = statistics_.lastIslandTasks = 0;
    statistics_.lastCcdTests = statistics_.lastCcdHits = statistics_.lastCcdClamps = 0;
    statistics_.lastAngularCcdTests = statistics_.lastAngularCcdHits = 0;
    statistics_.lastAngularCcdUnresolved = 0;
    const bool continuous = continuousBodies_ && config_.maxCcdPasses &&
                            (simulatedBodies_ > 1 || config_.simpleGroundPlane);
    if (continuous) {
        // Like the island solver, reserve slot n for the stationary implicit floor.
        motions_.assign(bodies_.size() + 1, {});
        spins_.clear();
    }
    const auto firstEvent = contactEvents_.size();
    up_ = math::LengthSquared(gravity_) > 0 ? math::Normalize(-gravity_) : math::Vec3{};
    for (Body &body : bodies_) {
        auto &d = body.desc;
        if (!body.awake || d.kinematic)
            continue;
        const float inverseMass = 1.f / d.mass;
        d.velocity = limit_speed(d.velocity + (gravity_ + body.force * inverseMass) * dt,
                                 d.maxLinearVelocity);
        if (math::LengthSquared(d.angularVelocity) != 0 || math::LengthSquared(body.torque) != 0)
            integrate_rotation(body, dt, continuous && body.simulateShapes
                                             ? &motions_[&body - bodies_.data()] : nullptr);
        body.force = {};
        body.torque = {};
        if (!continuous) {
            d.position += d.velocity * dt;
            integrate_motion(body, dt);
        }
    }
    if (continuous) {
        advance_continuous(dt);
        for (auto &body : bodies_)
            if (body.awake && !body.desc.kinematic)
                integrate_motion(body, dt);
    }
    if (simulatedBodies_ || !tree_.empty() || topologyDirty_) {
        prepare_tree();
        if (simulatedBodies_ > 1)
            solve_contacts();
    }
    if (!joints_.empty())
        append_joints();
    solve_islands(dt);
    if (config_.enableContactEvents) {
        if (!sweptEvents_.empty())
            merge_impacts(firstEvent);
        finish_contacts();
    }
    ++statistics_.simulationSteps;
    statistics_.simulatedSeconds += dt;
}

void SimplePhysicsWorld::publish_contacts() {
    statistics_.lastContactEventCount = contactEvents_.size();
    if (config_.enableContactEvents)
        detail::publish(contactListener_, contactEvents_);
}

void SimplePhysicsWorld::step(float dt) {
    contactEvents_.clear();
    statistics_.lastContactEventCount = 0;
    if (!math::IsFinite(dt) || dt <= 0.0f) {
        lastError_ = "step duration must be finite and positive";
        return;
    }
    detail::advance(config_, accumulatorSeconds_, dt, [this](float seconds) {
        simulate(seconds);
        return true;
    });
    statistics_.accumulatorSeconds = static_cast<float>(accumulatorSeconds_);
    publish_contacts();
    lastError_.clear();
}

namespace {
// Reuse the same slab test for tree traversal and local-space boxes.
// Only exact zeros are parallel. A small component can cross a distant slab.
struct Slabs {
    math::Vec3 origin;
    double inverse[3]{};
    explicit Slabs(math::Ray ray) : origin(ray.origin) {
        for (int k = 0; k < 3; ++k)
            if (ray.direction[k] != 0)
                inverse[k] = 1. / ray.direction[k];
    }

    bool hit(math::Aabb box, float limit, float *distance = nullptr,
             math::Vec3 *normal = nullptr) const {
        double entry = 0, exit = std::numeric_limits<double>::infinity();
        int face = -1;
        for (int k = 0; k < 3; ++k) {
            const double o = origin[k];
            if (inverse[k] == 0) {
                if (o < box.min[k] || o > box.max[k])
                    return false;
            } else {
                const double a = (box.min[k] - o) * inverse[k], b = (box.max[k] - o) * inverse[k];
                if (std::min(a, b) > entry) {
                    entry = std::min(a, b);
                    face = k;
                }
                exit = std::min(exit, std::max(a, b));
                if (entry > exit || float(entry) > limit)
                    return false;
            }
        }
        if (distance)
            *distance = float(entry);
        if (normal && face >= 0)
            (*normal)[face] = inverse[face] < 0 ? 1.f : -1.f;
        return true;
    }
};

// In local space the capsule is the union of a finite cylinder and two
// endpoint balls. For an outside ray the earliest entry is on its surface.
bool raycast_round(math::Ray ray, const simple::Primitive &shape, float &distance,
                   math::Vec3 &normal) {
    const auto inverse = math::Conjugate(shape.rotation);
    const auto p = math::Rotate(inverse, ray.origin - shape.center);
    const auto d = math::Rotate(inverse, ray.direction);
    const float h = shape.shape.type == ShapeType::Sphere ? 0 : shape.shape.halfHeight;
    const float r = shape.shape.radius;
    auto offset = [&](math::Vec3 v) {
        v.y -= std::clamp(v.y, -h, h);
        return v;
    };
    if (math::LengthSquared(offset(p)) <= r * r) {
        distance = 0;
        normal = -ray.direction;
        return true;
    }
    double closest = std::numeric_limits<double>::infinity();
    auto entry = [&](double y, double dy, bool side) {
        const double a = double(d.x) * d.x + dy * dy + double(d.z) * d.z;
        if (a == 0)
            return;
        const double b = double(p.x) * d.x + y * dy + double(p.z) * d.z;
        const double mid = -b / a;
        const double x = p.x + d.x * mid, z = p.z + d.z * mid, height = y + dy * mid;
        const double remaining = double(r) * r - (x * x + z * z + height * height);
        if (remaining < 0)
            return;
        const double t = mid - std::sqrt(remaining / a);
        if (t >= 0 && t < closest && (!side || std::abs(p.y + d.y * t) <= h))
            closest = t;
    };
    entry(double(p.y) - h, d.y, false);
    if (h > 0) {
        entry(double(p.y) + h, d.y, false);
        entry(0, 0, true);
    }
    if (float(closest) > distance)
        return false;
    distance = float(closest);
    const double y = p.y + d.y * closest;
    const math::Vec3 radial{float(p.x + d.x * closest),
                            float(y - std::clamp(y, -double(h), double(h))),
                            float(p.z + d.z * closest)};
    normal = math::Normalize(math::Rotate(shape.rotation, radial));
    return true;
}
} // namespace

bool SimplePhysicsWorld::raycast(const RaycastQuery &query, RaycastHit &hit) const {
    if (!detail::finite_vec3(query.origin) || !detail::finite_vec3(query.direction) ||
        !query.layerMask || !math::IsFinite(query.maxDistance) || query.maxDistance <= 0 ||
        (!query.includeStatic && !query.includeDynamic))
        return false;
    const float length = math::Length(query.direction);
    if (!math::IsFinite(length) || length <= math::Epsilon)
        return false;
    const math::Ray ray{query.origin, query.direction / length};
    float closest = query.maxDistance;
    bool found = false;
    const Slabs slabs(ray);
    auto test = [&](const Body &body) {
        const auto &d = body.desc;
        if (!body.queryShapes || (d.dynamic ? !query.includeDynamic : !query.includeStatic))
            return;
        for (std::size_t i = 0; i < d.shapes.size(); ++i) {
            const auto &s = d.shapes[i];
            if (!s.queryEnabled || !(s.filter.layer & query.layerMask))
                continue;
            const simple::Primitive p(d, s);
            float distance = closest;
            math::Vec3 normal{};
            bool ok = false;
            switch (s.type) {
            case ShapeType::Box:
            case ShapeType::ConvexMesh:
            case ShapeType::TriangleMesh: {
                const auto q = math::Conjugate(p.rotation);
                const Slabs local(
                    {math::Rotate(q, ray.origin - p.center), math::Rotate(q, ray.direction)});
                ok = local.hit({-s.halfExtents, s.halfExtents}, closest, &distance, &normal);
                if (ok)
                    normal = distance == 0 ? -ray.direction : math::Rotate(p.rotation, normal);
                break;
            }
            case ShapeType::Sphere:
            case ShapeType::Capsule:
                ok = raycast_round(ray, p, distance, normal);
                break;
            case ShapeType::Plane:
                normal = math::Rotate(p.rotation, s.planeNormal);
                ok = math::RaycastPlane(ray, math::Plane::FromPointNormal(p.center, normal),
                                        distance);
                break;
            }
            // Preserve the old last-created tie break regardless of tree order.
            if (ok && distance >= 0 && distance <= closest &&
                (!found || distance < closest || body.id >= hit.body)) {
                closest = distance;
                hit = {body.id,       ray.origin + ray.direction * distance,
                       normal,        distance,
                       ShapeIndex(i), d.userData};
                found = true;
            }
        }
    };
    // Queries remain const and safe immediately after create/destroy, before
    // the next simulation builds a new partition. Teleports refit in place.
    if (topologyDirty_) {
        for (const auto &body : bodies_)
            if (body.queryShapes && slabs.hit(body.bounds, closest))
                test(body);
    } else {
        for (std::size_t i = 0; i < tree_.size();) {
            const auto &node = tree_[i];
            if ((!node.dynamic && !query.includeStatic) || !slabs.hit(node.bounds, closest)) {
                i = node.escape;
                continue;
            }
            if (node.escape == i + 1)
                test(bodies_[node.lastBody]);
            ++i;
        }
    }
    return found;
}

void SimplePhysicsWorld::drain_contact_events(std::vector<ContactEvent> &output) {
    detail::drain(contactEvents_, output);
}

} // namespace shinkou::physics
