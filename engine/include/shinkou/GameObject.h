#pragma once

#include "shinkou/Math.h"
#include "shinkou/Types.h"
#include "shinkou/ecs/ComponentType.h"
#include <cassert>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace shinkou {
class GameObject;
class World;
class Component;

// Scene files persist these numbers. Append new types without renumbering.
enum class PropertyType {
    Unknown,
    Bool,
    Integer,
    UnsignedInteger,
    Number,
    String,
    Vec2,
    Vec3,
    Quaternion,
    Transform,
    Vec4,
    Color,
    Enum,
    ObjectRef,
    AssetRef,
    Array
};

struct Color {
    float r{1}, g{1}, b{1}, a{1};
    bool operator==(const Color &other) const noexcept {
        return r == other.r && g == other.g && b == other.b && a == other.a;
    }
};
struct EnumValue {
    std::int64_t value{};
    bool operator==(EnumValue other) const noexcept { return value == other.value; }
};
struct EnumOption {
    std::int64_t value{};
    std::string label;
};
// Runtime ids are relative to the owning World. The scene codec translates
// them to document-local indices. Zero always means no target.
struct ObjectRef {
    ObjectId id{};
    bool operator==(ObjectRef other) const noexcept { return id == other.id; }
};
struct AssetRef {
    std::string uri;
    bool operator==(const AssetRef &other) const noexcept { return uri == other.uri; }
};

template <class... Extra>
using PropertyVariant = std::variant<std::monostate, bool, std::int64_t, std::uint64_t, double,
                                     std::string, math::Vec2, math::Vec3, math::Quat,
                                     math::Transform, math::Vec4, Color, EnumValue, ObjectRef,
                                     AssetRef, Extra...>;
using PropertyElement = PropertyVariant<>;
inline constexpr std::size_t MaxPropertyArraySize = 100000;
struct PropertyArray {
    std::vector<PropertyElement> values;
};
using PropertyValue = PropertyVariant<PropertyArray>;
bool valid_property_value(const PropertyValue &) noexcept;
PropertyValue property_from_element(const PropertyElement &);
PropertyElement property_to_element(const PropertyValue &);

enum class PropertyFlags : std::uint32_t {
    None = 0,
    ReadOnly = 1u << 0u,
    Hidden = 1u << 1u,
    RuntimeOnly = 1u << 2u,
    Serialized = 1u << 3u
};

inline PropertyFlags operator|(PropertyFlags lhs, PropertyFlags rhs) noexcept {
    return static_cast<PropertyFlags>(static_cast<std::uint32_t>(lhs) |
                                      static_cast<std::uint32_t>(rhs));
}
inline bool has_flag(PropertyFlags value, PropertyFlags flag) noexcept {
    return (static_cast<std::uint32_t>(value) & static_cast<std::uint32_t>(flag)) != 0;
}

enum class PropertyPresentation { Default, EulerDegrees };
struct PropertyDescriptor {
    std::string name;
    std::string displayName;
    PropertyType type{PropertyType::Unknown};
    PropertyFlags flags{PropertyFlags::None};
    double minimum{0.0};
    double maximum{0.0};
    double step{0.0};
    std::function<PropertyValue()> get;
    std::function<bool(const PropertyValue &)> set;
    PropertyPresentation presentation{PropertyPresentation::Default};
    std::function<PropertyValue()> editorGet;
    std::function<bool(const PropertyValue &)> editorSet;
    std::vector<EnumOption> enumOptions;

    bool editable() const noexcept {
        return !has_flag(flags, PropertyFlags::ReadOnly) && static_cast<bool>(set);
    }
};

template <class T> struct property_traits {
    static constexpr PropertyType type = PropertyType::Unknown;
};
template <> struct property_traits<bool> {
    static constexpr PropertyType type = PropertyType::Bool;
};
template <> struct property_traits<std::int32_t> {
    static constexpr PropertyType type = PropertyType::Integer;
};
template <> struct property_traits<std::int64_t> {
    static constexpr PropertyType type = PropertyType::Integer;
};
template <> struct property_traits<std::uint32_t> {
    static constexpr PropertyType type = PropertyType::UnsignedInteger;
};
template <> struct property_traits<std::uint64_t> {
    static constexpr PropertyType type = PropertyType::UnsignedInteger;
};
template <> struct property_traits<float> {
    static constexpr PropertyType type = PropertyType::Number;
};
template <> struct property_traits<double> {
    static constexpr PropertyType type = PropertyType::Number;
};
template <> struct property_traits<std::string> {
    static constexpr PropertyType type = PropertyType::String;
};
template <> struct property_traits<math::Vec2> {
    static constexpr PropertyType type = PropertyType::Vec2;
};
template <> struct property_traits<math::Vec3> {
    static constexpr PropertyType type = PropertyType::Vec3;
};
template <> struct property_traits<math::Quat> {
    static constexpr PropertyType type = PropertyType::Quaternion;
};
template <> struct property_traits<math::Transform> {
    static constexpr PropertyType type = PropertyType::Transform;
};
template <> struct property_traits<math::Vec4> {
    static constexpr PropertyType type = PropertyType::Vec4;
};
template <> struct property_traits<Color> {
    static constexpr PropertyType type = PropertyType::Color;
};
template <> struct property_traits<EnumValue> {
    static constexpr PropertyType type = PropertyType::Enum;
};
template <> struct property_traits<ObjectRef> {
    static constexpr PropertyType type = PropertyType::ObjectRef;
};
template <> struct property_traits<AssetRef> {
    static constexpr PropertyType type = PropertyType::AssetRef;
};
template <> struct property_traits<PropertyArray> {
    static constexpr PropertyType type = PropertyType::Array;
};

template <class T> PropertyValue make_property_value(const T &value) {
    if constexpr (std::is_same_v<T, bool>)
        return value;
    else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>)
        return static_cast<std::int64_t>(value);
    else if constexpr (std::is_integral_v<T> && std::is_unsigned_v<T>)
        return static_cast<std::uint64_t>(value);
    else if constexpr (std::is_floating_point_v<T>)
        return static_cast<double>(value);
    else
        return value;
}

template <class T> bool assign_property_value(T &target, const PropertyValue &value) {
    if (!valid_property_value(value))
        return false;
    if constexpr (std::is_same_v<T, bool> || !std::is_arithmetic_v<T>) {
        if (const auto *exact = std::get_if<T>(&value)) {
            target = *exact;
            return true;
        }
    } else if constexpr (std::is_floating_point_v<T>) {
        if (const auto *number = std::get_if<double>(&value)) {
            if (std::abs(*number) > std::numeric_limits<T>::max())
                return false;
            target = static_cast<T>(*number);
            return true;
        }
    } else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
        if (const auto *number = std::get_if<std::int64_t>(&value)) {
            if (*number < std::numeric_limits<T>::lowest() || *number > std::numeric_limits<T>::max())
                return false;
            target = static_cast<T>(*number);
            return true;
        }
    } else if constexpr (std::is_integral_v<T> && std::is_unsigned_v<T>) {
        if (const auto *number = std::get_if<std::uint64_t>(&value)) {
            if (*number > std::numeric_limits<T>::max())
                return false;
            target = static_cast<T>(*number);
            return true;
        }
    }
    return false;
}

class PropertyBuilder {
    std::vector<PropertyDescriptor> properties_;

  public:
    // Also accepts legacy string values from pre-AssetRef documents.
    void add_asset(std::string name, std::string *uri,
                   PropertyFlags flags = PropertyFlags::Serialized);

    template <class T>
    void add_enum(std::string name, T *value, std::vector<EnumOption> options,
                  PropertyFlags flags = PropertyFlags::Serialized) {
        static_assert(std::is_enum_v<T>, "use an enum type for a choice property");
        if (!value || options.empty())
            return;
        add_custom(std::move(name), PropertyType::Enum,
                   [value] { return PropertyValue{EnumValue{static_cast<std::int64_t>(*value)}}; },
                   [value, options](const PropertyValue &v) {
                       std::int64_t n{};
                       if (const auto *item = std::get_if<EnumValue>(&v))
                           n = item->value;
                       else if (const auto *old = std::get_if<std::uint64_t>(&v);
                                old && *old <= INT64_MAX)
                           n = static_cast<std::int64_t>(*old);
                       else
                           return false;
                       for (const auto &option : options) {
                           if (option.value == n) {
                               const auto result = static_cast<T>(n);
                               if (static_cast<std::int64_t>(result) != n)
                                   return false;
                               *value = result;
                               return true;
                           }
                       }
                       return false;
                   }, flags);
        properties_.back().enumOptions = std::move(options);
    }

    // Homogeneous vectors convert all elements before committing the edit.
    template <class T>
    void add_list(std::string name, std::vector<T> *items,
                  PropertyFlags flags = PropertyFlags::Serialized) {
        static_assert(property_traits<T>::type != PropertyType::Unknown &&
                      property_traits<T>::type != PropertyType::Array);
        if (!items)
            return;
        add_custom(std::move(name), PropertyType::Array, [items] {
            PropertyArray data;
            data.values.reserve(items->size());
            for (const T &item : *items)
                data.values.push_back(property_to_element(make_property_value(item)));
            return PropertyValue{std::move(data)};
        }, [items](const PropertyValue &v) {
            const auto *array = std::get_if<PropertyArray>(&v);
            if (!array || array->values.size() > MaxPropertyArraySize)
                return false;
            std::vector<T> result;
            result.reserve(array->values.size());
            for (const auto &element : array->values) {
                T item{};
                if (!assign_property_value(item, property_from_element(element)))
                    return false;
                result.push_back(std::move(item));
            }
            *items = std::move(result);
            return true;
        }, flags);
    }

    template <class T>
    void add(std::string name, T *value, PropertyFlags flags = PropertyFlags::Serialized,
             double minimum = 0.0, double maximum = 0.0, double step = 0.0,
             std::string displayName = {}) {
        if (!value)
            return;
        PropertyDescriptor descriptor;
        descriptor.name = std::move(name);
        descriptor.displayName = displayName.empty() ? descriptor.name : std::move(displayName);
        descriptor.type = property_traits<T>::type;
        descriptor.flags = flags;
        descriptor.minimum = minimum;
        descriptor.maximum = maximum;
        descriptor.step = step;
        descriptor.get = [value] { return make_property_value(*value); };
        if (!has_flag(flags, PropertyFlags::ReadOnly)) {
            descriptor.set = [value, minimum, maximum](const PropertyValue &next) {
                if (maximum > minimum) {
                    double number = 0.0;
                    if (const auto *floating = std::get_if<double>(&next))
                        number = *floating;
                    else if (const auto *integer = std::get_if<std::int64_t>(&next))
                        number = static_cast<double>(*integer);
                    else if (const auto *unsignedInteger = std::get_if<std::uint64_t>(&next))
                        number = static_cast<double>(*unsignedInteger);
                    else
                        return false;
                    if (!std::isfinite(number) || number < minimum || number > maximum)
                        return false;
                }
                return assign_property_value(*value, next);
            };
        }
        properties_.push_back(std::move(descriptor));
    }

    void add_custom(std::string name, PropertyType type, std::function<PropertyValue()> getter,
                    std::function<bool(const PropertyValue &)> setter,
                    PropertyFlags flags = PropertyFlags::Serialized, double minimum = 0.0,
                    double maximum = 0.0, double step = 0.0, std::string displayName = {},
                    PropertyPresentation presentation = PropertyPresentation::Default,
                    std::function<PropertyValue()> editorGet = {},
                    std::function<bool(const PropertyValue &)> editorSet = {}) {
        PropertyDescriptor descriptor;
        descriptor.name = std::move(name);
        descriptor.displayName = displayName.empty() ? descriptor.name : std::move(displayName);
        descriptor.type = type;
        descriptor.flags = flags;
        descriptor.minimum = minimum;
        descriptor.maximum = maximum;
        descriptor.step = step;
        descriptor.get = std::move(getter);
        descriptor.set = has_flag(flags, PropertyFlags::ReadOnly) ? nullptr : std::move(setter);
        descriptor.presentation = presentation;
        descriptor.editorGet = std::move(editorGet);
        descriptor.editorSet = std::move(editorSet);
        properties_.push_back(std::move(descriptor));
    }

    void add_read_only(std::string name, PropertyType type, std::function<PropertyValue()> getter,
                       PropertyFlags flags = PropertyFlags::RuntimeOnly,
                       std::string displayName = {}) {
        PropertyDescriptor descriptor;
        descriptor.name = std::move(name);
        descriptor.displayName = displayName.empty() ? descriptor.name : std::move(displayName);
        descriptor.type = type;
        descriptor.flags = flags | PropertyFlags::ReadOnly;
        descriptor.get = std::move(getter);
        properties_.push_back(std::move(descriptor));
    }

    std::vector<PropertyDescriptor> take() {
        return std::move(properties_);
    }
};

struct GameObjectHandle {
    World *world{nullptr};
    ObjectId id{0};
    GameObject *get() const noexcept;
    bool valid() const noexcept;
    explicit operator bool() const noexcept {
        return valid();
    }
};

struct ComponentHandle {
    World *world{nullptr};
    ComponentId id{0};
    Component *get() const noexcept;
    bool valid() const noexcept;
    explicit operator bool() const noexcept {
        return valid();
    }
};

class Component {
    GameObject *owner_{nullptr};
    Component *nextOfType_{nullptr};
    ComponentId id_{0};
    std::size_t typeIndex_{0};
    std::string registeredName_;
    bool enabled_{true};
    LifecycleState state_{LifecycleState::Constructing};
    ObjectStorage storage_{ObjectStorage::Regular};

    friend class GameObject;
    friend class World;

    void notify_active_state(bool active) noexcept;

  public:
    // Opt in per concrete type. Existing engine and project components remain
    // unique unless their consumers explicitly support multiple instances.
    static constexpr bool allowMultiple = false;
    virtual ~Component() = default;

    GameObject &game_object() noexcept;
    const GameObject &game_object() const noexcept;
    GameObject *try_game_object() noexcept {
        return owner_;
    }
    const GameObject *try_game_object() const noexcept {
        return owner_;
    }

    bool enabled() const noexcept {
        return enabled_;
    }
    bool is_active_and_enabled() const noexcept;
    void set_enabled(bool enabled) noexcept;
    ComponentId id() const noexcept {
        return id_;
    }
    ComponentHandle handle() noexcept;
    LifecycleState lifecycle_state() const noexcept {
        return state_;
    }
    ObjectStorage storage() const noexcept {
        return storage_;
    }
    virtual std::string_view type_name() const noexcept {
        return "Component";
    }
    std::string_view registered_type_name() const noexcept {
        return registeredName_.empty() ? type_name() : std::string_view(registeredName_);
    }
    std::vector<PropertyDescriptor> properties();
    bool set_property(std::string_view name, const PropertyValue &value);

  protected:
    virtual void on_attach() {
    }
    virtual void on_create() {
    }
    virtual void on_detach() {
    }
    virtual void on_enable() {
    }
    virtual void on_disable() {
    }
    virtual void on_destroy_requested() {
    }
    virtual void on_destroy() {
    }
    virtual void on_update(Seconds) {
    }
    virtual void define_properties(PropertyBuilder &) {
    }

  private:
    void notify_created() noexcept;
    void notify_destroy_requested() noexcept;
    void notify_destroyed() noexcept;
};

namespace components {
class TransformComponent final : public Component {
    math::Mat4 worldMatrix_{math::Mat4::Identity()};
    math::Mat4 parentWorld_{math::Mat4::Identity()};
    math::Transform evaluatedLocal_{};
    mutable math::Quat editorRotation_{};
    mutable math::Vec3 editorEuler_{};
    // The identity pose and its matrices already agree on construction.
    bool dirty_{false};

    friend class ::shinkou::GameObject;
    friend class ::shinkou::World;
    bool import_local(const math::Transform &pose) noexcept;
    void evaluate_world(const math::Mat4 &parentWorld, const math::Transform &pose) noexcept;

  public:
    math::Transform local{};

    // Recomputes the world matrix when the local transform or the parent world
    // changed; used by both the hierarchy walk and the chunk transform
    // pipeline.
    void update_world(const math::Mat4 &parentWorld) noexcept;
    // Queues this object (and its subtree, at the next frame) for a transform
    // refresh.  Only ECS-backed hierarchies need it; regular worlds use the
    // recursive walk.
    void notify_transform_changed() noexcept;

    const math::Mat4 &world_matrix() const noexcept {
        return worldMatrix_;
    }
    std::string_view type_name() const noexcept override {
        return "Transform";
    }
    void mark_dirty() noexcept {
        dirty_ = true;
    }
    // True when the local transform or the parent world matrix changed since
    // the last evaluation.  The chunk transform pipeline uses this to skip
    // static objects without touching their matrices.
    bool needs_world_update(const math::Mat4 &parentWorld) const noexcept;
    // Written by the chunk transform pipeline (parallel, depth-ordered) so the
    // authoring view and the runtime LocalToWorld array never disagree.
    void set_world_matrix(const math::Mat4 &matrix) noexcept {
        worldMatrix_ = matrix;
        evaluatedLocal_ = local;
        dirty_ = false;
    }
    bool set_position(math::Vec3 position) noexcept;
    bool set_rotation(math::Quat rotation) noexcept;
    bool set_scale(math::Vec3 scale) noexcept;
    bool set_local_transform(const math::Transform &transform) noexcept;
    math::Vec3 euler_degrees() const noexcept;
    bool set_euler_degrees(math::Vec3 degrees) noexcept;

  protected:
    void define_properties(PropertyBuilder &builder) override {
        builder.add_custom(
            "position", PropertyType::Vec3, [this] { return PropertyValue{local.position}; },
            [this](const PropertyValue &value) {
                const auto *next = std::get_if<math::Vec3>(&value);
                if (!next)
                    return false;
                return set_position(*next);
            });
        builder.add_custom(
            "rotation", PropertyType::Quaternion, [this] { return PropertyValue{local.rotation}; },
            [this](const PropertyValue &value) {
                const auto *next = std::get_if<math::Quat>(&value);
                if (!next)
                    return false;
                return set_rotation(*next);
            },
            PropertyFlags::Serialized, 0, 0, 0, "Rotation", PropertyPresentation::EulerDegrees,
            [this] { return PropertyValue{euler_degrees()}; },
            [this](const PropertyValue &value) {
                const auto *angles = std::get_if<math::Vec3>(&value);
                return angles && set_euler_degrees(*angles);
            });
        builder.add_custom(
            "scale", PropertyType::Vec3, [this] { return PropertyValue{local.scale}; },
            [this](const PropertyValue &value) {
                const auto *next = std::get_if<math::Vec3>(&value);
                if (!next)
                    return false;
                return set_scale(*next);
            });
    }
};

class TagComponent final : public Component {
    std::vector<std::string> tags_;

  public:
    std::string_view type_name() const noexcept override {
        return "Tag";
    }
    bool has(std::string_view tag) const noexcept;
    void add(std::string tag);
    bool remove(std::string_view tag) noexcept;
    const std::vector<std::string> &tags() const noexcept {
        return tags_;
    }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class LifetimeComponent final : public Component {
  public:
    Seconds remaining{-1.0f};
    bool destroyWhenExpired{true};
    std::string_view type_name() const noexcept override {
        return "Lifetime";
    }

  protected:
    void define_properties(PropertyBuilder &builder) override {
        builder.add("remaining", &remaining, PropertyFlags::Serialized, -1.0, 3600.0, 0.01);
        builder.add("destroyWhenExpired", &destroyWhenExpired);
    }
    void on_update(Seconds dt) override;
};

// Scene-owned audio intent. Runtime AudioAssetId/AudioVoiceId handles are
// deliberately kept out of the component; AudioSceneSystem owns that session
// state and releases it when the object, clip or audio device disappears.
class AudioSourceComponent final : public Component {
  public:
    static constexpr bool allowMultiple = true;
    std::string clipPath{};
    std::uint64_t assetId{0};
    std::uint32_t bus{2}; // AudioBus::Sfx without coupling GameObject.h to the audio backend.
    bool playOnStart{false};
    bool loop{false};
    float volume{1.0f};
    float pitch{1.0f};
    bool spatialized{false};
    float minDistance{1.0f};
    float maxDistance{100.0f};
    float rolloff{1.0f};
    bool streaming{false};

    std::string_view type_name() const noexcept override {
        return "AudioSource";
    }

  protected:
    void define_properties(PropertyBuilder &builder) override {
        builder.add("clipPath", &clipPath);
        builder.add("assetId", &assetId, PropertyFlags::Serialized, 0.0, 0.0, 0.0, "Asset Id");
        builder.add("bus", &bus, PropertyFlags::Serialized, 0.0, 5.0, 1.0);
        builder.add("playOnStart", &playOnStart, PropertyFlags::Serialized, 0.0, 0.0, 0.0,
                    "Play On Start");
        builder.add("loop", &loop, PropertyFlags::Serialized);
        builder.add("volume", &volume, PropertyFlags::Serialized, 0.0, 1.0, 0.01);
        builder.add("pitch", &pitch, PropertyFlags::Serialized, 0.01, 8.0, 0.01);
        builder.add("spatialized", &spatialized, PropertyFlags::Serialized);
        builder.add("minDistance", &minDistance, PropertyFlags::Serialized, 0.01, 100000.0, 0.01,
                    "Min Distance");
        builder.add("maxDistance", &maxDistance, PropertyFlags::Serialized, 0.01, 100000.0, 0.01,
                    "Max Distance");
        builder.add("rolloff", &rolloff, PropertyFlags::Serialized, 0.0, 10.0, 0.01);
        builder.add("streaming", &streaming, PropertyFlags::Serialized);
    }
};
} // namespace components

class GameObject {
  public:
    struct LifecycleCallbacks {
        std::function<void(GameObject &)> created;
        std::function<void(GameObject &)> destroyRequested;
        std::function<void(GameObject &)> destroyed;
    };

  private:
    World *world_{nullptr};
    ObjectId id_{0};
    std::string name_;
    ObjectStorage storage_{ObjectStorage::Regular};
    GameObject *parent_{nullptr};
    bool activeSelf_{true};
    bool activeInHierarchy_{false};
    bool destroyRequested_{false};
    LifecycleState state_{LifecycleState::Constructing};
    LifecycleCallbacks lifecycleCallbacks_{};
    std::vector<std::unique_ptr<Component>> components_;
    // Authoring Components are always owned here.  Runtime POD data for this
    // object lives in the ECS chunk store and is reached through ecsEntity_,
    // never through a cached Component pointer.
    struct ComponentGroup {
        Component *first{}, *last{};
    };
    std::unordered_map<std::type_index, ComponentGroup> componentLookup_;
    std::vector<std::unique_ptr<GameObject>> children_;
    Entity ecsEntity_{};
    components::TransformComponent *transform_{nullptr};
    std::uint32_t hierarchyDepth_{0};
    // Set while the object sits in World's per-depth dirty transform list.
    bool transformQueued_{false};
    std::size_t objectOrderIndex_{0};
    std::size_t storageOrderIndex_{0};
    FrameIndex lastComponentFrame_{std::numeric_limits<FrameIndex>::max()};

    friend class World;
    friend class Component;

    GameObject(World &world, ObjectId id, std::string name, ObjectStorage storage);
    void refresh_active_state(bool parentActive) noexcept;
    // The hierarchy transform phase is shared by both update pipelines so a
    // mixed regular/ECS tree observes the same parent-to-child transforms.
    void update_transform_recursive() noexcept;
    // Component updates are deliberately split.  World dispatches these from
    // independent regular and ECS pipelines in the same frame.
    void update_regular_components(Seconds dt);
    void dispose() noexcept;
    void request_destroy_recursive() noexcept;
    void update_world_transform() noexcept;
    void update_hierarchy_depth(std::uint32_t depth) noexcept;
    bool attach_component(Component &component, std::string_view registeredTypeName);
    void initialize() noexcept;

    template <class T, class... Args>
    T *add_component_internal(std::string_view registeredTypeName, Args &&...args);

    template <class T> T *add_registered_component(std::string_view registeredTypeName);

  public:
    GameObject(const GameObject &) = delete;
    GameObject &operator=(const GameObject &) = delete;
    ~GameObject() = default;

    ObjectId id() const noexcept {
        return id_;
    }
    GameObjectHandle handle() noexcept {
        return {world_, id_};
    }
    std::string_view name() const noexcept {
        return name_;
    }
    void set_name(std::string name);
    ObjectStorage storage() const noexcept {
        return storage_;
    }
    bool set_storage(ObjectStorage storage);
    LifecycleState lifecycle_state() const noexcept {
        return state_;
    }
    void set_lifecycle_callbacks(LifecycleCallbacks callbacks) {
        lifecycleCallbacks_ = std::move(callbacks);
    }
    std::vector<PropertyDescriptor> properties();
    bool set_property(std::string_view name, const PropertyValue &value);

    World &world() noexcept {
        return *world_;
    }
    const World &world() const noexcept {
        return *world_;
    }
    // Cached pointer to the authoring transform; equivalent to
    // get_component<components::TransformComponent>() without the hash lookup.
    components::TransformComponent *transform_component() noexcept {
        return transform_;
    }
    const components::TransformComponent *transform_component() const noexcept {
        return transform_;
    }
    // Queues this object and its subtree for the next transform refresh.
    void notify_transform_changed() noexcept;
    GameObject *parent() noexcept {
        return parent_;
    }
    const GameObject *parent() const noexcept {
        return parent_;
    }
    std::uint32_t hierarchy_depth() const noexcept {
        return hierarchyDepth_;
    }
    bool active_self() const noexcept {
        return activeSelf_;
    }
    bool active_in_hierarchy() const noexcept {
        return activeInHierarchy_;
    }
    bool destroy_requested() const noexcept {
        return destroyRequested_;
    }
    void set_active(bool active) noexcept;
    void destroy() noexcept;
    Component *add_component(std::string_view registeredTypeName);
    Component *component_at(std::size_t index) noexcept;
    const Component *component_at(std::size_t index) const noexcept;
    std::size_t component_count() const noexcept;

    template <class Fn> void each_component(Fn &&fn) {
        for (auto &component : components_)
            if (component)
                fn(*component);
    }

    template <class Fn> void each_component(Fn &&fn) const {
        for (const auto &component : components_)
            if (component)
                fn(*component);
    }

    GameObject &create_child(std::string name = {}, ObjectStorage storage = ObjectStorage::Regular);
    void set_parent(GameObject *parent);
    const std::vector<std::unique_ptr<GameObject>> &children() const noexcept {
        return children_;
    }

    template <class T, class... Args> T *add_component(Args &&...args);

    template <class T, class... Args> T &get_or_add_component(Args &&...args) {
        if (auto *existing = get_component<T>())
            return *existing;
        auto *created = add_component<T>(std::forward<Args>(args)...);
        assert(created);
        return *created;
    }

    template <class T> T *get_component() noexcept {
        static_assert(std::is_base_of_v<Component, T>, "T must derive from shinkou::Component");
        const auto it = componentLookup_.find(std::type_index(typeid(T)));
        return it == componentLookup_.end() ? nullptr : static_cast<T *>(it->second.first);
    }

    template <class T> const T *get_component() const noexcept {
        static_assert(std::is_base_of_v<Component, T>, "T must derive from shinkou::Component");
        const auto it = componentLookup_.find(std::type_index(typeid(T)));
        return it == componentLookup_.end() ? nullptr : static_cast<const T *>(it->second.first);
    }

    template <class T> bool has_component() const noexcept {
        return get_component<T>() != nullptr;
    }

    // Attachment order, including disabled instances. No allocation during
    // traversal. Use handles for structural edits after the traversal.
    template <class T, class Fn> void each_component(Fn &&fn) {
        for (auto *c = get_component<T>(); c; c = static_cast<T *>(c->nextOfType_))
            fn(*c);
    }
    template <class T, class Fn> void each_component(Fn &&fn) const {
        for (const auto *c = get_component<T>(); c; c = static_cast<const T *>(c->nextOfType_))
            fn(*c);
    }
    template <class T> std::vector<T *> get_components() {
        std::vector<T *> result;
        each_component<T>([&](T &c) { result.push_back(&c); });
        return result;
    }
    template <class T> std::vector<const T *> get_components() const {
        std::vector<const T *> result;
        each_component<T>([&](const T &c) { result.push_back(&c); });
        return result;
    }
    bool remove_component(ComponentId id) noexcept;
    bool remove_component(Component &component) noexcept;
    template <class T> bool remove_component() noexcept {
        auto *first = get_component<T>();
        return first && remove_component(*first);
    }

    bool has_ecs_entity() const noexcept {
        return static_cast<bool>(ecsEntity_);
    }
    Entity ecs_entity() const noexcept {
        return ecsEntity_;
    }
    Entity enable_ecs();
    void disable_ecs() noexcept;

    template <class T, class... Args> ecs::ComponentAccess<T> &add_ecs_component(Args &&...args);

    template <class T> ecs::ComponentAccess<T> *get_ecs_component() noexcept;

    template <class T> const T *get_ecs_component() const noexcept;

    template <class T> void remove_ecs_component() noexcept;
};

inline bool Component::is_active_and_enabled() const noexcept {
    return enabled_ && owner_ && owner_->active_in_hierarchy() && !owner_->destroy_requested() &&
           state_ == LifecycleState::Alive;
}

} // namespace shinkou
