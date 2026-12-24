#pragma once

#include "shinkou/physics/SimplePhysicsWorld.h"

namespace shinkou::physics {

// A local-space constraint island. Each body uses one centered primitive.
// Joints reference zero-based body slots and a common bind-space frame.
struct SpringJoint {
    std::size_t a{}, b{};
    math::Vec3 position{};
    math::Quat rotation{};
    math::Vec3 linearMin{}, linearMax{}, angularMin{}, angularMax{};
    math::Vec3 linearSpring{}, angularSpring{};
};

class SpringRig {
    struct Particle {
        BodyId id{};
        float linearDrag{}, angularDrag{}, weight{}, inertia{}, radius{}, length{}, bound{};
        math::Vec3 axis{}, segment{}, before{};
        math::Quat orientation{};
        CollisionFilter filter{};
        PhysicsMaterialDesc material{};
    };
    // Compile static per-axis limits and compliance once, outside the five
    // projection passes. A locked anchor never evaluates a spring.
    struct Limits {
        math::Vec3 low, high, divisor;
        enum class Mode { Locked, Range, Spring } mode;
        Limits(math::Vec3 lo, math::Vec3 hi, math::Vec3 spring, float inverseMass);
        math::Vec3 error(math::Vec3 value) const;
    };
    struct Constraint {
        std::size_t a{}, b{};
        Limits linear, angular;
        math::Vec3 armA{}, armB{};
        math::Quat frameA{}, frameB{};
    };
    SimplePhysicsWorld world_;
    std::vector<Particle> particles_;
    std::vector<Constraint> constraints_;
    std::vector<BodyState> states_;
    struct SweepEntry {
        std::size_t index;
        float lower;
        CollisionFilter filter;
    };
    std::vector<SweepEntry> sweep_;
    unsigned contacts_{};

    void project(const Constraint &joint);
    void collide();

  public:
    static constexpr float stepSeconds = 1.f / 60;
    explicit SpringRig(math::Vec3 gravity = {0,-9.81f,0});
    bool add_body(BodyDesc body);
    bool add_joint(const SpringJoint &joint);
    void teleport(std::size_t index, math::Vec3 position, math::Quat rotation);
    // Soft pose drive for secondary motion, applied during the next step.
    void drive(std::size_t index, math::Vec3 position, math::Quat rotation,
               float linearFrequency, float angularFrequency);
    void step();
    const BodyState &state(std::size_t index) const { return states_.at(index); }
    std::size_t joints() const noexcept { return constraints_.size(); }
    unsigned contacts() const noexcept { return contacts_; }
};

} // namespace shinkou::physics
