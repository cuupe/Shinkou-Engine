#include "shinkou/components/ConstraintComponents.h"
#include "shinkou/World.h"
#include "shinkou/components/CameraComponent.h"
#include <algorithm>
#include <cmath>

namespace shinkou::components {
namespace {
using Transform = math::Transform;
using Matrix = math::Mat4;

bool finite(math::Vec3 v) {
    return math::IsFinite(v.x) && math::IsFinite(v.y) && math::IsFinite(v.z);
}

float factor(Seconds dt, float halfLife) {
    if (!std::isfinite(halfLife) || halfLife < 0)
        return 0;
    return halfLife == 0 ? 1.f : -std::expm1(-0.69314718056f * dt / halfLife);
}

bool changed(math::Vec3 a, math::Vec3 b) {
    return a.x != b.x || a.y != b.y || a.z != b.z;
}

bool changed(math::Quat a, math::Quat b) {
    if (math::Dot(a, b) < 0)
        b = -b;
    constexpr auto tolerance = 4 * std::numeric_limits<float>::epsilon();
    return math::LengthSquared(a - b) > tolerance * tolerance;
}

void target_field(PropertyBuilder &p, const char *name, Component &component, ObjectRef &ref) {
    p.add_custom(name, PropertyType::ObjectRef, [&component, &ref] {
        auto *owner = component.try_game_object();
        auto *source = owner && ref.id ? owner->world().find_object(ref.id) : nullptr;
        return PropertyValue{source && !source->destroy_requested() ? ref : ObjectRef{}};
    }, [&component, &ref](const PropertyValue &v) {
        auto *value = std::get_if<ObjectRef>(&v);
        if (!value)
            return false;
        if (value->id) {
            auto *owner = component.try_game_object();
            auto *source = owner ? owner->world().find_object(value->id) : nullptr;
            if (!source || source == owner || source->destroy_requested())
                return false;
        }
        ref = *value;
        return true;
    });
}

bool bind_source(const GameObject *owner, const GameObject &source, bool keep,
                 ObjectRef &ref, Transform &offset) {
    if (!owner || owner == &source || &owner->world() != &source.world() ||
        source.destroy_requested() || owner->destroy_requested())
        return false;
    Transform next;
    if (keep) {
        Matrix inverse;
        if (!math::InverseAffine(source.transform_component()->world_matrix(), inverse) ||
            !math::Decompose(inverse * owner->transform_component()->world_matrix(), next))
            return false;
    }
    ref.id = source.id();
    offset = next;
    return true;
}

bool source_pose(const GameObject &owner, ObjectRef ref, const Transform &offset,
                 const Matrix *parentInverse, bool positionOnly, Transform &result) {
    const auto *source = ref.id ? owner.world().find_object(ref.id) : nullptr;
    if (!source || source == &owner || !source->active_in_hierarchy())
        return false;
    const auto &matrix = source->transform_component()->world_matrix();
    if (positionOnly) {
        auto pos = math::TransformPoint(matrix, offset.position);
        result.position = parentInverse ? math::TransformPoint(*parentInverse, pos) : pos;
        return finite(result.position);
    }
    const auto length2 = math::LengthSquared(offset.rotation);
    if (!math::IsFinite(length2) || length2 <= math::Epsilon * math::Epsilon)
        return false;
    const auto world = matrix * math::TransformMatrix(offset);
    return math::Decompose(parentInverse ? *parentInverse * world : world, result);
}

const GameObject *active_camera(const World &world) {
    const CameraComponent *selected = nullptr;
    world.each_component<CameraComponent>([&](const CameraComponent &candidate) {
        if (!candidate.active || !candidate.is_active_and_enabled())
            return;
        if (!selected || candidate.priority > selected->priority ||
            (candidate.priority == selected->priority &&
             candidate.game_object().id() < selected->game_object().id()))
            selected = &candidate;
    });
    return selected ? &selected->game_object() : nullptr;
}

void face(BillboardComponent &item, const GameObject &camera, Seconds dt) {
    auto &owner = item.game_object();
    const auto alpha = factor(dt, item.halfLife);
    if (&camera == &owner || !camera.active_in_hierarchy() || !(alpha > 0))
        return;
    auto *local = owner.transform_component();
    const auto &view = camera.transform_component()->world_matrix();
    const auto *parent = owner.parent();
    const auto *basis = parent ? &parent->transform_component()->world_matrix() : nullptr;
    auto up = item.up;
    math::Vec3 forward;
    if (item.mode == BillboardComponent::Mode::ScreenAligned) {
        forward = -math::TransformVector(view, {0, 0, 1});
        up = math::TransformVector(view, {0, 1, 0});
    } else {
        const auto pos = basis ? math::TransformPoint(*basis, local->local.position) : local->local.position;
        forward = math::TransformPoint(view, {}) - pos;
        if (item.mode == BillboardComponent::Mode::Cylindrical) {
            up = math::Normalize(up);
            if (math::LengthSquared(up) < .5f)
                return;
            const float initial = math::LengthSquared(forward);
            forward -= up * math::Dot(forward, up);
            if (math::LengthSquared(forward) <= initial * math::Epsilon * math::Epsilon)
                return; // almost parallel to the lock axis
        }
    }
    if (basis) {
        Matrix inverse;
        if (!math::InverseAffine(*basis, inverse))
            return;
        forward = math::TransformVector(inverse, forward);
        up = math::TransformVector(inverse, up);
    }
    const auto length2 = math::LengthSquared(forward);
    if (!finite(up) || !std::isfinite(length2) || length2 <= math::Epsilon * math::Epsilon)
        return;
    if (item.flip)
        forward = -forward;
    Transform result;
    if (!math::Decompose(math::Transpose(math::LookAt({}, forward, up)), result))
        return;
    const auto old = local->local.rotation;
    if (changed(old, result.rotation))
        local->set_rotation(alpha >= 1 ? result.rotation : math::Slerp(old, result.rotation, alpha));
}
} // namespace

bool ParentConstraintComponent::bind(const GameObject &source, bool keepWorld) noexcept {
    return bind_source(try_game_object(), source, keepWorld, target, offset);
}
bool ParentConstraintComponent::bind_secondary(const GameObject &source, bool keepWorld) noexcept {
    return bind_source(try_game_object(), source, keepWorld, secondary, secondaryOffset);
}

void ParentConstraintComponent::define_properties(PropertyBuilder &p) {
    target_field(p, "target", *this, target);
    p.add("offset", &offset);
    target_field(p, "secondary", *this, secondary);
    p.add("secondaryOffset", &secondaryOffset);
    p.add("mix", &mix, PropertyFlags::Serialized, 0, 1, .01);
    p.add("copyPosition", &copyPosition);
    p.add("copyRotation", &copyRotation);
    p.add("copyScale", &copyScale);
    p.add("halfLife", &halfLife, PropertyFlags::Serialized, 0, 3600, .01);
}

void ParentConstraintComponent::on_update(Seconds dt) {
    const float alpha = factor(dt, halfLife);
    if (!(alpha > 0) || !(mix >= 0 && mix <= 1) || !(copyPosition || copyRotation || copyScale))
        return;
    auto &owner = game_object();
    const auto *parent = owner.parent();
    Matrix inverse;
    if (parent && !math::InverseAffine(parent->transform_component()->world_matrix(), inverse))
        return;
    const bool positionOnly = !copyRotation && !copyScale;
    Transform a, b;
    if (mix < 1 && !source_pose(owner, target, offset, parent ? &inverse : nullptr, positionOnly, a))
        return;
    if (mix > 0 && !source_pose(owner, secondary, secondaryOffset, parent ? &inverse : nullptr,
                                positionOnly, b))
        return;
    const Transform goal = mix == 0 ? a : mix == 1 ? b : math::Blend(a, b, mix);
    auto *local = owner.transform_component();
    const auto &old = local->local;
    auto next = old;
    if (copyPosition)
        next.position = alpha >= 1 ? goal.position : math::Lerp(old.position, goal.position, alpha);
    if (copyRotation)
        next.rotation = alpha >= 1 ? goal.rotation : math::Slerp(old.rotation, goal.rotation, alpha);
    if (copyScale)
        next.scale = alpha >= 1 ? goal.scale : math::Lerp(old.scale, goal.scale, alpha);
    if (changed(next.position, old.position) || changed(next.rotation, old.rotation) ||
        changed(next.scale, old.scale))
        local->set_local_transform(next);
}

void BillboardComponent::define_properties(PropertyBuilder &p) {
    target_field(p, "camera", *this, camera);
    p.add_enum("mode", &mode, {{0, "Spherical"}, {1, "Cylindrical"}, {2, "ScreenAligned"}});
    p.add("up", &up);
    p.add("flip", &flip);
    p.add("halfLife", &halfLife, PropertyFlags::Serialized, 0, 3600, .01);
}

void update_billboards(World &world, Seconds dt) noexcept {
    bool searched = false;
    const GameObject *automatic = nullptr;
    world.each_component<BillboardComponent>([&](BillboardComponent &item) {
        if (!item.is_active_and_enabled())
            return;
        if (!item.camera.id && !searched) {
            automatic = active_camera(world);
            searched = true;
        }
        const auto *camera = item.camera.id ? world.find_object(item.camera.id) : automatic;
        if (camera)
            face(item, *camera, dt);
    });
}

void register_constraint_components(World &world) {
    world.register_component_type<ParentConstraintComponent>("ParentConstraint");
    world.register_component_type<BillboardComponent>("Billboard");
}
} // namespace shinkou::components
