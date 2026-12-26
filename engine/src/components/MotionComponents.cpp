#include "shinkou/components/MotionComponents.h"
#include "shinkou/ecs/Parallel.h"

namespace shinkou::components {
namespace {
bool finite(math::Vec3 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

void target_property(PropertyBuilder &b, Component &component, ObjectId &id) {
    b.add_custom("target", PropertyType::ObjectRef, [&component, &id] {
        auto *owner = component.try_game_object();
        auto *target = owner && id ? owner->world().find_object(id) : nullptr;
        return PropertyValue{ObjectRef{target && !target->destroy_requested() ? id : 0}};
    }, [&component, &id](const PropertyValue &value) {
        const auto *ref = std::get_if<ObjectRef>(&value);
        if (!ref)
            return false;
        if (ref->id) {
            auto *owner = component.try_game_object();
            auto *target = owner ? owner->world().find_object(ref->id) : nullptr;
            if (!target || target == owner || target->destroy_requested())
                return false;
        }
        id = ref->id;
        return true;
    });
}

float blend_weight(float halfLife, float dt) {
    return halfLife == 0 ? 1.f : -std::expm1(-0.69314718f * dt / halfLife);
}

// Semi-implicit integration. Invalid authoring or overflow never commits a
// partial state. The tiny-angle branch avoids normalizing a near-zero axis.
bool advance(Motion &m, math::Transform &pose, float dt) {
    if (!(dt > 0) || !std::isfinite(dt) || !(m.drag >= 0) || !std::isfinite(m.drag) ||
        !(m.maxSpeed >= 0) || !std::isfinite(m.maxSpeed))
        return false;
    auto velocity = (m.velocity + m.acceleration * dt) * (1.f / (1.f + m.drag * dt));
    if (!finite(velocity) || !finite(m.angularVelocity))
        return false;
    if (m.maxSpeed > 0) {
        const float speed = math::Length(velocity);
        if (!std::isfinite(speed))
            return false;
        if (speed > m.maxSpeed)
            velocity *= m.maxSpeed / speed;
    }
    const auto position = pose.position + velocity * dt;
    if (!finite(position) || !finite(pose.scale))
        return false;
    const auto delta = m.angularVelocity * dt;
    const auto angle2 = math::LengthSquared(delta);
    const auto norm = math::LengthSquared(pose.rotation);
    if (!std::isfinite(angle2) || !std::isfinite(norm) || norm <= math::Epsilon * math::Epsilon)
        return false;
    if (angle2 > 0) {
        const auto q = angle2 <= math::Epsilon * math::Epsilon
                           ? math::Quat{delta.x * .5f, delta.y * .5f, delta.z * .5f, 1}
                           : math::FromAxisAngle(delta, std::sqrt(angle2));
        pose.rotation = math::Normalize(pose.rotation * q);
    }
    m.velocity = velocity;
    pose.position = position;
    return true;
}
} // namespace

void MotionComponent::define_properties(PropertyBuilder &b) {
    b.add("velocity", &motion.velocity);
    b.add("acceleration", &motion.acceleration);
    b.add("angularVelocity", &motion.angularVelocity);
    b.add("drag", &motion.drag, PropertyFlags::Serialized, 0, 100000, .01);
    b.add("maxSpeed", &motion.maxSpeed, PropertyFlags::Serialized, 0, 1e9, .1);
}
void MotionComponent::on_update(Seconds dt) {
    if (auto *t = game_object().transform_component()) {
        auto pose = t->local;
        if (advance(motion, pose, dt))
            t->set_local_transform(pose);
    }
}

bool FollowComponent::follow(const GameObject &target) {
    if (!try_game_object() || &target == try_game_object() || target.destroy_requested() ||
        &target.world() != &game_object().world())
        return false;
    target_ = target.id();
    return true;
}
void FollowComponent::define_properties(PropertyBuilder &b) {
    target_property(b, *this, target_);
    b.add("offset", &offset);
    b.add("halfLife", &halfLife, PropertyFlags::Serialized, 0, 3600, .01);
}
void FollowComponent::on_update(Seconds dt) {
    if (!target_ || !finite(offset) || !std::isfinite(halfLife) || halfLife < 0)
        return;
    auto &owner = game_object();
    auto *local = owner.transform_component();
    const auto *target = owner.world().find_object(target_);
    if (!local || !target || !target->active_in_hierarchy() || !target->transform_component())
        return;
    auto goal = math::TransformPoint(target->transform_component()->world_matrix(), {}) + offset;
    if (const auto *parent = owner.parent()) {
        math::Mat4 inverse;
        if (!parent->transform_component() ||
            !math::InverseAffine(parent->transform_component()->world_matrix(), inverse))
            return;
        goal = math::TransformPoint(inverse, goal);
    }
    const float weight = blend_weight(halfLife, dt);
    local->set_position(math::Lerp(local->local.position, goal, weight));
}

void LookAtConstraintComponent::define_properties(PropertyBuilder &b) {
    target_property(b, *this, target.id);
    b.add_enum("mode", &mode, {{0, "Spatial"}, {1, "PlanarXY"}});
    b.add("up", &up);
    b.add("halfLife", &halfLife, PropertyFlags::Serialized, 0, 3600, .01);
}

void LookAtConstraintComponent::on_update(Seconds dt) {
    if (!target.id || !std::isfinite(halfLife) || halfLife < 0)
        return;
    auto &owner = game_object();
    auto *local = owner.transform_component();
    const auto *goal = owner.world().find_object(target.id);
    if (!local || !goal || goal == &owner || !goal->active_in_hierarchy() ||
        !goal->transform_component())
        return;
    auto point = math::TransformPoint(goal->transform_component()->world_matrix(), {});
    auto vertical = up;
    if (const auto *parent = owner.parent()) {
        math::Mat4 inverse;
        if (!parent->transform_component() ||
            !math::InverseAffine(parent->transform_component()->world_matrix(), inverse))
            return;
        point = math::TransformPoint(inverse, point);
        vertical = math::TransformVector(inverse, vertical);
    }
    auto forward = point - local->local.position;
    if (mode == Mode::PlanarXY)
        forward.z = 0;
    const auto length2 = math::LengthSquared(forward);
    if (!math::IsFinite(length2) || length2 <= math::Epsilon * math::Epsilon)
        return;
    math::Quat rotation;
    if (mode == Mode::PlanarXY) {
        rotation = math::FromAxisAngle({0, 0, 1}, std::atan2(forward.y, forward.x));
    } else {
        // The view basis is orthonormal at the origin. Its transpose maps
        // local +Z onto the requested direction in parent space.
        math::Transform frame;
        if (!finite(vertical) ||
            !math::Decompose(math::Transpose(math::LookAt({}, forward, vertical)), frame))
            return;
        rotation = frame.rotation;
    }
    const auto old = local->local.rotation;
    if (math::Dot(old, rotation) < 0)
        rotation = -rotation;
    if (math::LengthSquared(old - rotation) > math::Epsilon * math::Epsilon)
        local->set_rotation(math::Slerp(old, rotation, blend_weight(halfLife, dt)));
}

void MotionSystem::on_update(Seconds dt) {
    if (!(dt > 0))
        return;
    auto &w = world();
    auto &query = w.ecs().store().query<MotionBody, ecs::LocalToWorld>();
    const auto run = [&w, dt](ecs::Chunk &chunk, MotionBody *bodies, ecs::LocalToWorld *output) {
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            auto &body = bodies[i];
            if (!w.find_object(chunk.entities()[i]) && advance(body.motion, body.pose, dt))
                output[i].matrix = math::TransformMatrix(body.pose);
        }
    };
    if (auto *jobs = w.job_system())
        ecs::parallel_chunks<MotionBody, ecs::LocalToWorld>(*jobs, query, 8, run);
    else
        for (auto *chunk : query.chunks())
            run(*chunk, chunk->data<MotionBody>(), chunk->data<ecs::LocalToWorld>());
}

void register_motion_components(World &w) {
    w.register_component_type<MotionComponent>("Motion");
    w.register_component_type<FollowComponent>("Follow");
    w.register_component_type<LookAtConstraintComponent>("LookAtConstraint");
}
} // namespace shinkou::components
