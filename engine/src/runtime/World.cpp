#include "shinkou/World.h"
#include "shinkou/components/GameComponents.h"
#include "shinkou/components/CameraComponent.h"
#include "shinkou/components/PrimitiveMeshComponent.h"
#include "shinkou/components/GameUi.h"
#include "shinkou/jobs/JobSystem.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <unordered_set>

namespace shinkou {
GameObject::GameObject(World &world, ObjectId id, std::string name, ObjectStorage storage)
    : world_(&world), id_(id), name_(std::move(name)), storage_(storage) {
    if (storage_ == ObjectStorage::Ecs)
        world_->enable_ecs(*this);
    add_component<components::TransformComponent>();
}

GameObject *GameObjectHandle::get() const noexcept {
    return valid() ? world->find_object(id) : nullptr;
}
bool GameObjectHandle::valid() const noexcept {
    return world != nullptr && world->find_object(id) != nullptr;
}
Component *ComponentHandle::get() const noexcept {
    return valid() ? world->find_component(id) : nullptr;
}
bool ComponentHandle::valid() const noexcept {
    return world != nullptr && world->find_component(id) != nullptr;
}

World::World() {
    static std::atomic<std::uint64_t> nextInstance{1};
    instanceId_ = nextInstance.fetch_add(1, std::memory_order_relaxed);
    registry_.set_destroy_observer(this, [](void *context, Entity entity) noexcept {
        static_cast<World *>(context)->on_ecs_entity_destroyed(entity);
    });
    register_component_type<components::TransformComponent>("Transform");
    register_component_type<components::TagComponent>("Tag");
    register_component_type<components::LifetimeComponent>("Lifetime");
    register_component_type<components::AudioSourceComponent>("AudioSource");
    register_component_type<components::AudioListenerComponent>("AudioListener");
    register_component_type<components::PrimitiveMeshComponent>("PrimitiveMesh");
    register_component_type<components::CameraComponent>("Camera");
    components::register_game_ui(*this);
    components::register_game_components(*this);
}

void EcsSystem::attach(World &world) noexcept {
    world_ = &world;
    state_ = enabled_ ? LifecycleState::Alive : LifecycleState::Inactive;
    on_create();
    if (enabled_)
        on_enable();
}

void EcsSystem::update(Seconds dt) {
    if (enabled_ && state_ == LifecycleState::Alive)
        on_update(dt);
}

void EcsSystem::dispose() noexcept {
    if (state_ == LifecycleState::Destroyed)
        return;
    if (enabled_) {
        enabled_ = false;
        on_disable();
    }
    on_destroy();
    state_ = LifecycleState::Destroyed;
    world_ = nullptr;
}

void EcsSystem::set_enabled(bool enabled) noexcept {
    if (enabled_ == enabled || state_ == LifecycleState::Destroyed)
        return;
    enabled_ = enabled;
    if (!world_)
        return;
    state_ = enabled ? LifecycleState::Alive : LifecycleState::Inactive;
    if (enabled_)
        on_enable();
    else
        on_disable();
}

GameObject &Component::game_object() noexcept {
    return *owner_;
}
const GameObject &Component::game_object() const noexcept {
    return *owner_;
}

void Component::set_enabled(bool enabled) noexcept {
    if (enabled_ == enabled || state_ == LifecycleState::DestroyRequested ||
        state_ == LifecycleState::Destroyed)
        return;
    enabled_ = enabled;
    if (!owner_ || !owner_->active_in_hierarchy())
        return;
    if (enabled_)
        on_enable();
    else
        on_disable();
}

ComponentHandle Component::handle() noexcept {
    return {owner_ ? &owner_->world() : nullptr, id_};
}

std::vector<PropertyDescriptor> Component::properties() {
    PropertyBuilder builder;
    define_properties(builder);
    return builder.take();
}

bool Component::set_property(std::string_view name, const PropertyValue &value) {
    for (auto &property : properties()) {
        if (property.name == name)
            return property.editable() && property.set(value);
    }
    return false;
}

void Component::notify_created() noexcept {
    if (state_ != LifecycleState::Constructing)
        return;
    state_ = LifecycleState::Alive;
    on_create();
}

void Component::notify_destroy_requested() noexcept {
    if (state_ == LifecycleState::DestroyRequested || state_ == LifecycleState::Destroyed)
        return;
    state_ = LifecycleState::DestroyRequested;
    on_destroy_requested();
    if (enabled_ && owner_ && owner_->active_in_hierarchy())
        on_disable();
}

void Component::notify_destroyed() noexcept {
    if (state_ == LifecycleState::Destroyed)
        return;
    on_destroy();
    state_ = LifecycleState::Destroyed;
}

void Component::notify_active_state(bool active) noexcept {
    if (state_ == LifecycleState::Destroyed || state_ == LifecycleState::DestroyRequested)
        return;
    state_ = active ? LifecycleState::Alive : LifecycleState::Inactive;
    if (active) {
        if (enabled_)
            on_enable();
    } else if (enabled_) {
        on_disable();
    }
}

namespace {
bool finite_transform_vector(math::Vec3 value) {
    return math::IsFinite(value.x) && math::IsFinite(value.y) && math::IsFinite(value.z);
}
bool valid_local(const math::Transform &value) {
    return finite_transform_vector(value.position) && finite_transform_vector(value.scale) &&
           math::IsFinite(value.rotation.x) && math::IsFinite(value.rotation.y) &&
           math::IsFinite(value.rotation.z) && math::IsFinite(value.rotation.w) &&
           math::IsFinite(math::LengthSquared(value.rotation)) &&
           math::LengthSquared(value.rotation) > math::Epsilon * math::Epsilon;
}
bool same_local(const math::Transform &a, const math::Transform &b) noexcept {
    const auto same = [](math::Vec3 x, math::Vec3 y) {
        return x.x == y.x && x.y == y.y && x.z == y.z;
    };
    return same(a.position, b.position) && same(a.scale, b.scale) &&
           a.rotation.x == b.rotation.x && a.rotation.y == b.rotation.y &&
           a.rotation.z == b.rotation.z && a.rotation.w == b.rotation.w;
}
} // namespace

bool components::TransformComponent::needs_world_update(
    const math::Mat4 &parentWorld) const noexcept {
    return dirty_ || !same_local(local, evaluatedLocal_) ||
           !std::equal(parentWorld.m, parentWorld.m + 16, parentWorld_.m);
}

bool components::TransformComponent::import_local(const math::Transform &pose) noexcept {
    // A conservative chunk write also visits untouched rows. Keep a legacy
    // direct edit to local when the ECS row still holds the evaluated value.
    if (same_local(pose, local) || (!dirty_ && same_local(pose, evaluatedLocal_)))
        return false;
    local = pose;
    mark_dirty();
    return true;
}

void components::TransformComponent::update_world(const math::Mat4 &parentWorld) noexcept {
    if (needs_world_update(parentWorld))
        evaluate_world(parentWorld, local);
}

void components::TransformComponent::evaluate_world(const math::Mat4 &parentWorld,
                                                     const math::Transform &pose) noexcept {
    // Direct writes to `local` bypass the setters, so validate here instead of
    // queueing another transform update (which set_local_transform would do).
    local = valid_local(pose) ? pose : evaluatedLocal_;
    local.rotation = math::Normalize(local.rotation);
    worldMatrix_ = math::Multiply(parentWorld, math::TransformMatrix(local));
    parentWorld_ = parentWorld;
    evaluatedLocal_ = local;
    dirty_ = false;
}

void components::TransformComponent::notify_transform_changed() noexcept {
    if (auto *object = try_game_object())
        object->notify_transform_changed();
}

bool components::TransformComponent::set_position(math::Vec3 value) noexcept {
    if (!finite_transform_vector(value))
        return false;
    local.position = value;
    mark_dirty();
    notify_transform_changed();
    return true;
}
bool components::TransformComponent::set_rotation(math::Quat value) noexcept {
    if (!math::IsFinite(value.x) || !math::IsFinite(value.y) || !math::IsFinite(value.z) ||
        !math::IsFinite(value.w) || !math::IsFinite(math::LengthSquared(value)) ||
        math::LengthSquared(value) <= math::Epsilon * math::Epsilon)
        return false;
    local.rotation = math::Normalize(value);
    mark_dirty();
    notify_transform_changed();
    return true;
}
bool components::TransformComponent::set_scale(math::Vec3 value) noexcept {
    if (!finite_transform_vector(value))
        return false;
    local.scale = value;
    mark_dirty();
    notify_transform_changed();
    return true; // Negative scale intentionally supports mirroring.
}
bool components::TransformComponent::set_local_transform(const math::Transform &value) noexcept {
    if (!valid_local(value))
        return false;
    local = value;
    local.rotation = math::Normalize(value.rotation);
    mark_dirty();
    notify_transform_changed();
    return true;
}
math::Vec3 components::TransformComponent::euler_degrees() const noexcept {
    const auto q = math::Normalize(local.rotation);
    const float direct = std::abs(q.x - editorRotation_.x) + std::abs(q.y - editorRotation_.y) +
                         std::abs(q.z - editorRotation_.z) + std::abs(q.w - editorRotation_.w);
    const float opposite = std::abs(q.x + editorRotation_.x) + std::abs(q.y + editorRotation_.y) +
                           std::abs(q.z + editorRotation_.z) + std::abs(q.w + editorRotation_.w);
    if (std::min(direct, opposite) > 1e-6f) {
        const auto r = math::ToEulerXYZ(q);
        editorEuler_ = {math::Degrees(r.x), math::Degrees(r.y), math::Degrees(r.z)};
        editorRotation_ = q;
    }
    return editorEuler_;
}
bool components::TransformComponent::set_euler_degrees(math::Vec3 value) noexcept {
    if (!finite_transform_vector(value))
        return false;
    const auto q = math::FromEulerXYZ({math::Radians(std::remainder(value.x, 360.0f)),
                                       math::Radians(std::remainder(value.y, 360.0f)),
                                       math::Radians(std::remainder(value.z, 360.0f))});
    if (!set_rotation(q))
        return false;
    editorRotation_ = local.rotation;
    editorEuler_ = value;
    return true;
}

bool components::TagComponent::has(std::string_view tag) const noexcept {
    return std::find(tags_.begin(), tags_.end(), tag) != tags_.end();
}

void components::TagComponent::define_properties(PropertyBuilder &builder) {
    builder.add_custom("tags", PropertyType::Array, [this] {
        PropertyArray result;
        result.values.reserve(tags_.size());
        for (const auto &tag : tags_)
            result.values.emplace_back(tag);
        return PropertyValue{std::move(result)};
    }, [this](const PropertyValue &value) {
        const auto *list = std::get_if<PropertyArray>(&value);
        if (!list || list->values.size() > MaxPropertyArraySize)
            return false;
        std::unordered_set<std::string_view> seen;
        std::vector<std::string> next;
        next.reserve(list->values.size());
        for (const auto &item : list->values) {
            const auto *tag = std::get_if<std::string>(&item);
            if (!tag || !seen.insert(*tag).second)
                return false;
            next.push_back(*tag);
        }
        tags_ = std::move(next);
        return true;
    });
}

void components::TagComponent::add(std::string tag) {
    if (!has(tag))
        tags_.push_back(std::move(tag));
}

bool components::TagComponent::remove(std::string_view tag) noexcept {
    const auto it = std::find(tags_.begin(), tags_.end(), tag);
    if (it == tags_.end())
        return false;
    tags_.erase(it);
    return true;
}

void components::LifetimeComponent::on_update(Seconds dt) {
    if (remaining < 0.0f)
        return;
    remaining -= std::max(dt, 0.0f);
    if (destroyWhenExpired && remaining <= 0.0f)
        game_object().destroy();
}

namespace {
// Attachment ids increase monotonically. Normal dispatch walks the vector once.
// Only re-entrant removal of the current or an earlier component needs a search.
template <class Fn>
void visit_attached(const std::vector<std::unique_ptr<Component>> &items, Fn visit) {
    if (items.empty())
        return;
    const auto last = items.back()->id();
    for (std::size_t i = 0; i < items.size();) {
        const auto id = items[i]->id();
        if (id > last || !visit(*items[i]))
            break;
        if (i < items.size() && items[i]->id() == id) {
            ++i;
        } else {
            auto next = std::upper_bound(items.begin(), items.end(), id,
                [](ComponentId key, const auto &item) { return key < item->id(); });
            i = static_cast<std::size_t>(next - items.begin());
        }
    }
}
} // namespace

void GameObject::refresh_active_state(bool parentActive) noexcept {
    const bool next = parentActive && activeSelf_ && !destroyRequested_;
    if (next != activeInHierarchy_) {
        activeInHierarchy_ = next;
        if (!destroyRequested_)
            state_ = next ? LifecycleState::Alive : LifecycleState::Inactive;
        visit_attached(components_, [&](Component &component) {
            component.notify_active_state(next);
            return next == activeInHierarchy_;
        });
    }
    for (auto &child : children_)
        child->refresh_active_state(activeInHierarchy_);
}

void GameObject::set_name(std::string name) {
    if (name_ == name)
        return;
    name_ = std::move(name);
    ++world_->hierarchyRevision_;
}

void GameObject::set_active(bool active) noexcept {
    if (activeSelf_ == active)
        return;
    activeSelf_ = active;
    ++world_->hierarchyRevision_;
    refresh_active_state(parent_ ? parent_->activeInHierarchy_ : true);
    if (active && (world_->updating_ || world_->ecs_object_count() > 0u))
        world_->queue_transform_update(*this);
}

void GameObject::notify_transform_changed() noexcept {
    if (!world_)
        return;
    // Publish immediately so a kernel can read or further edit the authored
    // pose before the next hierarchy refresh.
    if (ecsEntity_ && transform_) {
        if (auto *pose = world_->ecs().try_get<ecs::LocalTransform>(ecsEntity_)) {
            *pose = transform_->local;
            transform_->mark_dirty();
        }
    }
    // Regular objects are covered by the recursive walk until the world gains
    // its first ECS-stored object; after that everything goes through the dirty
    // list so mixed hierarchies stay consistent.
    if (world_->updating_ || ecsEntity_ || world_->ecs_object_count() > 0u)
        world_->queue_transform_update(*this);
}

void GameObject::update_world_transform() noexcept {
    const auto *parentTransform = parent_ ? parent_->transform_ : nullptr;
    const auto parentWorld =
        parentTransform ? parentTransform->world_matrix() : math::Mat4::Identity();
    if (transform_)
        transform_->update_world(parentWorld);
}

void GameObject::update_hierarchy_depth(std::uint32_t depth) noexcept {
    hierarchyDepth_ = depth;
    for (auto &child : children_)
        if (child)
            child->update_hierarchy_depth(depth + 1u);
}

void GameObject::update_transform_recursive() noexcept {
    if (!activeInHierarchy_ || destroyRequested_)
        return;
    update_world_transform();
    const auto childCount = children_.size();
    for (std::size_t index = 0; index < childCount && index < children_.size(); ++index)
        if (auto *child = children_[index].get())
            child->update_transform_recursive();
}

void GameObject::update_regular_components(Seconds dt) {
    if (!activeInHierarchy_ || destroyRequested_)
        return;
    // A bare ECS-stored object has only its authoring Transform, whose update
    // is a no-op.  Skip the per-object dispatch entirely; this is the common
    // case for render-only entities.
    if (components_.size() == 1u && components_[0].get() == transform_)
        return;
    // Storage may change inside on_update, moving this object to the later lane.
    if (lastComponentFrame_ == world_->updateCount_)
        return;
    lastComponentFrame_ = world_->updateCount_;
    visit_attached(components_, [&](Component &component) {
        if (component.enabled_ && component.state_ == LifecycleState::Alive)
            component.on_update(dt);
        return activeInHierarchy_ && !destroyRequested_;
    });
}

void GameObject::request_destroy_recursive() noexcept {
    if (destroyRequested_)
        return;
    destroyRequested_ = true;
    ++world_->hierarchyRevision_;
    state_ = LifecycleState::DestroyRequested;
    if (lifecycleCallbacks_.destroyRequested)
        lifecycleCallbacks_.destroyRequested(*this);
    for (auto &component : components_)
        if (component)
            component->notify_destroy_requested();
    for (auto &child : children_)
        child->request_destroy_recursive();
    refresh_active_state(parent_ ? parent_->activeInHierarchy_ : true);
}

void GameObject::destroy() noexcept {
    world_->destroy_object(*this);
}

GameObject &GameObject::create_child(std::string name, ObjectStorage storage) {
    return world_->create_object(std::move(name), this, storage);
}

void GameObject::set_parent(GameObject *parent) {
    if (parent == this || parent_ == parent || (parent && parent->world_ != world_))
        return;
    for (auto *ancestor = parent; ancestor; ancestor = ancestor->parent_) {
        if (ancestor == this)
            return;
    }
    world_->reparent_object(*this, parent);
}

void GameObject::dispose() noexcept {
    destroyRequested_ = true;
    if (activeInHierarchy_) {
        activeInHierarchy_ = false;
        for (auto &component : components_)
            if (component)
                component->notify_active_state(false);
    }
    for (auto &component : components_) {
        if (!component)
            continue;
        component->on_detach();
        component->notify_destroyed();
        world_->unregister_component(*component);
        component->owner_ = nullptr;
        if (transform_ == component.get())
            transform_ = nullptr;
    }
    componentLookup_.clear();
    components_.clear();
    state_ = LifecycleState::Destroyed;
    if (lifecycleCallbacks_.destroyed)
        lifecycleCallbacks_.destroyed(*this);
}

void GameObject::initialize() noexcept {
    state_ = activeInHierarchy_ ? LifecycleState::Alive : LifecycleState::Inactive;
    if (lifecycleCallbacks_.created)
        lifecycleCallbacks_.created(*this);
}

bool GameObject::attach_component(Component &component, std::string_view registeredTypeName) {
    component.owner_ = this;
    component.id_ = world_->nextComponentId_++;
    component.registeredName_ = registeredTypeName.empty() ? std::string(component.type_name())
                                                           : std::string(registeredTypeName);
    // Authoring Components are always owned by the GameObject.  The flag only
    // records that this object's runtime POD data lives in chunk storage.
    component.storage_ = storage_;
    if (typeid(component) == typeid(components::TransformComponent))
        transform_ = static_cast<components::TransformComponent *>(&component);
    world_->register_component(component, component.registeredName_);
    const auto id = component.id_;
    const auto index = components_.size() - 1;
    const auto attached = [&] {
        return (index < components_.size() && components_[index]->id() == id) ||
               world_->find_component(id) != nullptr;
    };
    component.on_attach();
    if (!attached())
        return false;
    component.notify_created();
    if (!attached())
        return false;
    if (activeInHierarchy_ && !destroyRequested_)
        component.notify_active_state(true);
    else if (!destroyRequested_)
        component.state_ = LifecycleState::Inactive;
    return attached();
}

bool GameObject::remove_component(ComponentId id) noexcept {
    auto *component = world_->find_component(id);
    return component && remove_component(*component);
}

bool GameObject::remove_component(Component &component) noexcept {
    if (destroyRequested_ || component.owner_ != this || transform_ == &component)
        return false;
    const auto it = std::find_if(components_.begin(), components_.end(),
                                 [&](const auto &item) { return item.get() == &component; });
    if (it == components_.end())
        return false;
    const auto group = componentLookup_.find(typeid(component));
    auto &instances = group->second;
    Component *previous = nullptr;
    for (auto *c = instances.first; c != &component; c = c->nextOfType_)
        previous = c;
    if (previous)
        previous->nextOfType_ = component.nextOfType_;
    else
        instances.first = component.nextOfType_;
    if (instances.last == &component)
        instances.last = previous;
    if (!instances.first)
        componentLookup_.erase(group);
    // Callbacks can attach or remove other instances and invalidate iterators.
    auto owning = std::move(*it);
    components_.erase(it);
    if (component.state_ == LifecycleState::Alive && component.enabled_)
        component.notify_active_state(false);
    component.on_detach();
    component.notify_destroyed();
    world_->unregister_component(component);
    component.owner_ = nullptr;
    component.state_ = LifecycleState::Destroyed;
    return true;
}

bool GameObject::set_storage(ObjectStorage storage) {
    return world_ && (storage_ == storage || world_->set_object_storage(*this, storage));
}

Component *GameObject::add_component(std::string_view registeredTypeName) {
    const auto it = world_->componentTypes_.find(std::string(registeredTypeName));
    return it != world_->componentTypes_.end() && it->second.createInObject
               ? it->second.createInObject(*this) : nullptr;
}

Component *GameObject::component_at(std::size_t index) noexcept {
    return index < components_.size() ? components_[index].get() : nullptr;
}
const Component *GameObject::component_at(std::size_t index) const noexcept {
    return index < components_.size() ? components_[index].get() : nullptr;
}
std::size_t GameObject::component_count() const noexcept {
    return components_.size();
}

std::vector<PropertyDescriptor> GameObject::properties() {
    PropertyBuilder builder;
    PropertyDescriptor name;
    name.name = "name";
    name.displayName = "Name";
    name.type = PropertyType::String;
    name.flags = PropertyFlags::Serialized;
    name.get = [this] { return PropertyValue{name_}; };
    name.set = [this](const PropertyValue &value) {
        const auto *text = std::get_if<std::string>(&value);
        if (!text)
            return false;
        name_ = *text;
        return true;
    };
    builder.add_read_only("id", PropertyType::UnsignedInteger,
                          [this] { return PropertyValue{static_cast<std::uint64_t>(id_)}; });
    builder.add_read_only("activeInHierarchy", PropertyType::Bool,
                          [this] { return PropertyValue{activeInHierarchy_}; });
    auto properties = builder.take();
    properties.insert(properties.begin(), std::move(name));
    return properties;
}

bool GameObject::set_property(std::string_view name, const PropertyValue &value) {
    for (auto &property : properties()) {
        if (property.name == name)
            return property.editable() && property.set(value);
    }
    return false;
}

Entity GameObject::enable_ecs() {
    return world_->enable_ecs(*this);
}
void GameObject::disable_ecs() noexcept {
    world_->disable_ecs(*this);
}

World::~World() {
    clear_ecs_systems();
    clear_objects();
}

void World::register_object(GameObject &object) noexcept {
    ++compositionRevision_;
    ++hierarchyRevision_;
    objectLookup_[object.id_] = &object;
    object.objectOrderIndex_ = objectOrder_.size();
    objectOrder_.push_back(&object);
    register_storage_object(object);
}

void World::unregister_object(GameObject &object) noexcept {
    ++compositionRevision_;
    ++hierarchyRevision_;
    objectLookup_.erase(object.id_);
    unregister_storage_object(object, object.storage_);
    const auto index = object.objectOrderIndex_;
    if (index >= objectOrder_.size() || objectOrder_[index] != &object)
        return;
    GameObject *moved = objectOrder_.back();
    objectOrder_[index] = moved;
    objectOrder_.pop_back();
    if (moved && moved != &object)
        moved->objectOrderIndex_ = index;
}

void World::register_storage_object(GameObject &object) noexcept {
    auto &order = object.storage_ == ObjectStorage::Ecs ? ecsObjectOrder_ : regularObjectOrder_;
    object.storageOrderIndex_ = order.size();
    order.push_back(&object);
}

void World::unregister_storage_object(GameObject &object, ObjectStorage storage) noexcept {
    auto &order = storage == ObjectStorage::Ecs ? ecsObjectOrder_ : regularObjectOrder_;
    const auto index = object.storageOrderIndex_;
    if (index >= order.size() || order[index] != &object)
        return;
    GameObject *moved = order.back();
    order[index] = moved;
    order.pop_back();
    if (moved && moved != &object)
        moved->storageOrderIndex_ = index;
}

void World::register_component(Component &component, std::string_view) noexcept {
    ++compositionRevision_;
    componentLookup_[component.id_] = &component;
    auto &group = componentsByType_[typeid(component)];
    component.typeIndex_ = group.size();
    group.push_back(&component);
}

void World::unregister_component(Component &component) noexcept {
    ++compositionRevision_;
    componentLookup_.erase(component.id_);
    auto &group = componentsByType_.at(typeid(component));
    auto *moved = group.back();
    group[component.typeIndex_] = moved;
    moved->typeIndex_ = component.typeIndex_;
    group.pop_back();
}

void World::release_tree(GameObject &object) noexcept {
    for (auto &child : object.children_)
        release_tree(*child);
    object.dispose();
    disable_ecs(object);
    unregister_object(object);
}

GameObject &World::create_object(std::string name) {
    return create_object(std::move(name), nullptr, ObjectStorage::Regular);
}

GameObject &World::create_object(std::string name, ObjectStorage storage) {
    return create_object(std::move(name), nullptr, storage);
}

GameObject &World::create_object(std::string name, GameObject *parent, ObjectStorage storage) {
    auto object = std::unique_ptr<GameObject>(
        new GameObject(*this, nextObjectId_++, std::move(name), storage));
    auto &result = *object;
    result.parent_ = parent;
    result.hierarchyDepth_ = parent ? parent->hierarchyDepth_ + 1u : 0u;
    if (parent) {
        result.objectOrderIndex_ = parent->children_.size();
        parent->children_.push_back(std::move(object));
    } else {
        result.objectOrderIndex_ = gameObjects_.size();
        gameObjects_.push_back(std::move(object));
    }
    register_object(result);
    result.refresh_active_state(parent ? parent->activeInHierarchy_ : true);
    result.initialize();
    if (updating_ || result.ecsEntity_ || ecsObjectCount_ > 0u)
        queue_transform_update(result);
    return result;
}

void World::reparent_object(GameObject &object, GameObject *parent) {
    std::unique_ptr<GameObject> ownership;
    if (object.parent_) {
        auto &siblings = object.parent_->children_;
        const auto it = std::find_if(siblings.begin(), siblings.end(),
                                     [&](const auto &item) { return item.get() == &object; });
        if (it == siblings.end())
            return;
        ownership = std::move(*it);
        siblings.erase(it);
    } else {
        const auto it = std::find_if(gameObjects_.begin(), gameObjects_.end(),
                                     [&](const auto &item) { return item.get() == &object; });
        if (it == gameObjects_.end())
            return;
        ownership = std::move(*it);
        gameObjects_.erase(it);
    }
    object.parent_ = parent;
    object.update_hierarchy_depth(parent ? parent->hierarchyDepth_ + 1u : 0u);
    if (parent)
        parent->children_.push_back(std::move(ownership));
    else
        gameObjects_.push_back(std::move(ownership));
    ++hierarchyRevision_;
    object.refresh_active_state(parent ? parent->activeInHierarchy_ : true);
    if (updating_ || ecsObjectCount_ > 0u)
        queue_transform_update(object);
}

bool World::set_object_storage(GameObject &object, ObjectStorage storage) {
    if (object.world_ != this)
        return false;
    if (object.storage_ == storage)
        return true;
    // Promoting creates an entity; demoting destroys it, which also destroys
    // whatever POD components were living in its chunks.
    if (storage == ObjectStorage::Ecs)
        return static_cast<bool>(enable_ecs(object));
    disable_ecs(object);
    return true;
}

std::size_t World::regular_object_count() const noexcept {
    return object_count() - ecs_object_count();
}

World::Statistics World::statistics() const noexcept {
    return {object_count(),    regular_object_count(),  ecs_object_count(),
            component_count(), registry_.alive_count(), registry_.pending_destroy_count(),
            updateCount_,      lastDeltaSeconds_};
}

void World::reserve(std::size_t objectCapacity) {
    objectLookup_.reserve(objectCapacity);
    objectOrder_.reserve(objectCapacity);
    regularObjectOrder_.reserve(objectCapacity);
    ecsObjectOrder_.reserve(objectCapacity);
    componentLookup_.reserve(objectCapacity * 2u);
    gameObjects_.reserve(objectCapacity);
    registry_.reserve(objectCapacity);
}

void World::optimize() {
    const auto objectCapacity = std::max(object_count() + std::size_t{16}, object_count() * 2u);
    reserve(objectCapacity);
    componentLookup_.reserve(std::max(component_count() + std::size_t{16}, component_count() * 2u));
    registry_.reserve(std::max(registry_.alive_count() + std::size_t{16}, registry_.capacity()));
}

GameObject *World::find_object(ObjectId id) noexcept {
    const auto it = objectLookup_.find(id);
    return it == objectLookup_.end() ? nullptr : it->second;
}

const GameObject *World::find_object(ObjectId id) const noexcept {
    const auto it = objectLookup_.find(id);
    return it == objectLookup_.end() ? nullptr : it->second;
}

GameObject *World::find_object(Entity entity) noexcept {
    if (entity.id == 0u || entity.id >= entityObjects_.size())
        return nullptr;
    if (!registry_.valid(entity))
        return nullptr;
    return entityObjects_[entity.id];
}

const GameObject *World::find_object(Entity entity) const noexcept {
    if (entity.id == 0u || entity.id >= entityObjects_.size())
        return nullptr;
    if (!registry_.valid(entity))
        return nullptr;
    return entityObjects_[entity.id];
}

void World::bind_entity_object(Entity entity, GameObject *object) noexcept {
    if (entity.id >= entityObjects_.size())
        entityObjects_.resize(static_cast<std::size_t>(entity.id) + 1u, nullptr);
    auto &slot = entityObjects_[entity.id];
    if (!slot)
        ++ecsObjectCount_;
    slot = object;
}

void World::unbind_entity_object(Entity entity) noexcept {
    if (entity.id >= entityObjects_.size())
        return;
    auto &slot = entityObjects_[entity.id];
    if (!slot)
        return;
    slot = nullptr;
    --ecsObjectCount_;
}

Component *World::find_component(ComponentId id) noexcept {
    const auto it = componentLookup_.find(id);
    return it == componentLookup_.end() ? nullptr : it->second;
}

const Component *World::find_component(ComponentId id) const noexcept {
    const auto it = componentLookup_.find(id);
    return it == componentLookup_.end() ? nullptr : it->second;
}

bool World::allows_multiple(std::string_view registeredName) const {
    const auto type = componentTypes_.find(std::string(registeredName));
    return type != componentTypes_.end() && type->second.allowMultiple;
}

std::vector<std::string> World::component_types() const {
    std::vector<std::string> result;
    result.reserve(componentTypes_.size());
    for (const auto &[name, descriptor] : componentTypes_) {
        (void)descriptor;
        result.push_back(name);
    }
    std::sort(result.begin(), result.end());
    return result;
}

Entity World::enable_ecs(GameObject &object) {
    if (object.world_ != this || object.destroyRequested_)
        return {};
    const bool registered = [&] {
        const auto it = objectLookup_.find(object.id_);
        return it != objectLookup_.end() && it->second == &object;
    }();
    const auto oldStorage = object.storage_;
    if (registered && oldStorage != ObjectStorage::Ecs)
        unregister_storage_object(object, oldStorage);
    if (!object.ecsEntity_) {
        const bool firstEcsObject = ecsObjectCount_ == 0u;
        if (!transformArchetype_)
            transformArchetype_ = &registry_.store().archetype<ecs::LocalTransform, ecs::LocalToWorld>();
        object.ecsEntity_ = registry_.create(*transformArchetype_);
        bind_entity_object(object.ecsEntity_, &object);
        if (object.transform_) {
            registry_.get<ecs::LocalTransform>(object.ecsEntity_) = object.transform_->local;
            registry_.get<ecs::LocalToWorld>(object.ecsEntity_).matrix = object.transform_->world_matrix();
        }
        if (firstEcsObject) {
            // Switching to the dirty-list pipeline: seed it with the existing
            // authoring roots so their matrices are not stale on the first frame.
            for (auto &root : gameObjects_)
                if (root)
                    queue_transform_update(*root);
        }
    }
    object.storage_ = ObjectStorage::Ecs;
    for (auto &component : object.components_)
        component->storage_ = object.storage_;
    if (registered && oldStorage != ObjectStorage::Ecs) {
        ++compositionRevision_;
        register_storage_object(object);
    }
    queue_transform_update(object);
    return object.ecsEntity_;
}

void World::disable_ecs(GameObject &object) noexcept {
    if (object.world_ != this || !object.ecsEntity_)
        return;
    const auto entity = object.ecsEntity_;
    const bool registered = [&] {
        const auto it = objectLookup_.find(object.id_);
        return it != objectLookup_.end() && it->second == &object;
    }();
    if (registered && object.storage_ == ObjectStorage::Ecs)
        unregister_storage_object(object, ObjectStorage::Ecs);
    if (!object.destroyRequested_ && object.transform_) {
        // Preserve a native edit even if demotion precedes the next refresh.
        const auto *pose = std::as_const(registry_).try_get<ecs::LocalTransform>(entity);
        if (pose && valid_local(*pose) && object.transform_->import_local(*pose))
            queue_transform_update(object);
    }
    // Unbind first so the destroy observer does not see this object.
    unbind_entity_object(entity);
    object.ecsEntity_ = {};
    object.storage_ = ObjectStorage::Regular;
    for (auto &component : object.components_)
        component->storage_ = object.storage_;
    registry_.destroy(entity);
    // Objects that remain alive need to re-enter the regular lane.  During
    // destruction release_tree() calls this function and unregisters the
    // object immediately afterwards, so it must not be reinserted there.
    if (registered && !object.destroyRequested_) {
        ++compositionRevision_;
        register_storage_object(object);
    }
}

void World::on_ecs_entity_destroyed(Entity entity) noexcept {
    if (entity.id >= entityObjects_.size())
        return;
    auto *object = entityObjects_[entity.id];
    if (!object)
        return;
    // The chunk data is already gone (or about to be): drop the binding and let
    // the authoring object follow its runtime handle.
    unbind_entity_object(entity);
    object->ecsEntity_ = {};
    object->storage_ = ObjectStorage::Regular;
    for (auto &component : object->components_)
        component->storage_ = object->storage_;
    unregister_storage_object(*object, ObjectStorage::Ecs);
    object->request_destroy_recursive();
    if (!updating_)
        collect_destroyed();
}

void World::destroy_object(GameObject &object) noexcept {
    if (object.world_ != this)
        return;
    object.request_destroy_recursive();
    if (!updating_)
        collect_destroyed();
}

void World::remove_destroyed(GameObject &object) noexcept {
    for (auto it = object.children_.begin(); it != object.children_.end();) {
        auto &child = **it;
        if (child.destroyRequested_) {
            release_tree(child);
            it = object.children_.erase(it);
        } else {
            remove_destroyed(child);
            ++it;
        }
    }
}

void World::clear_objects() noexcept {
    for (auto &root : gameObjects_) {
        auto &object = *root;
        object.request_destroy_recursive();
        release_tree(object);
    }
    gameObjects_.clear();
    pendingTransformUpdates_.clear();
    objectOrder_.clear();
    regularObjectOrder_.clear();
    ecsObjectOrder_.clear();
    registry_.clear();
    entityObjects_.clear();
    ecsObjectCount_ = 0;
}

void World::collect_destroyed() noexcept {
    for (auto it = gameObjects_.begin(); it != gameObjects_.end();) {
        auto &object = **it;
        if (object.destroyRequested_) {
            release_tree(object);
            it = gameObjects_.erase(it);
        } else {
            remove_destroyed(object);
            ++it;
        }
    }
}

void World::add_system(std::function<void(World &, Seconds)> system) {
    if (system)
        systems_.push_back(std::move(system));
}

void World::add_ecs_system(std::unique_ptr<EcsSystem> system) {
    if (!system)
        return;
    auto *added = system.get();
    ecsSystems_.push_back(std::move(system));
    std::stable_sort(
        ecsSystems_.begin(), ecsSystems_.end(),
        [](const auto &left, const auto &right) { return left->order() < right->order(); });
    added->attach(*this);
}

void World::clear_ecs_systems() noexcept {
    for (auto &system : ecsSystems_)
        if (system)
            system->dispose();
    ecsSystems_.clear();
}

void World::update_transform_pipeline() noexcept {
    // Pure authoring worlds keep the recursive walk: it touches only the
    // objects that need a rebuild and needs no level storage.
    if (ecsObjectCount_ == 0u) {
        import_local_transforms(); // native entities without a GameObject
        if (!jobSystem_ || gameObjects_.size() < 256u) {
            for (std::size_t index = 0; index < gameObjects_.size(); ++index)
                if (gameObjects_[index])
                    gameObjects_[index]->update_transform_recursive();
            return;
        }
        jobSystem_->parallel_for(gameObjects_.size(), 8u, [this](std::size_t index) {
            if (index < gameObjects_.size()) {
                if (auto *object = gameObjects_[index].get())
                    object->update_transform_recursive();
            }
        });
        return;
    }

    flush_transform_edits();
}

bool World::import_local_transforms() noexcept {
    auto &store = registry_.store();
    if (!store.alive_count() || localTransformVersion_ == store.change_version())
        return false;

    bool queued = false;
    const auto sync = [&](ecs::Chunk &chunk, const ecs::LocalTransform *poses,
                          const ecs::LocalToWorld *worlds) {
        const auto *entities = chunk.entities();
        ecs::LocalToWorld *output = nullptr;
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const auto entity = entities[i];
            auto *object = entity.id < entityObjects_.size() ? entityObjects_[entity.id] : nullptr;
            const auto &pose = poses[i];
            if (object && object->ecsEntity_ == entity) {
                auto *transform = object->transform_;
                if (!transform || object->destroyRequested_)
                    continue;
                if (!valid_local(pose)) {
                    chunk.data<ecs::LocalTransform>()[i] = transform->evaluatedLocal_;
                    continue;
                }
                if (transform->import_local(pose)) {
                    mark_transform_subtree(*object);
                    queued = true;
                }
                continue;
            }
            // A native entity has no authoring hierarchy, so its local pose
            // maps directly to world space.
            if (!valid_local(pose))
                chunk.data<ecs::LocalTransform>()[i] = ecs::LocalTransform{};
            const auto matrix = math::TransformMatrix(pose);
            if (!std::equal(matrix.m, matrix.m + 16, worlds[i].matrix.m)) {
                if (!output)
                    output = chunk.data<ecs::LocalToWorld>();
                output[i].matrix = matrix;
            }
        }
    };
    auto &query = store.query<ecs::LocalTransform, ecs::LocalToWorld>();
    query.each_chunk<const ecs::LocalTransform, const ecs::LocalToWorld>(
        ecs::changed<ecs::LocalTransform>(localTransformVersion_), sync);
    localTransformVersion_ = store.change_version();
    return queued;
}

void World::flush_transform_edits() noexcept {
    // Clear the queue flags before walking subtrees. A parent and any
    // number of its descendants may have been edited in the same frame.
    for (const auto id : pendingTransformUpdates_)
        if (auto *object = find_object(id))
            object->transformQueued_ = false;
    if (!import_local_transforms() && pendingTransformUpdates_.empty())
        return;
    for (const auto id : pendingTransformUpdates_)
        if (auto *object = find_object(id))
            mark_transform_subtree(*object);
    pendingTransformUpdates_.clear();

    update_level_transforms();
}

void World::queue_transform_update(GameObject &object) noexcept {
    if (object.transformQueued_)
        return;
    object.transformQueued_ = true;
    pendingTransformUpdates_.push_back(object.id_);
}

void World::mark_transform_subtree(GameObject &object) noexcept {
    if (object.transformQueued_ || !object.activeInHierarchy_ || object.destroyRequested_)
        return;
    object.transformQueued_ = true;
    const auto depth = object.hierarchyDepth_;
    if (dirtyTransformLevels_.size() <= depth)
        dirtyTransformLevels_.resize(static_cast<std::size_t>(depth) + 1u);
    dirtyTransformLevels_[depth].push_back(&object);
    for (auto &child : object.children_)
        if (child)
            mark_transform_subtree(*child);
}

void World::update_level_transforms() noexcept {
    auto &store = registry_.store();

    // One kernel per object; a level only reads matrices produced by earlier
    // levels, so a level can be split over worker threads.
    const auto kernel = [&store](GameObject &object) {
        if (!object.active_in_hierarchy() || object.destroy_requested())
            return;
        auto *transform = object.transform_component();
        if (!transform)
            return;

        if (object.storage() != ObjectStorage::Ecs) {
            // Authoring path, unchanged: recompute only when the local or the
            // parent world matrix actually changed.
            object.update_world_transform();
            return;
        }

        math::Mat4 parentWorld = math::Mat4::Identity();
        if (const auto *parent = object.parent()) {
            if (parent->storage() == ObjectStorage::Ecs) {
                if (const auto *parentMatrix =
                        std::as_const(store).try_get<ecs::LocalToWorld>(parent->ecs_entity()))
                    parentWorld = parentMatrix->matrix;
            } else if (const auto *parentTransform = parent->transform_component()) {
                parentWorld = parentTransform->world_matrix();
            }
        }
        if (!transform->needs_world_update(parentWorld))
            return;
        const auto entity = object.ecs_entity();
        const math::Transform *pose = std::as_const(store).try_get<ecs::LocalTransform>(entity);
        // A legacy assignment to the public local field bypasses the setter.
        // Pick it up when this object is already scheduled for evaluation.
        const bool directEdit = !transform->dirty_ &&
                                !same_local(transform->local, transform->evaluatedLocal_);
        transform->evaluate_world(parentWorld, pose && !directEdit ? *pose : transform->local);
        // Validation, quaternion normalization or an initial direct authoring
        // edit may have adjusted the pose. Keep read-only rows unmarked.
        if (pose && !same_local(*pose, transform->local))
            store.get<ecs::LocalTransform>(entity) = transform->local;
        // The chunk copy is the runtime source for rendering.
        if (auto *localToWorld = store.try_get<ecs::LocalToWorld>(entity))
            localToWorld->matrix = transform->world_matrix();
    };

    for (auto &level : dirtyTransformLevels_) {
        if (level.empty())
            continue;
        if (jobSystem_ && level.size() >= 64u) {
            jobSystem_->parallel_for(
                level.size(), 32u, [&level, &kernel](std::size_t index) { kernel(*level[index]); });
        } else {
            for (auto *object : level)
                kernel(*object);
        }
        for (auto *object : level)
            object->transformQueued_ = false;
        level.clear();
    }
    localTransformVersion_ = store.change_version();
}

void World::update_regular_pipeline(Seconds dt) {
    // Flat traversal keeps this pipeline independent from the ECS storage
    // while retaining creation order across mixed object hierarchies.
    const auto objectCount = regularObjectOrder_.size();
    for (std::size_t index = 0; index < objectCount && index < regularObjectOrder_.size();) {
        auto *object = regularObjectOrder_[index];
        if (object)
            object->update_regular_components(dt);
        if (index < regularObjectOrder_.size() && regularObjectOrder_[index] == object)
            ++index;
    }
}

void World::update_ecs_pipeline(Seconds dt) {
    // ECS-backed authoring objects still own regular Components (Transform,
    // Lifetime, ...), so they are dispatched here; their runtime POD data is
    // consumed by EcsSystem chunk queries below, never through a Component.
    const auto objectCount = ecsObjectOrder_.size();
    for (std::size_t index = 0; index < objectCount && index < ecsObjectOrder_.size();) {
        auto *object = ecsObjectOrder_[index];
        if (object)
            object->update_regular_components(dt);
        if (index < ecsObjectOrder_.size() && ecsObjectOrder_[index] == object)
            ++index;
    }
}

void World::update(Seconds dt) {
    if (!std::isfinite(dt) || dt < 0.0f)
        dt = 0.0f;
    updating_ = true;
    for (std::size_t index = 0; index < legacyObjects_.size(); ++index)
        if (legacyObjects_[index])
            legacyObjects_[index]->update(dt);
    // Both object kinds see the same transform snapshot and frame boundary,
    // then run through independent hot paths.
    update_transform_pipeline();
    const auto composition = compositionRevision_;
    const auto population = objectOrder_.size();
    update_regular_pipeline(dt);
    update_ecs_pipeline(dt);
    // A callback can move another object to an already visited lane or
    // swap the tail into a previously visited slot. Only a structural edit
    // needs this catch-up walk. The frame stamp prevents duplicate ticks.
    if (composition != compositionRevision_) {
        for (std::size_t i = 0; i < population && i < objectOrder_.size(); ++i)
            objectOrder_[i]->update_regular_components(dt);
    }
    components::update_billboards(*this, dt);
    // Publish authored poses for this frame. Native ECS systems retain their
    // own refresh policy (e.g. deferred AnimationEcsSystem attachments).
    flush_transform_edits();
    const auto ecsSystemCount = ecsSystems_.size();
    for (std::size_t i = 0; i < ecsSystemCount && i < ecsSystems_.size(); ++i)
        if (ecsSystems_[i])
            ecsSystems_[i]->update(dt);
    chunkPipeline_.run(jobSystem_);
    // Native writes must reach same-frame consumers. Authoring-only edits
    // queued by a deferred animation system keep their explicit flush policy.
    // A queued object can also have a later native edit. Don't let its
    // deferred flag suppress the native subtree walk or its descendants.
    for (const auto id : pendingTransformUpdates_)
        if (auto *object = find_object(id))
            object->transformQueued_ = false;
    if (import_local_transforms())
        update_level_transforms();
    for (const auto id : pendingTransformUpdates_)
        if (auto *object = find_object(id))
            object->transformQueued_ = true;
    const auto systemCount = systems_.size();
    for (std::size_t index = 0; index < systemCount && index < systems_.size(); ++index)
        if (systems_[index])
            systems_[index](*this, dt);

    // A deferred registry destroy must pass through the GameObject lifetime
    // first, so authoring Components still receive detach/destroy callbacks
    // before the runtime handle is recycled.
    registry_.each_pending_destroy([this](Entity entity) {
        if (entity.id < entityObjects_.size()) {
            if (auto *object = entityObjects_[entity.id])
                object->request_destroy_recursive();
        }
    });
    updating_ = false;
    collect_destroyed();
    registry_.flush_destroyed();
    components::sync_render_components(*this);
    if (automaticOptimization_) {
        if (objectOrder_.capacity() < objectOrder_.size() + 16u)
            objectOrder_.reserve(objectOrder_.size() * 2u + 16u);
        if (componentLookup_.load_factor() > 0.75f)
            componentLookup_.reserve(componentLookup_.size() * 2u + 16u);
    }
    ++updateCount_;
    lastDeltaSeconds_ = dt;
}
} // namespace shinkou
