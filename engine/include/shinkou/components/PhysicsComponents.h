#pragma once

#include "shinkou/GameObject.h"
#include "shinkou/physics/PhysicsWorld.h"

namespace shinkou::components {

struct RigidBodySettings {
    bool dynamic{true};
    bool kinematic{false}; // A kinematic body follows the transform, overriding dynamic.
    bool startAwake{true};
    float mass{1.0f};
    float linearDamping{0.05f};
    float angularDamping{0.05f};
    math::Vec3 initialVelocity{};
    math::Vec3 initialAngularVelocity{};
    bool continuousCollision{false};
    bool valid() const noexcept;
};

struct ColliderSettings {
    math::Vec3 center{};
    std::uint32_t layer{1};
    std::uint32_t mask{0xffffffffu};
    bool simulationEnabled{true};
    bool queryEnabled{true};
    bool valid() const noexcept;
};

struct BoxColliderSettings : ColliderSettings {
    math::Vec3 halfExtents{.5f, .5f, .5f};
    bool valid() const noexcept;
};

struct SphereColliderSettings : ColliderSettings {
    float radius{.5f};
    bool valid() const noexcept;
};

struct CapsuleColliderSettings : ColliderSettings {
    float radius{.5f};
    float halfHeight{.5f};
    bool valid() const noexcept;
};

// Changes through reflection and gameplay use the same validation path. Only
// the settings are serialized. Runtime bodies belong to PhysicsSceneSystem.
template <class Settings> class PhysicsSettingsComponent : public Component {
    Settings settings_{};
    std::uint64_t revision_{1};

  public:
    const Settings &settings() const noexcept {
        return settings_;
    }
    bool configure(const Settings &next) noexcept {
        if (!next.valid())
            return false;
        settings_ = next;
        ++revision_;
        return true;
    }
    std::uint64_t revision() const noexcept {
        return revision_;
    }

  protected:
    template <class Owner, class T>
    void field(PropertyBuilder &builder, const char *name, T Owner::*member) {
        builder.add_custom(
            name, property_traits<T>::type,
            [this, member] { return make_property_value(settings_.*member); },
            [this, member](const PropertyValue &value) {
                if constexpr (std::is_same_v<T, std::uint32_t>) {
                    const auto *number = std::get_if<std::uint64_t>(&value);
                    if (!number || *number > std::numeric_limits<T>::max())
                        return false;
                } else if constexpr (std::is_same_v<T, float>) {
                    const auto *number = std::get_if<double>(&value);
                    if (!number || !std::isfinite(*number) ||
                        std::abs(*number) > std::numeric_limits<float>::max())
                        return false;
                }
                auto next = settings_;
                return assign_property_value(next.*member, value) && configure(next);
            });
    }
};

class RigidBodyComponent final : public PhysicsSettingsComponent<RigidBodySettings> {
  public:
    std::string_view type_name() const noexcept override {
        return "RigidBody";
    }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class PhysicsMaterialComponent final
    : public PhysicsSettingsComponent<physics::PhysicsMaterialDesc> {
  public:
    std::string_view type_name() const noexcept override {
        return "PhysicsMaterial";
    }

  protected:
    void define_properties(PropertyBuilder &) override;
};

template <class Settings> class ColliderComponent : public PhysicsSettingsComponent<Settings> {
  protected:
    void define_properties(PropertyBuilder &builder) override {
        this->field(builder, "center", &ColliderSettings::center);
        this->field(builder, "layer", &ColliderSettings::layer);
        this->field(builder, "mask", &ColliderSettings::mask);
        this->field(builder, "simulationEnabled", &ColliderSettings::simulationEnabled);
        this->field(builder, "queryEnabled", &ColliderSettings::queryEnabled);
    }
};

class BoxColliderComponent final : public ColliderComponent<BoxColliderSettings> {
  public:
    std::string_view type_name() const noexcept override {
        return "BoxCollider";
    }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class SphereColliderComponent final : public ColliderComponent<SphereColliderSettings> {
  public:
    std::string_view type_name() const noexcept override {
        return "SphereCollider";
    }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class CapsuleColliderComponent final : public ColliderComponent<CapsuleColliderSettings> {
  public:
    std::string_view type_name() const noexcept override {
        return "CapsuleCollider";
    }

  protected:
    void define_properties(PropertyBuilder &) override;
};

void register_physics_components(World &world);

// The host owns the backend and must outlive this bridge. At most one body
// per object, with enabled colliders in box / sphere / capsule order. An
// object with no RigidBody is static. A disabled RigidBody suspends its body.
class PhysicsSceneSystem final {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    explicit PhysicsSceneSystem(physics::IPhysicsWorld &backend);
    ~PhysicsSceneSystem();
    PhysicsSceneSystem(const PhysicsSceneSystem &) = delete;
    PhysicsSceneSystem &operator=(const PhysicsSceneSystem &) = delete;

    // Use prepare / backend.step / synchronize when the host owns the tick.
    // step() is the equivalent convenience function for standalone Worlds.
    void prepare(World &world);
    void synchronize(World &world);
    void step(World &world, Seconds dt);
    void clear();
    physics::BodyId body_id(const GameObject &object) const noexcept;
    std::size_t body_count() const noexcept;
};

} // namespace shinkou::components
