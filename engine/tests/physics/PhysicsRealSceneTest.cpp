#include "shinkou/physics/PhysicsWorld.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <vector>

namespace {
using namespace shinkou::physics;
using shinkou::math::Cross;
using shinkou::math::Length;
using shinkou::math::Vec3;

bool nearly_equal_or_above(float value, float lowerBound) {
    return std::isfinite(value) && value >= lowerBound;
}

// Exercise the explicit PhysX wrapper even in SDK-free builds. Listeners and
// event drains must follow the selected world all the way to the fallback.
bool check_contacts(bool collectPoints) {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.enableContactEvents = true;
    config.collectContactPoints = collectPoints;
    config.contactEventCapacity = 1;
    auto world = create_physics_world(config);
    if (!world || world->is_available() != physx_available())
        return false;

    BodyDesc ground;
    ground.dynamic = false;
    ground.position.y = 1.0f;
    ground.filter = {1, 2};
    const BodyId base = world->create_body(ground);
    BodyDesc falling;
    falling.position.y = 1.99f;
    falling.filter = {2, 1};
    const BodyId box = world->create_body(falling);
    if (!base || !box)
        return false;

    std::size_t callbacks = 0;
    world->set_contact_listener([&](const ContactEvent &) { ++callbacks; });
    // Short by several float ULPs. An absolute 1e-7 s tolerance steps early.
    const float first = config.fixedTimeStep * (1.0f - 1.e-6f);
    world->step(first);
    if (world->statistics().simulationSteps || callbacks)
        return false;
    world->step(config.fixedTimeStep - first);
    std::vector<ContactEvent> events;
    world->drain_contact_events(events);
    if (events.size() != 1 || callbacks != 1 || world->statistics().lastContactEventCount != 1)
        return false;
    const auto &event = events.front();
    if (event.phase != ContactPhase::Begin ||
        !((event.bodyA == base && event.bodyB == box) ||
          (event.bodyA == box && event.bodyB == base)))
        return false;
    if ((shinkou::math::LengthSquared(event.normal) > 0.9f) != collectPoints)
        return false;
    world->drain_contact_events(events);
    if (!events.empty() || !world->set_body_transform(box, {0, 8, 0}, {}))
        return false;
    world->step(config.fixedTimeStep);
    world->drain_contact_events(events);
    return callbacks == 2 && events.size() == 1 && events.front().phase == ContactPhase::End;
}

bool check_queries_and_controls(IPhysicsWorld &world) {
    BodyDesc target;
    target.dynamic = false;
    target.filter = {6, 0};
    target.userData = 42;
    auto hidden = ShapeDesc::sphere(0.4f);
    hidden.localPosition.y = 4.0f;
    hidden.queryEnabled = false;
    auto capsule = ShapeDesc::capsule(0.25f, 0.75f);
    capsule.localPosition.y = 2.0f;
    capsule.filter.layer = 2;
    auto sideways = capsule;
    sideways.filter.layer = 4;
    sideways.localRotation = shinkou::math::FromAxisAngle({1, 0, 0}, shinkou::math::Pi * 0.5f);
    auto sphere = ShapeDesc::capsule(0.125f, 0.0f);
    sphere.localPosition = {2, 2, 0};
    target.shapes = {hidden, capsule, sideways, sphere};
    const BodyId targetId = world.create_body(target);
    BodyDesc other;
    other.enabled = false;
    other.filter.layer = 6;
    other.position.y = 5.0f;
    const BodyId disabled = world.create_body(other);
    if (!targetId || !disabled)
        return false;
    RaycastQuery query;
    query.origin = {0, 6, 0};
    query.direction = {0, -2, 0};
    RaycastHit hit;
    for (const auto mask : {2u, 4u, 6u}) {
        query.layerMask = mask;
        const float expected = mask == 4u ? 3.75f : 3.0f;
        if (!world.raycast(query, hit) || hit.body != targetId || hit.userData != 42 ||
            hit.shape != (mask == 4u ? 2 : 1) ||
            std::abs(hit.distance - expected) > 64 * std::numeric_limits<float>::epsilon() * expected)
            return false;
    }
    query.layerMask = 1;
    if (world.raycast(query, hit))
        return false;
    query.layerMask = 6;
    query.origin.x = 2;
    if (!world.raycast(query, hit) || hit.shape != 3 || std::abs(hit.distance - 3.875f) > 1.e-5f)
        return false;
    query.origin.x = 0;
    query.includeStatic = false;
    if (world.raycast(query, hit))
        return false;
    world.destroy_body(targetId);
    other.enabled = true;
    other.kinematic = true;
    const BodyId driven = world.create_body(other);
    for (BodyId id : {driven, disabled}) {
        if (!id || world.set_linear_velocity(id, {1, 0, 0}) ||
            world.set_angular_velocity(id, {1, 0, 0}) || world.add_force(id, {1, 0, 0}) ||
            world.add_torque(id, {1, 0, 0}) || world.add_impulse_at_point(id, {1, 0, 0}, {}))
            return false;
    }
    other.position = {10, 5, 0};
    other.kinematic = false;
    other.startAwake = false;
    const BodyId sleeping = world.create_body(other);
    BodyState state;
    if (!world.get_body_state(sleeping, state) || state.awake ||
        !world.set_kinematic_target(driven, {1, 5, 0}, {}))
        return false;
    world.step(1.0f / 60.0f);
    const auto beforeWake = world.statistics().activeDynamicBodyCount;
    if (!world.get_body_state(driven, state) || !state.kinematic || state.position.x != 1.0f ||
        !world.get_body_state(sleeping, state) || state.awake || state.position.y != 5.0f ||
        !world.set_linear_velocity(sleeping, {0, 2, 0}) ||
        world.statistics().activeDynamicBodyCount != beforeWake + 1)
        return false;
    world.step(1.0f / 60.0f);
    std::vector<BodyState> states;
    world.get_body_states(states);
    std::size_t active = 0;
    for (const auto &body : states)
        if (body.dynamic && body.enabled && body.awake)
            ++active;
    return states.size() == 3 && active == world.statistics().activeDynamicBodyCount &&
           world.get_body_state(sleeping, state) && state.position.y > 5.0f;
}

bool check_tall_stack() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.defaultMaterial.restitution = 0;
    auto world = create_physics_world(config);
    if (!world || !world->is_available())
        return false;
    BodyDesc floor;
    floor.dynamic = false;
    floor.halfExtents = {10, .5f, 10};
    floor.position.y = -.5f;
    if (!world->create_body(floor))
        return false;

    // A straight tower of unit cubes with a 1 mm initial gap at each layer.
    // Measure every body over the final four seconds to catch a late collapse.
    std::array<BodyId, 16> tower{};
    for (std::size_t i = 0; i < tower.size(); ++i) {
        BodyDesc cube;
        cube.position.y = .5f + 1.001f * static_cast<float>(i);
        tower[i] = world->create_body(cube);
        if (!tower[i])
            return false;
    }
    float heightError = 0, drift = 0, speed = 0;
    for (int frame = 0; frame < 600; ++frame) {
        world->step(config.fixedTimeStep);
        if (frame < 360)
            continue;
        for (std::size_t i = 0; i < tower.size(); ++i) {
            BodyState body;
            if (!world->get_body_state(tower[i], body))
                return false;
            const auto p = body.position;
            const float v = shinkou::math::Length(body.linearVelocity);
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || !std::isfinite(v))
                return false;
            heightError = std::max(heightError, std::abs(p.y - (.5f + static_cast<float>(i))));
            drift = std::max(drift, std::hypot(p.x, p.z));
            speed = std::max(speed, v);
        }
    }
    std::cout << "PHYSX_STACK cubes=" << tower.size() << " height_error=" << heightError
              << " drift=" << drift << " speed=" << speed << '\n';
    return heightError < .02f && drift < .05f && speed < .02f;
}

bool check_primitive_inertia() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    auto world = create_physics_world(config);
    if (!world || !world->is_available())
        return false;
    // One unit of torque about local Y, applied to 1 kg bodies. A capsule
    // with r=h=.5 has 60% of its mass in the straight cylindrical section.
    const std::array<ShapeDesc, 3> shapes{
        ShapeDesc::box({.5f, .25f, .5f}), ShapeDesc::sphere(.5f), ShapeDesc::capsule(.5f, .5f)};
    const std::array<float, 3> momentY{1.f / 6, .1f, .115f};
    std::array<BodyId, 3> ids{};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        BodyDesc body;
        body.position.x = 3 * static_cast<float>(i);
        body.angularDamping = 0;
        body.shapes = {shapes[i]};
        ids[i] = world->create_body(body);
        if (!ids[i] || !world->add_torque(ids[i], {0, 1, 0}))
            return false;
    }
    world->step(config.fixedTimeStep);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        BodyState state;
        const float expected = config.fixedTimeStep / momentY[i];
        if (!world->get_body_state(ids[i], state) ||
            !(std::abs(state.angularVelocity.y - expected) < expected * 1.e-4f))
            return false;
    }
    return true;
}

bool check_angular_momentum() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    config.simpleGroundPlane = false;
    config.fixedTimeStep = 1.f / 240.f;
    auto world = create_physics_world(config);
    if (!world || world->is_available() != physx_available())
        return false;

    // The offset box places its COM 1 m above the actor origin. The impulse
    // gives r x J = (1,0,0), along the box's local Y principal axis.
    BodyDesc box;
    box.mass = 2;
    box.startAwake = false;
    box.angularDamping = box.linearDamping = 0;
    box.position = {0, 2, 0};
    box.rotation = shinkou::math::FromAxisAngle({0, 0, 1}, shinkou::math::Pi * .5f);
    box.shapes = {ShapeDesc::box({.5f, .25f, .125f})};
    box.shapes[0].localPosition = {1, 0, 0};
    const BodyId id = world->create_body(box);
    const float inertiaY = box.mass * (.5f * .5f + .125f * .125f) / 3.f;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const Vec3 center{0, 3, 0};
    BodyState state;
    if (!id || world->add_impulse_at_point(id, {nan, 0, 0}, center) ||
        world->add_impulse_at_point(id, {1, 0, 0}, {0, nan, 0}) ||
        !world->get_body_state(id, state) || state.awake ||
        !world->add_impulse_at_point(id, {0, 0, 2}, {0, 3.5f, 0}) ||
        !world->get_body_state(id, state) || !state.awake ||
        world->statistics().activeDynamicBodyCount != 1 ||
        !(Length(state.centerOfMass - center) < 1.e-5f) ||
        !(Length(state.linearVelocity - Vec3{0, 0, 1}) < 1.e-5f) ||
        !(Length(state.angularMomentum - Vec3{1, 0, 0}) < 1.e-5f) ||
        !(Length(state.angularVelocity - Vec3{1.f / inertiaY, 0, 0}) < 1.e-4f))
        return false;

    // Free rotation of an asymmetric body: omega changes in world space,
    // while L and the center-of-mass velocity stay approximately constant.
    BodyState initial;
    if (!world->set_angular_velocity(id, {1, 2, 3}) || !world->get_body_state(id, initial))
        return false;
    for (int i = 0; i < 240; ++i)
        world->step(config.fixedTimeStep);
    if (!world->get_body_state(id, state))
        return false;
    const float drift =
        Length(state.angularMomentum - initial.angularMomentum) / Length(initial.angularMomentum);
    const float velocityChange = Length(state.angularVelocity - initial.angularVelocity);
    const float comError = Length(state.centerOfMass - (center + initial.linearVelocity));
    std::cout << "PHYSX_ADAPTER_SPIN relative_dL=" << drift << " delta_omega=" << velocityChange
              << " com_error=" << comError << '\n';
    return drift < .03f && velocityChange > .1f && comError < .001f;
}

bool check_compound_inertia() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    config.simpleGroundPlane = false;
    auto world = create_physics_world(config);
    if (!world || world->is_available() != physx_available())
        return false;
    // Two 1 kg cubes centered at (0,0,0) and (2,2,0), plus a massless
    // query proxy. Parallel axes give Ixx = 7/3, Ixy = -2 about the COM.
    BodyDesc body;
    body.mass = 2;
    body.angularVelocity = {1, 0, 0};
    const auto cube = ShapeDesc::box({.5f, .5f, .5f});
    body.shapes = {cube, cube, ShapeDesc::sphere(5)};
    body.shapes[1].localPosition = {2, 2, 0};
    body.shapes[2].simulationEnabled = false;
    const Vec3 center{1, 1, 0};
    const Vec3 expected{7.f / 3, -2, 0};
    for (const bool cooked : {false, true}) {
        if (cooked) {
            if (!physx_available())
                break;
            // Same geometry with the second cube's vertices offset from
            // its shape origin. Exercise the cooked hull's own centroid.
            auto &hull = body.shapes[1];
            hull.type = ShapeType::ConvexMesh;
            hull.localPosition = {1, 2, 0};
            for (float x : {.5f, 1.5f})
                for (float y : {-.5f, .5f})
                    for (float z : {-.5f, .5f})
                        hull.vertices.push_back({x, y, z});
        }
        const BodyId id = world->create_body(body);
        if (!id && cooked && world->last_error().find("PhysXCooking") != std::string::npos)
            break;
        BodyState state;
        if (!world->get_body_state(id, state) || !(Length(state.centerOfMass - center) < 1.e-4f) ||
            !(Length(state.angularMomentum - expected) < 1.e-4f) ||
            !world->add_impulse_at_point(id, {0, 0, 1}, center + Vec3{-2, -7.f / 3, 0}))
            return false;
        std::vector<BodyState> states;
        world->get_body_states(states);
        if (states.size() != 1 || !(Length(states[0].angularVelocity) < .001f) ||
            !(Length(states[0].angularMomentum) < .001f))
            return false;
        std::cout << "PHYSX_ADAPTER_COMPOUND cooked=" << cooked
                  << " residual_spin=" << Length(states[0].angularVelocity) << '\n';
        world->destroy_body(id);
    }
    return true;
}

bool check_contact_torque() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    config.fixedTimeStep = 1.f / 120.f;
    config.defaultMaterial = {0, 0, 0};
    auto world = create_physics_world(config);
    if (!world || !world->is_available())
        return false;

    // Two 1 kg bodies in free space. A frictionless hit above the target's
    // COM transfers orbital angular momentum to negative Z spin.
    BodyDesc desc;
    desc.linearDamping = desc.angularDamping = 0;
    const BodyId target = world->create_body(desc);
    desc.position = {-1.2f, .3f, 0};
    desc.velocity = {6, 0, 0};
    desc.shapes = {ShapeDesc::sphere(.1f)};
    desc.shapes[0].material = config.defaultMaterial;
    const BodyId shot = world->create_body(desc);
    for (int i = 0; i < 16; ++i)
        world->step(config.fixedTimeStep);
    BodyState a, b;
    if (!world->get_body_state(target, a) || !world->get_body_state(shot, b))
        return false;
    const auto total = a.angularMomentum + b.angularMomentum +
                       Cross(a.centerOfMass, a.linearVelocity) +
                       Cross(b.centerOfMass, b.linearVelocity);
    const auto initial = Cross(desc.position, desc.velocity);
    const float drift = Length(total - initial) / Length(initial);
    std::cout << "PHYSX_IMPACT spin_z=" << a.angularMomentum.z << " relative_dL=" << drift << '\n';
    return a.angularMomentum.z < -.1f && drift < .01f &&
           Length(a.linearVelocity + b.linearVelocity - desc.velocity) < 1.e-4f;
}

bool check_joints() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    config.simpleGroundPlane = false;
    config.enableContactEvents = true;
    config.collectContactPoints = false;
    config.fixedTimeStep = 1.f / 120.f;
    auto world = create_physics_world(config);
    if (!world || world->is_available() != physx_available())
        return false;

    BodyDesc body;
    body.linearDamping = body.angularDamping = 0;
    body.startAwake = false;
    const BodyId block = world->create_body(body);
    if (!block)
        return false;
    JointDesc fixed;
    fixed.bodyB = block;
    const JointId lock = world->create_joint(fixed);
    if (!lock && world->is_available() &&
        world->last_error().find("PhysXExtensions") != std::string::npos) {
        std::cout << "PHYSX_JOINTS core-only: " << world->last_error() << '\n';
        return !world->is_joint_valid(lock) && world->statistics().jointCount == 0;
    }
    if (!world->is_joint_valid(lock) || world->statistics().jointCount != 1 ||
        !world->add_impulse_at_point(block, {0, 2, 0}, {.25f, 0, 0}))
        return false;
    for (int i = 0; i < 60; ++i)
        world->step(config.fixedTimeStep);
    BodyState state;
    if (!world->get_body_state(block, state) || !(Length(state.position) < .001f) ||
        !(std::abs(state.rotation.z) < .001f))
        return false;
    world->destroy_joint(lock);
    world->destroy_joint(lock);
    if (world->is_joint_valid(lock) || world->statistics().jointCount ||
        !world->set_linear_velocity(block, {0, 2, 0}))
        return false;
    world->step(config.fixedTimeStep);
    if (!world->get_body_state(block, state) || !(state.position.y > .01f))
        return false;
    world->destroy_body(block);
    if (!physx_available())
        return true; // The fallback has exercised all four adapter methods.

    body.startAwake = true;
    body.position = {0, -1, 0};
    JointDesc ball;
    ball.type = JointType::Ball;
    ball.bodyA = world->create_body(body);
    ball.localAnchorA = {0, 1, 0};
    const JointId pivot = world->create_joint(ball);
    if (!pivot || !world->set_linear_velocity(ball.bodyA, {1, 0, 0}))
        return false;

    // Rotate the frame X axis onto world Y. The unit cube has I = 1/6,
    // so the first step is torque limited to 3 rad/s^2, then hits the stop.
    body.position = {5, 0, 0};
    JointDesc hinge;
    hinge.type = JointType::Hinge;
    hinge.bodyB = world->create_body(body);
    hinge.localAnchorA = body.position;
    hinge.localRotationA = hinge.localRotationB =
        shinkou::math::FromAxisAngle({0, 0, 1}, shinkou::math::Pi * .5f);
    hinge.enableLimit = hinge.enableMotor = true;
    hinge.lowerLimit = -.25f;
    hinge.upperLimit = .35f;
    hinge.motorSpeed = 1.5f;
    hinge.maxMotorTorque = .5f;
    const JointId axle = world->create_joint(hinge);

    body.position = {11, 0, 0};
    JointDesc distance;
    distance.type = JointType::Distance;
    distance.bodyB = world->create_body(body);
    distance.localAnchorA = {10, 0, 0};
    distance.minDistance = .8f;
    distance.maxDistance = 1.2f;
    const JointId link = world->create_joint(distance);
    if (!link || !axle || !world->set_linear_velocity(distance.bodyB, {1, 0, 0}))
        return false;

    float pivotError = 0, firstSpeed = 0, maxLength = 0;
    for (int i = 0; i < 180; ++i) {
        world->step(config.fixedTimeStep);
        if (!world->get_body_state(ball.bodyA, state))
            return false;
        const float error =
            Length(state.position + shinkou::math::Rotate(state.rotation, ball.localAnchorA));
        if (!std::isfinite(error))
            return false;
        pivotError = std::max(pivotError, error);
        if (i == 0) {
            if (!world->get_body_state(hinge.bodyB, state))
                return false;
            firstSpeed = state.angularVelocity.y;
        }
        if (i == 89) {
            if (!world->get_body_state(distance.bodyB, state) ||
                !world->set_linear_velocity(distance.bodyB, {-1, 0, 0}))
                return false;
            maxLength = Length(state.position - distance.localAnchorA);
        }
    }
    if (!world->get_body_state(ball.bodyA, state) || !(state.position.x > .5f) ||
        !world->get_body_state(distance.bodyB, state))
        return false;
    const float minLength = Length(state.position - distance.localAnchorA);
    if (!world->get_body_state(hinge.bodyB, state))
        return false;
    const float angle = 2 * std::atan2(state.rotation.y, state.rotation.w);
    std::cout << "PHYSX_JOINTS pivot_error=" << pivotError << " first_speed=" << firstSpeed
              << " angle=" << angle << " range=[" << minLength << ',' << maxLength << "]\n";
    if (!(pivotError < .001f && std::abs(firstSpeed - 3 * config.fixedTimeStep) < .001f &&
          std::abs(angle - hinge.upperLimit) < .01f &&
          std::abs(minLength - distance.minDistance) < .01f &&
          std::abs(maxLength - distance.maxDistance) < .01f))
        return false;

    // Switch contact suppression for a touching pair without moving either
    // body, then remove a body that owns two links. Other links must survive.
    body.position = {20, 0, 0};
    body.dynamic = false;
    const BodyId base = world->create_body(body);
    body.position.x += 1;
    body.dynamic = true;
    const BodyId connected = world->create_body(body);
    JointDesc pair;
    pair.bodyA = base;
    pair.bodyB = connected;
    pair.localAnchorA = {1, 0, 0};
    const JointId suppressed = world->create_joint(pair);
    if (!base || !connected || !suppressed)
        return false;
    std::vector<ContactEvent> events;
    world->step(config.fixedTimeStep);
    world->drain_contact_events(events);
    if (!events.empty()) {
        std::cerr << "Joint failed to suppress " << events.size() << " contacts\n";
        return false;
    }
    world->destroy_joint(suppressed);
    pair.collideConnected = true;
    const JointId enabled = world->create_joint(pair);
    world->step(config.fixedTimeStep);
    world->drain_contact_events(events);
    if (!enabled || events.size() != 1 || events[0].phase != ContactPhase::Begin) {
        std::cerr << "Joint " << enabled << " did not restore contact, events=" << events.size()
                  << '\n';
        return false;
    }
    // A second link can suppress the same pair independently of the first.
    // Removing the permissive joint must not cancel that suppression.
    pair.collideConnected = false;
    pair.type = JointType::Distance;
    pair.localAnchorA = {};
    pair.maxDistance = 2;
    const JointId limiter = world->create_joint(pair);
    world->step(config.fixedTimeStep);
    world->drain_contact_events(events);
    if (!limiter || events.size() != 1 || events[0].phase != ContactPhase::End) {
        std::cerr << "Second joint did not stop an active contact\n";
        return false;
    }
    world->destroy_joint(enabled);
    world->step(config.fixedTimeStep);
    world->drain_contact_events(events);
    if (!events.empty())
        return false;
    fixed.bodyB = connected;
    fixed.localAnchorA = body.position;
    const JointId second = world->create_joint(fixed);
    if (!second || world->statistics().jointCount != 5)
        return false;
    world->destroy_body(connected);
    if (world->is_joint_valid(second) || world->is_joint_valid(limiter) ||
        world->create_joint(fixed) || world->statistics().jointCount != 3) {
        std::cerr << "After actor removal, joints=" << world->statistics().jointCount << '\n';
        return false;
    }
    // Reusing an actor slot must not inherit the previous occupant's links.
    const BodyId replacement = world->create_body(body);
    world->step(config.fixedTimeStep);
    world->drain_contact_events(events);
    if (!replacement || events.size() != 1 || events[0].phase != ContactPhase::Begin)
        return false;
    fixed.bodyB = base;
    hinge.upperLimit = hinge.lowerLimit;
    distance.minDistance = -1;
    ball.bodyB = ball.bodyA;
    return !world->create_joint(fixed) && !world->create_joint(hinge) &&
           !world->create_joint(distance) && !world->create_joint(ball) &&
           world->is_joint_valid(pivot) && world->is_joint_valid(axle) &&
           world->is_joint_valid(link) && world->statistics().jointCount == 3;
}

bool check_rotational_ccd(bool ccd, bool events, bool points, float halfTurns = .5f) {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    config.enableContactEvents = events;
    config.collectContactPoints = points;
    if (!ccd)
        config.maxCcdPasses = 0;
    auto world = create_physics_world(config);
    if (!world || !world->is_available())
        return false;

    // A quarter or three-quarter turn. Neither endpoint pose overlaps the
    // pin. For the dumbbell the COM is offset by 0.75 m from the actor.
    constexpr float theta = .7f;
    const float spin = shinkou::math::Pi * halfTurns / config.fixedTimeStep;
    std::array<BodyId, 9> rotors{}, pins{};
    std::array<Vec3, 9> pinCenters{};
    for (std::size_t i = 0; i < rotors.size(); ++i) {
        const float scale = i == 2 ? .12f : 1.f;
        const float z = static_cast<float>(i) * 5;
        const float r = (i == 5 ? 1.15f : .75f) * scale;
        BodyDesc pin;
        pin.dynamic = false;
        pin.position = {r * std::cos(theta), r * std::sin(theta), z};
        if (i == 8)
            pin.position.x += 6 * theta / spin;
        pinCenters[i] = pin.position;
        pin.filter = {1, 2};
        pin.shapes = {ShapeDesc::sphere(.015f * scale)};
        pin.shapes[0].material = {0, 0, 0};
        if (i == 6)
            pin.shapes[0].simulationEnabled = false;
        pins[i] = world->create_body(pin);
        BodyDesc rotor;
        rotor.position.z = z;
        rotor.continuousCollision = i != 3;
        rotor.filter = {2, i == 4 ? 0u : 1u};
        rotor.linearDamping = rotor.angularDamping = 0;
        rotor.angularVelocity.z = spin;
        rotor.shapes = {ShapeDesc::box({scale, .01f * scale, .01f * scale})};
        if (i == 1) {
            rotor.position.x = -.75f;
            rotor.shapes = {ShapeDesc::sphere(.015f), ShapeDesc::sphere(.015f)};
            rotor.shapes[1].localPosition.x = 1.5f;
        }
        if (i == 7) {
            rotor.shapes = {ShapeDesc::capsule(.01f, .99f)};
            rotor.shapes[0].localRotation =
                shinkou::math::FromAxisAngle({0, 0, 1}, -.5f * shinkou::math::Pi);
        }
        if (i == 8)
            rotor.velocity.x = 6;
        for (auto &shape : rotor.shapes)
            shape.material = {0, 0, 0};
        rotors[i] = world->create_body(rotor);
        if (!rotors[i] || !pins[i])
            return false;
    }
    std::size_t callbacks = 0;
    world->set_contact_listener([&](const ContactEvent &) { ++callbacks; });
    world->step(config.fixedTimeStep);
    std::vector<ContactEvent> contacts;
    world->drain_contact_events(contacts);
    if (callbacks != contacts.size() || callbacks != world->statistics().lastContactEventCount)
        return false;
    auto hit = [&](std::size_t i) { return ccd && (i < 3 || i >= 7); };
    auto checkEvents = [&](bool ending) {
        std::array<bool, 9> seen{};
        for (const auto &event : contacts) {
            std::size_t i = 0;
            while (i < rotors.size() && event.bodyA != rotors[i] && event.bodyB != rotors[i])
                ++i;
            if (i == rotors.size() || !hit(i) || !events ||
                (event.bodyA != pins[i] && event.bodyB != pins[i]) ||
                (event.bodyA == rotors[i] ? event.shapeA : event.shapeB) != (i == 1 ? 1 : 0))
                return false;
            if (event.phase == ContactPhase::Persist && !ending && seen[i])
                continue;
            if (seen[i] || event.phase != (ending ? ContactPhase::End : ContactPhase::Begin) ||
                (!ending && (Length(event.normal) > .9f) != points))
                return false;
            seen[i] = true;
        }
        for (std::size_t i = 0; i < seen.size(); ++i)
            if (seen[i] != (events && hit(i)))
                return false;
        return true;
    };
    if (!checkEvents(false)) {
        std::cerr << "Angular contact reporting failed: events=" << contacts.size() << '\n';
        return false;
    }
    float minimumGap = 1;
    for (std::size_t i = 0; i < rotors.size(); ++i) {
        BodyState state;
        if (!world->get_body_state(rotors[i], state) || !std::isfinite(state.angularVelocity.z))
            return false;
        if (hit(i)) {
            const float scale = i == 2 ? .12f : 1.f;
            const auto offset = pinCenters[i] - state.centerOfMass;
            const auto normal = shinkou::math::Rotate(state.rotation, {0, 1, 0});
            const auto tip = shinkou::math::Rotate(state.rotation, {.75f, 0, 0});
            // A strong impact can translate the entire rod out of reach
            // of the pin. Otherwise require it to remain on the entry side.
            const float clearance =
                std::max(shinkou::math::Dot(normal, offset), Length(offset) - scale);
            const float gap = i == 1 ? std::min(Length(offset - tip), Length(offset + tip)) - .03f
                                     : clearance - .025f * scale;
            if (!(gap > -.001f * scale && std::abs(state.angularVelocity.z) < .9f * spin)) {
                std::cerr << "Angular CCD hit " << i << " gap=" << gap
                          << " omega=" << state.angularVelocity.z << '\n';
                return false;
            }
            minimumGap = std::min(minimumGap, gap);
        } else if (std::abs(state.angularVelocity.z - spin) > .001f)
            return false;
        if (!world->set_linear_velocity(rotors[i], {}) ||
            !world->set_angular_velocity(rotors[i], {}) ||
            !world->set_body_transform(rotors[i], {10, 0, pinCenters[i].z}, {}))
            return false;
    }
    if (ccd && events && points)
        std::cout << "PHYSX_ANGULAR_CCD spin=" << spin << " min_gap=" << minimumGap << '\n';
    world->step(config.fixedTimeStep);
    world->drain_contact_events(contacts);
    if (!checkEvents(true)) {
        std::cerr << "Angular contact end failed: events=" << contacts.size() << '\n';
        return false;
    }
    return true;
}

bool check_ccd_friction() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    auto world = create_physics_world(config);
    if (!world || !world->is_available())
        return false;
    // At 120 m/s normal speed the second contact slips (36 > .2 * 120)
    // while the third has enough static friction to stop tangential travel.
    const std::array<PhysicsMaterialDesc, 3> materials{{{0, 0, 0}, {.2f, .1f, 0}, {.5f, .05f, 0}}};
    std::array<BodyId, 3> shots{};
    for (std::size_t i = 0; i < shots.size(); ++i) {
        BodyDesc wall;
        wall.position.z = 3 * static_cast<float>(i);
        wall.dynamic = false;
        wall.shapes = {ShapeDesc::box({.01f, 2, 1})};
        wall.shapes[0].material = materials[i];
        BodyDesc shot;
        shot.position = {-1, 0, wall.position.z};
        shot.shapes = {ShapeDesc::sphere(.05f)};
        shot.shapes[0].material = materials[i];
        shot.continuousCollision = true;
        shot.linearDamping = 0;
        shot.velocity = {120, 36, 0};
        shots[i] = world->create_body(shot);
        if (!shots[i] || !world->create_body(wall))
            return false;
    }
    world->step(config.fixedTimeStep);
    const std::array<float, 3> expected{36, 24, 0};
    for (std::size_t i = 0; i < shots.size(); ++i) {
        BodyState state;
        if (!world->get_body_state(shots[i], state) || !(state.position.x < 0) ||
            !(std::abs(state.linearVelocity.y - expected[i]) < .01f)) {
            std::cerr << "CCD friction " << i << " vy=" << state.linearVelocity.y << '\n';
            return false;
        }
    }
    return true;
}

bool check_high_speed(bool events, bool points, bool disableCcd = false) {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {};
    config.enableContactEvents = events;
    config.collectContactPoints = points;
    if (disableCcd)
        config.maxCcdPasses = 0;
    config.defaultMaterial.restitution = 0;
    auto world = create_physics_world(config);
    if (!world || !world->is_available())
        return false;
    BodyDesc wall;
    wall.dynamic = false;
    wall.halfExtents = {.01f, 2, 6};
    wall.filter = {1, 2};
    const BodyId wallId = world->create_body(wall);
    if (!wallId)
        return false;

    // Each projectile crosses 8 m in one 60 Hz step. Only the first three
    // use CCD against the wall. The last two are discrete and masked controls.
    std::array<BodyId, 5> ids{};
    BodyDesc shot;
    shot.velocity.x = 480;
    shot.linearDamping = 0;
    shot.filter = {2, 1};
    shot.shapes = {ShapeDesc::sphere(.05f)};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        shot.position = {-3, 0, 2 * static_cast<float>(i) - 4};
        shot.continuousCollision = i != 3;
        if (i == 1)
            shot.shapes[0] = ShapeDesc::box({.05f, .05f, .05f});
        if (i == 2)
            shot.shapes[0] = ShapeDesc::capsule(.05f, .1f);
        if (i == 4)
            shot.filter.mask = 0;
        shot.shapes[0].material.restitution = 0;
        ids[i] = world->create_body(shot);
        if (!ids[i])
            return false;
    }
    std::size_t callbacks = 0;
    world->set_contact_listener([&](const ContactEvent &) { ++callbacks; });
    world->step(config.fixedTimeStep);
    if (!world->is_available()) {
        std::cerr << world->last_error() << '\n';
        return false;
    }
    std::vector<ContactEvent> contacts;
    world->drain_contact_events(contacts);
    if (callbacks != contacts.size() || (!events && callbacks))
        return false;
    std::array<bool, 3> reported{};
    for (const auto &event : contacts) {
        const BodyId id = event.bodyA == wallId ? event.bodyB : event.bodyA;
        const auto it = std::find(ids.begin(), ids.begin() + reported.size(), id);
        if (it == ids.begin() + reported.size() ||
            (event.bodyA != wallId && event.bodyB != wallId))
            return false;
        if (event.phase == ContactPhase::Begin) {
            if ((std::abs(event.normal.x) > .9f) != points)
                return false;
            reported[static_cast<std::size_t>(it - ids.begin())] = true;
        }
    }
    float nearest = -3;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        BodyState body;
        if (!world->get_body_state(ids[i], body) || !std::isfinite(body.position.x))
            return false;
        if (!disableCcd && i < reported.size()) {
            if (body.position.x < -.15f || body.position.x >= 0 || reported[i] != events)
                return false;
            nearest = std::max(nearest, body.position.x);
        } else if (body.position.x < 4.99f)
            return false;
    }
    if (disableCcd)
        return contacts.empty();
    std::cout << "PHYSX_CCD speed=480 wall=0.02 nearest_x=" << nearest
              << " callbacks=" << callbacks << '\n';
    return true;
}
}

int main() {
    if (!check_contacts(false) || !check_contacts(true)) {
        std::cerr << "PHYSX_ADAPTER FAIL: contact delivery or capacity\n";
        return 9;
    }
    {
        PhysicsWorldConfig queries;
        queries.backend = PhysicsBackend::PhysX;
        queries.maxSubSteps = 60;
        auto world = create_physics_world(queries);
        if (!world || !check_queries_and_controls(*world)) {
            std::cerr << "PHYSX_ADAPTER FAIL: filters, capsule axis or body controls\n";
            return 10;
        }
        const auto steps = world->statistics().simulationSteps;
        world->step(2.0f);
        if (world->statistics().simulationSteps != steps + queries.maxSubSteps ||
            world->statistics().accumulatorSeconds < 0) {
            std::cerr << "PHYSX_ADAPTER FAIL: fixed-step clamp\n";
            return 11;
        }
    }
    if (!check_angular_momentum() || !check_compound_inertia()) {
        std::cerr << "PHYSX_ADAPTER FAIL: mass properties, point impulse or free rotation\n";
        return 15;
    }
    if (!check_joints()) {
        std::cerr << "PHYSX_ADAPTER FAIL: joint constraints or lifetime\n";
        return 17;
    }
    std::cout << "PHYSX_ADAPTER PASS\n";

    if (physx_available()) {
        if (!check_rotational_ccd(true, true, true) || !check_rotational_ccd(true, true, false) ||
            !check_rotational_ccd(true, false, false) || !check_rotational_ccd(false, true, true) ||
            !check_rotational_ccd(true, true, true, 1.5f) || !check_ccd_friction()) {
            std::cerr << "REAL_PHYSX_SCENE FAIL: angular CCD or friction\n";
            return 18;
        }
        if (!check_contact_torque()) {
            std::cerr << "REAL_PHYSX_SCENE FAIL: contact torque or angular momentum\n";
            return 16;
        }
        if (!check_primitive_inertia()) {
            std::cerr << "REAL_PHYSX_SCENE FAIL: primitive inertia\n";
            return 14;
        }
        if (!check_tall_stack()) {
            std::cerr << "REAL_PHYSX_SCENE FAIL: unstable tower\n";
            return 12;
        }
        if (!check_high_speed(true, true) || !check_high_speed(true, false) ||
            !check_high_speed(false, false) || !check_high_speed(true, true, true)) {
            std::cerr << "REAL_PHYSX_SCENE FAIL: thin-wall CCD or contact reporting\n";
            return 13;
        }
    }

    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.gravity = {0.0f, -9.81f, 0.0f};
    config.useFixedTimeStep = true;
    config.fixedTimeStep = 1.0f / 60.0f;
    config.maxSubSteps = 4;
    config.enableContactEvents = true;
    config.contactEventCapacity = 16384;

    auto world = create_physics_world(config);
    if (!world || !world->is_available() || world->backend() != PhysicsBackend::PhysX) {
        std::cout << "REAL_PHYSX_SCENE SKIP: PhysX unavailable: "
                  << (world ? world->last_error() : "allocation failed") << '\n';
        return EXIT_SUCCESS;
    }

    std::size_t contactCallbacks = 0;
    world->set_contact_listener([&contactCallbacks](const ContactEvent&) { ++contactCallbacks; });

    BodyDesc ground;
    ground.dynamic = false;
    ground.position = {0.0f, -0.5f, 0.0f};
    ground.halfExtents = {8.0f, 0.5f, 8.0f};
    const BodyId groundId = world->create_body(ground);

    std::vector<BodyId> stack;
    for (int index = 0; index < 4; ++index) {
        BodyDesc body;
        body.dynamic = true;
        body.position = {0.0f, 1.0f + static_cast<float>(index) * 1.1f, 0.0f};
        body.velocity = {0.15f * static_cast<float>(index + 1), 0.0f, 0.0f};
        body.angularVelocity = {0.0f, 0.35f, 0.2f};
        body.halfExtents = {0.5f, 0.5f, 0.5f};
        body.mass = 1.0f + static_cast<float>(index) * 0.25f;
        body.userData = 100u + static_cast<std::uint64_t>(index);
        stack.push_back(world->create_body(body));
    }
    if (groundId == InvalidBodyId || stack.size() != 4 || stack.back() == InvalidBodyId) {
        std::cerr << "REAL_PHYSX_SCENE FAIL: body creation failed: " << world->last_error() << '\n';
        return 2;
    }

    BodyState initialTop;
    if (!world->get_body_state(stack.back(), initialTop)) return 3;
    for (int frame = 0; frame < 360; ++frame) world->step(1.0f / 60.0f);

    BodyState bottom;
    BodyState top;
    if (!world->get_body_state(stack.front(), bottom) || !world->get_body_state(stack.back(), top)) {
        std::cerr << "REAL_PHYSX_SCENE FAIL: state query failed\n";
        return 4;
    }

    RaycastQuery ray;
    ray.origin = {0.0f, 10.0f, 0.0f};
    ray.direction = {0.0f, -1.0f, 0.0f};
    ray.maxDistance = 20.0f;
    ray.includeDynamic = false;
    RaycastHit hit;
    if (!world->raycast(ray, hit) || hit.body != groundId) {
        std::cerr << "REAL_PHYSX_SCENE FAIL: ground raycast missed\n";
        return 5;
    }

    const bool fell = top.position.y < initialTop.position.y - 0.5f;
    const bool resting = nearly_equal_or_above(bottom.position.y, 0.40f);
    const bool stepped = world->statistics().simulationSteps >= 360;
    const bool contacted = contactCallbacks > 0 || world->statistics().lastContactEventCount > 0;
    if (!fell || !resting || !stepped || !contacted) {
        std::cerr << "REAL_PHYSX_SCENE FAIL: fell=" << fell
                  << " resting=" << resting
                  << " stepped=" << stepped
                  << " contacted=" << contacted
                  << " callbacks=" << contactCallbacks
                  << " lastContacts=" << world->statistics().lastContactEventCount << '\n';
        return 6;
    }

    const Vec3 beforeImpulse = top.position;
    if (!world->set_linear_velocity(stack.back(), {4.0f, 3.0f, 0.0f})) return 7;
    for (int frame = 0; frame < 30; ++frame) world->step(1.0f / 60.0f);
    BodyState afterImpulse;
    if (!world->get_body_state(stack.back(), afterImpulse) || afterImpulse.position.x <= beforeImpulse.x + 0.1f) {
        std::cerr << "REAL_PHYSX_SCENE FAIL: velocity interaction did not move the top body\n";
        return 8;
    }

    std::cout << "REAL_PHYSX_SCENE PASS\n"
              << "  backend: " << world->backend_name() << '\n'
              << "  bottom-y: " << bottom.position.y << '\n'
              << "  top-y: " << top.position.y << '\n'
              << "  contact-callbacks: " << contactCallbacks << '\n'
              << "  raycast-body: " << hit.body << '\n'
              << "  simulation-steps: " << world->statistics().simulationSteps << '\n';
    return EXIT_SUCCESS;
}
