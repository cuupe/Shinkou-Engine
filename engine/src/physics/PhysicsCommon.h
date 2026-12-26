#pragma once

#include "shinkou/physics/PhysicsWorld.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace shinkou::physics::detail {

inline bool finite_vec3(math::Vec3 value) noexcept {
    return math::IsFinite(value);
}

inline bool finite_quat(math::Quat value) noexcept {
    return math::IsFinite(value);
}

inline bool valid_shape(const ShapeDesc &shape) noexcept {
    if (!finite_vec3(shape.halfExtents) || !finite_vec3(shape.planeNormal) ||
        !finite_vec3(shape.localPosition) || !finite_quat(shape.localRotation) ||
        !math::IsFinite(shape.radius) || !math::IsFinite(shape.halfHeight) || shape.radius < 0.0f ||
        shape.halfHeight < 0.0f)
        return false;
    for (const math::Vec3 vertex : shape.vertices)
        if (!finite_vec3(vertex))
            return false;
    if (shape.type == ShapeType::Box &&
        (shape.halfExtents.x <= math::Epsilon || shape.halfExtents.y <= math::Epsilon ||
         shape.halfExtents.z <= math::Epsilon))
        return false;
    if ((shape.type == ShapeType::Sphere || shape.type == ShapeType::Capsule) &&
        shape.radius <= math::Epsilon)
        return false;
    if (shape.type == ShapeType::Plane) {
        const float length = math::Length(shape.planeNormal);
        if (!std::isfinite(length) || length <= math::Epsilon)
            return false;
    }
    if ((shape.type == ShapeType::ConvexMesh || shape.type == ShapeType::TriangleMesh) &&
        shape.vertices.empty())
        return false;
    if (shape.type == ShapeType::TriangleMesh) {
        if (shape.indices.size() < 3 || shape.indices.size() % 3 != 0)
            return false;
        for (const std::uint32_t index : shape.indices)
            if (index >= shape.vertices.size())
                return false;
    }
    return shape.type <= ShapeType::TriangleMesh;
}

inline bool valid_joint(const JointDesc &j) noexcept {
    if (j.bodyA == j.bodyB || j.type > JointType::Distance || !finite_vec3(j.localAnchorA) ||
        !finite_vec3(j.localAnchorB) || !finite_quat(j.localRotationA) ||
        !finite_quat(j.localRotationB) || !std::isfinite(math::LengthSquared(j.localRotationA)) ||
        !std::isfinite(math::LengthSquared(j.localRotationB)) ||
        math::LengthSquared(j.localRotationA) <= math::Epsilon * math::Epsilon ||
        math::LengthSquared(j.localRotationB) <= math::Epsilon * math::Epsilon)
        return false;
    if (j.type == JointType::Distance &&
        (!std::isfinite(j.minDistance) || !std::isfinite(j.maxDistance) || j.minDistance < 0 ||
         j.maxDistance < j.minDistance))
        return false;
    if (j.enableLimit &&
        (j.type != JointType::Hinge ||
         !(j.lowerLimit > -math::Pi && j.lowerLimit < j.upperLimit && j.upperLimit < math::Pi)))
        return false;
    return !j.enableMotor || (j.type == JointType::Hinge && std::isfinite(j.motorSpeed) &&
                              std::isfinite(j.maxMotorTorque) && j.maxMotorTorque > 0);
}

inline bool valid_body(const BodyDesc &desc) noexcept {
    return finite_vec3(desc.position) && finite_vec3(desc.velocity) &&
           finite_vec3(desc.angularVelocity) && finite_quat(desc.rotation) &&
           math::IsFinite(desc.mass) && desc.mass >= 0 &&
           desc.shapes.size() <= std::size_t{1} + std::numeric_limits<ShapeIndex>::max();
}

inline CollisionFilter combined_filter(CollisionFilter body, CollisionFilter shape) noexcept {
    if (shape.layer != 1u || shape.mask != 0xffffffffu) {
        body.layer &= shape.layer;
        body.mask &= shape.mask;
    }
    return body;
}

inline PhysicsWorldConfig sanitize(PhysicsWorldConfig config) noexcept {
    if (!finite_vec3(config.gravity))
        config.gravity = {0.0f, -9.81f, 0.0f};
    if (!config.defaultMaterial.valid())
        config.defaultMaterial = {};
    if (!math::IsFinite(config.fixedTimeStep) || config.fixedTimeStep <= 0)
        config.fixedTimeStep = 1.f / 60;
    if (!config.maxSubSteps)
        config.maxSubSteps = 1;
    if (!config.contactEventCapacity)
        config.enableContactEvents = false;
    config.positionIterations = std::clamp(config.positionIterations, 1u, 64u);
    config.workerThreads = std::min(config.workerThreads, 64u);
    config.velocityIterations = std::clamp(config.velocityIterations, 1u, 64u);
    config.maxCcdPasses = std::min(config.maxCcdPasses, 16u);
    return config;
}

// Keep the clamp and accumulator in double. A rounded float product can lose
// the last substep at the cap. Allow only rounding on the scale of one step.
template <class Simulate>
bool advance(const PhysicsWorldConfig &config, double &pending, float dt, Simulate simulate) {
    const double step = config.fixedTimeStep;
    const double cap = step * config.maxSubSteps;
    const double duration = std::min(double(dt), cap);
    if (!config.useFixedTimeStep)
        return simulate(static_cast<float>(duration));
    // A caller passing float(step * maxSubSteps) can be several single-step
    // ulps short of the exact product. Recognize that precise cap spelling.
    pending += dt == static_cast<float>(cap) ? cap : duration;
    const double tolerance = 2.0 * std::numeric_limits<float>::epsilon() * step;
    for (std::uint32_t i = 0; i < config.maxSubSteps && pending + tolerance >= step; ++i) {
        if (!simulate(config.fixedTimeStep))
            return false;
        pending = std::max(0.0, pending - step);
    }
    return true;
}

inline void publish(const std::shared_ptr<ContactListener> &current,
                    const std::vector<ContactEvent> &events) {
    // A handler can unregister itself or drain the queue. Keep the callable
    // and the current event alive and recheck the queue before advancing.
    const auto listener = current;
    if (!listener)
        return;
    for (std::size_t i = 0; i < events.size() && listener == current; ++i) {
        const auto event = events[i];
        (*listener)(event);
    }
}

inline void drain(std::vector<ContactEvent> &queue, std::vector<ContactEvent> &output) {
    if (output.capacity() >= queue.capacity())
        output.swap(queue);
    else
        output.assign(queue.begin(), queue.end());
    queue.clear();
}

} // namespace shinkou::physics::detail
