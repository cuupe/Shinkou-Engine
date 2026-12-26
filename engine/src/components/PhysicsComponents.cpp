#include "shinkou/components/PhysicsComponents.h"
#include "shinkou/World.h"
#include <algorithm>
#include <array>

namespace shinkou::components {
namespace {
bool finite(math::Vec3 value) noexcept {
    return math::IsFinite(value.x) && math::IsFinite(value.y) && math::IsFinite(value.z);
}

bool positive(math::Vec3 value) noexcept {
    return finite(value) && value.x > 0 && value.y > 0 && value.z > 0;
}

bool same(math::Vec3 a, math::Vec3 b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

// Decomposing a rotating parent introduces a few ulps of scale drift. Avoid
// recreating bodies just because the lengths of its basis vectors rounded.
bool same_scale(float a, float b) noexcept {
    return std::abs(a - b) <= 32 * std::numeric_limits<float>::epsilon() * std::max(a, b);
}

bool same_scale(math::Vec3 a, math::Vec3 b) noexcept {
    return same_scale(a.x, b.x) && same_scale(a.y, b.y) && same_scale(a.z, b.z);
}

bool rigid_parent(const math::Mat4 &matrix, math::Transform &pose) noexcept {
    return math::Decompose(matrix, pose) && positive(pose.scale) &&
           same_scale(pose.scale.x, pose.scale.y) && same_scale(pose.scale.x, pose.scale.z);
}

bool world_pose(const GameObject &object, bool dynamic, math::Transform &pose) noexcept {
    const auto &transform = *object.transform_component();
    if (!object.parent()) {
        pose = transform.local;
    } else {
        // A rotating dynamic child under non-uniform parent scale generally
        // needs shear to represent a rigid world pose in local coordinates.
        math::Transform parent;
        const auto *ancestor = object.parent()->transform_component();
        if (!ancestor || (dynamic && !rigid_parent(ancestor->world_matrix(), parent)) ||
            !math::Decompose(transform.world_matrix(), pose))
            return false;
    }
    return positive(pose.scale) && finite(pose.position);
}

bool write_pose(GameObject &object, const physics::BodyState &state) {
    auto &transform = *object.transform_component();
    auto local = transform.local;
    local.position = state.position;
    local.rotation = state.rotation;
    if (object.parent()) {
        // Parents were written in depth order. Recompose their latest locals
        // to avoid a whole-world transform pass at every hierarchy level.
        auto matrix = math::Mat4::Identity();
        for (auto *node = object.parent(); node; node = node->parent()) {
            const auto *ancestor = node->transform_component();
            if (!ancestor)
                return false;
            matrix = math::TransformMatrix(ancestor->local) * matrix;
        }
        math::Transform parent;
        if (!rigid_parent(matrix, parent))
            return false;
        const auto inverse = math::Conjugate(parent.rotation);
        local.position = math::Rotate(inverse, state.position - parent.position) / parent.scale;
        local.rotation = inverse * state.rotation;
    }
    if (same(transform.local.position, local.position) &&
        math::LengthSquared(transform.local.rotation - local.rotation) == 0)
        return false;
    return transform.set_local_transform(local);
}

template <class T> const T *active(const T *component) noexcept {
    return component && component->enabled() ? component : nullptr;
}

using Version = std::pair<ComponentId, std::uint64_t>;
template <class T> Version version(const T *component) noexcept {
    return active(component) ? Version{component->id(), component->revision()} : Version{};
}

struct Binding {
    GameObject *object{};
    const RigidBodyComponent *rigidBody{};
    const PhysicsMaterialComponent *material{};
    const BoxColliderComponent *box{};
    const SphereColliderComponent *sphere{};
    const CapsuleColliderComponent *capsule{};
    physics::BodyId body{};
    bool dynamic{};
    math::Mat4 lastMatrix{};
    math::Vec3 scale{};
    math::Vec3 initialVelocity{}, initialAngularVelocity{};
    std::array<Version, 5> applied{};

    std::array<Version, 5> versions() const noexcept {
        return {version(rigidBody), version(material), version(box), version(sphere),
                version(capsule)};
    }

    bool enabled() const noexcept {
        return object->active_in_hierarchy() && !object->destroy_requested() &&
               object->transform_component() && (!rigidBody || rigidBody->enabled()) &&
               (active(box) || active(sphere) || active(capsule));
    }

    bool append_shapes(physics::BodyDesc &desc, math::Vec3 size) const {
        desc.filter = {0, 0};
        const auto append = [&](const ColliderSettings &settings, physics::ShapeDesc shape) {
            shape.filter = {settings.layer, settings.mask};
            desc.filter.layer |= settings.layer;
            desc.filter.mask |= settings.mask;
            shape.localPosition = settings.center * size;
            shape.simulationEnabled = settings.simulationEnabled;
            shape.queryEnabled = settings.queryEnabled;
            if (active(material))
                shape.material = material->settings();
            if (!finite(shape.localPosition) || !positive(shape.halfExtents) ||
                !math::IsFinite(shape.radius) || shape.radius <= 0 ||
                !math::IsFinite(shape.halfHeight) || shape.halfHeight <= 0)
                return false;
            desc.shapes.push_back(std::move(shape));
            return true;
        };
        if (active(box)) {
            const auto &settings = box->settings();
            desc.halfExtents = settings.halfExtents * size;
            if (!append(settings, physics::ShapeDesc::box(desc.halfExtents)))
                return false;
        }
        // Preserve round geometry conservatively under non-uniform scale.
        const float uniform = std::max({size.x, size.y, size.z});
        if (active(sphere)) {
            const auto &settings = sphere->settings();
            if (!append(settings, physics::ShapeDesc::sphere(settings.radius * uniform)))
                return false;
        }
        if (active(capsule)) {
            const auto &settings = capsule->settings();
            if (!append(settings, physics::ShapeDesc::capsule(settings.radius * uniform,
                                                              settings.halfHeight * uniform)))
                return false;
        }
        return true;
    }
};
} // namespace

bool RigidBodySettings::valid() const noexcept {
    return math::IsFinite(mass) && mass > 0 && math::IsFinite(linearDamping) &&
           linearDamping >= 0 && math::IsFinite(angularDamping) && angularDamping >= 0 &&
           finite(initialVelocity) && finite(initialAngularVelocity);
}

bool ColliderSettings::valid() const noexcept {
    return finite(center) && (simulationEnabled || queryEnabled);
}

bool BoxColliderSettings::valid() const noexcept {
    return ColliderSettings::valid() && positive(halfExtents);
}

bool SphereColliderSettings::valid() const noexcept {
    return ColliderSettings::valid() && math::IsFinite(radius) && radius > 0;
}

bool CapsuleColliderSettings::valid() const noexcept {
    return ColliderSettings::valid() && math::IsFinite(radius) && radius > 0 &&
           math::IsFinite(halfHeight) && halfHeight > 0;
}

void RigidBodyComponent::define_properties(PropertyBuilder &builder) {
    field(builder, "dynamic", &RigidBodySettings::dynamic);
    field(builder, "kinematic", &RigidBodySettings::kinematic);
    field(builder, "startAwake", &RigidBodySettings::startAwake);
    field(builder, "mass", &RigidBodySettings::mass);
    field(builder, "linearDamping", &RigidBodySettings::linearDamping);
    field(builder, "angularDamping", &RigidBodySettings::angularDamping);
    field(builder, "initialVelocity", &RigidBodySettings::initialVelocity);
    field(builder, "initialAngularVelocity", &RigidBodySettings::initialAngularVelocity);
    field(builder, "continuousCollision", &RigidBodySettings::continuousCollision);
}

void PhysicsMaterialComponent::define_properties(PropertyBuilder &builder) {
    field(builder, "staticFriction", &physics::PhysicsMaterialDesc::staticFriction);
    field(builder, "dynamicFriction", &physics::PhysicsMaterialDesc::dynamicFriction);
    field(builder, "restitution", &physics::PhysicsMaterialDesc::restitution);
}

void BoxColliderComponent::define_properties(PropertyBuilder &builder) {
    ColliderComponent::define_properties(builder);
    field(builder, "halfExtents", &BoxColliderSettings::halfExtents);
}

void SphereColliderComponent::define_properties(PropertyBuilder &builder) {
    ColliderComponent::define_properties(builder);
    field(builder, "radius", &SphereColliderSettings::radius);
}

void CapsuleColliderComponent::define_properties(PropertyBuilder &builder) {
    ColliderComponent::define_properties(builder);
    field(builder, "radius", &CapsuleColliderSettings::radius);
    field(builder, "halfHeight", &CapsuleColliderSettings::halfHeight);
}

void register_physics_components(World &world) {
    world.register_component_type<RigidBodyComponent>("RigidBody");
    world.register_component_type<BoxColliderComponent>("BoxCollider");
    world.register_component_type<SphereColliderComponent>("SphereCollider");
    world.register_component_type<CapsuleColliderComponent>("CapsuleCollider");
    world.register_component_type<PhysicsMaterialComponent>("PhysicsMaterial");
}

struct PhysicsSceneSystem::Impl {
    physics::IPhysicsWorld &backend;
    std::uint64_t worldId{}, composition{}, hierarchy{};
    std::size_t bodyCount{};
    std::unordered_map<ObjectId, Binding> bindings;
    std::vector<Binding *> ordered;

    explicit Impl(physics::IPhysicsWorld &physics) : backend(physics) {}

    void release(Binding &entry) {
        if (!entry.body)
            return;
        if (backend.is_valid(entry.body))
            backend.destroy_body(entry.body);
        entry.body = physics::InvalidBodyId;
        --bodyCount;
    }

    void clear() {
        for (auto &item : bindings)
            release(item.second);
        bindings.clear();
        ordered.clear();
        worldId = composition = hierarchy = 0;
    }

    void index(World &world) {
        if (worldId != world.instance_id()) {
            clear();
            worldId = world.instance_id();
        }
        // Component addresses survive storage changes and chunk migrations.
        // Reacquire all pointers after any composition change, including a
        // destroy from a contact callback between prepare and synchronize.
        if (composition != world.composition_revision()) {
            for (auto &item : bindings)
                item.second.object = nullptr;
            ordered.clear();
            const auto visit = [&](Component &component) {
                auto &object = component.game_object();
                auto &entry = bindings[object.id()];
                if (entry.object)
                    return;
                entry.object = &object;
                entry.rigidBody = object.get_component<RigidBodyComponent>();
                entry.material = object.get_component<PhysicsMaterialComponent>();
                entry.box = object.get_component<BoxColliderComponent>();
                entry.sphere = object.get_component<SphereColliderComponent>();
                entry.capsule = object.get_component<CapsuleColliderComponent>();
                ordered.push_back(&entry);
            };
            world.each_component<BoxColliderComponent>(visit);
            world.each_component<SphereColliderComponent>(visit);
            world.each_component<CapsuleColliderComponent>(visit);
            for (auto it = bindings.begin(); it != bindings.end();) {
                if (it->second.object) {
                    ++it;
                    continue;
                }
                release(it->second);
                it = bindings.erase(it);
            }
            composition = world.composition_revision();
            hierarchy = 0;
        }
        if (hierarchy != world.hierarchy_revision()) {
            std::sort(ordered.begin(), ordered.end(), [](const Binding *a, const Binding *b) {
                const auto x = a->object->hierarchy_depth(), y = b->object->hierarchy_depth();
                return x == y ? a->object->id() < b->object->id() : x < y;
            });
            hierarchy = world.hierarchy_revision();
        }
    }

    void prepare(Binding &entry) {
        if (!entry.enabled()) {
            release(entry);
            return;
        }
        const auto &matrix = entry.object->transform_component()->world_matrix();
        const auto current = entry.versions();
        const bool rebuild = !entry.body || !backend.is_valid(entry.body) ||
                             current != entry.applied;
        if (!rebuild && std::equal(matrix.m, matrix.m + 16, entry.lastMatrix.m))
            return;

        const auto *settings = entry.rigidBody ? &entry.rigidBody->settings() : nullptr;
        const bool kinematic = settings && settings->kinematic;
        const bool dynamic = settings && settings->dynamic && !kinematic;
        math::Transform pose;
        if (!world_pose(*entry.object, dynamic, pose)) {
            release(entry);
            return;
        }
        if (!rebuild && same_scale(entry.scale, pose.scale)) {
            const bool moved = kinematic
                ? backend.set_kinematic_target(entry.body, pose.position, pose.rotation)
                : backend.set_body_transform(entry.body, pose.position, pose.rotation);
            if (moved) {
                entry.lastMatrix = matrix;
                return;
            }
        }

        physics::BodyDesc desc;
        desc.position = pose.position;
        desc.rotation = pose.rotation;
        desc.dynamic = dynamic || kinematic;
        desc.kinematic = kinematic;
        desc.userData = entry.object->id();
        if (settings) {
            desc.mass = settings->mass;
            desc.startAwake = settings->startAwake;
            desc.linearDamping = settings->linearDamping;
            desc.angularDamping = settings->angularDamping;
            if (dynamic) {
                desc.continuousCollision = settings->continuousCollision;
                desc.velocity = settings->initialVelocity;
                desc.angularVelocity = settings->initialAngularVelocity;
                physics::BodyState old;
                if (entry.body && entry.dynamic && current[0].first == entry.applied[0].first &&
                    backend.get_body_state(entry.body, old)) {
                    if (same(settings->initialVelocity, entry.initialVelocity))
                        desc.velocity = old.linearVelocity;
                    if (same(settings->initialAngularVelocity, entry.initialAngularVelocity))
                        desc.angularVelocity = old.angularVelocity;
                }
                entry.initialVelocity = settings->initialVelocity;
                entry.initialAngularVelocity = settings->initialAngularVelocity;
            }
        }
        release(entry);
        desc.shapes.reserve(3);
        if (!entry.append_shapes(desc, pose.scale))
            return;
        entry.body = backend.create_body(desc);
        if (entry.body) {
            ++bodyCount;
            entry.applied = current;
            entry.dynamic = dynamic;
            entry.scale = pose.scale;
            entry.lastMatrix = matrix;
        }
    }
};

PhysicsSceneSystem::PhysicsSceneSystem(physics::IPhysicsWorld &backend)
    : impl_(std::make_unique<Impl>(backend)) {}

PhysicsSceneSystem::~PhysicsSceneSystem() {
    clear();
}

void PhysicsSceneSystem::clear() {
    impl_->clear();
}

void PhysicsSceneSystem::prepare(World &world) {
    impl_->index(world);
    if (impl_->ordered.empty())
        return;
    world.refresh_transforms();
    for (auto *entry : impl_->ordered)
        impl_->prepare(*entry);
}

void PhysicsSceneSystem::synchronize(World &world) {
    if (impl_->worldId != world.instance_id())
        return;
    impl_->index(world);
    bool changed = false;
    for (auto *entry : impl_->ordered) {
        if (!entry->body)
            continue;
        if (!entry->enabled()) {
            impl_->release(*entry);
            continue;
        }
        if (!entry->dynamic || entry->applied != entry->versions())
            continue;
        physics::BodyState state;
        if (impl_->backend.get_body_state(entry->body, state))
            changed |= write_pose(*entry->object, state);
    }
    if (changed) {
        world.refresh_transforms();
        for (auto *entry : impl_->ordered)
            if (entry->body && entry->dynamic)
                entry->lastMatrix = entry->object->transform_component()->world_matrix();
    }
}

void PhysicsSceneSystem::step(World &world, Seconds dt) {
    prepare(world);
    if (math::IsFinite(dt) && dt > 0)
        impl_->backend.step(dt);
    synchronize(world);
}

physics::BodyId PhysicsSceneSystem::body_id(const GameObject &object) const noexcept {
    if (impl_->worldId != object.world().instance_id())
        return physics::InvalidBodyId;
    const auto it = impl_->bindings.find(object.id());
    return it == impl_->bindings.end() ? physics::InvalidBodyId : it->second.body;
}

std::size_t PhysicsSceneSystem::body_count() const noexcept {
    return impl_->bodyCount;
}

} // namespace shinkou::components
