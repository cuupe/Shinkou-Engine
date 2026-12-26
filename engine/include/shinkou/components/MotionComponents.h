#pragma once

#include "shinkou/World.h"

namespace shinkou::components {

// Parent-space velocity, acceleration and local angular velocity (radians/s).
// For scripted movement without contacts. A dynamic body owns its pose instead.
struct Motion {
    math::Vec3 velocity{}, acceleration{}, angularVelocity{};
    float drag{}, maxSpeed{}; // zero disables the corresponding limit
};

class MotionComponent final : public Component {
  public:
    Motion motion;
    std::string_view type_name() const noexcept override { return "Motion"; }

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds) override;
};

// Scene documents rebind the world-local target. Uses the start-of-frame snapshot
// so following does not depend on object storage or iteration order.
class FollowComponent final : public Component {
    ObjectId target_{};

  public:
    math::Vec3 offset{}; // world space
    float halfLife{0.1f}; // zero snaps
    bool follow(const GameObject &);
    ObjectId target_id() const noexcept { return target_; }
    void clear() noexcept { target_ = 0; }
    std::string_view type_name() const noexcept override { return "Follow"; }

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds) override;
};

// Aim the local +Z axis in 3D or the local +X axis in the parent's XY plane.
// Like Follow, this reads targets from the start-of-frame world transforms.
class LookAtConstraintComponent final : public Component {
  public:
    enum class Mode : std::uint8_t { Spatial, PlanarXY };
    ObjectRef target{};
    Mode mode{Mode::Spatial};
    math::Vec3 up{0, 1, 0}; // world space
    float halfLife{}; // seconds, zero snaps
    std::string_view type_name() const noexcept override { return "LookAtConstraint"; }

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds) override;
};

// Native, hierarchy-free entities: add both MotionBody and ecs::LocalToWorld.
// Register MotionSystem once. GameObjects use MotionComponent and the normal
// transform hierarchy, even when they also have chunk data.
struct MotionBody {
    math::Transform pose{};
    Motion motion{};
};
class MotionSystem final : public EcsSystem {
  protected:
    void on_update(Seconds) override;
};

void register_motion_components(World &);
} // namespace shinkou::components
