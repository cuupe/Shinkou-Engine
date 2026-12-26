#pragma once

#include "shinkou/physics/SimplePhysicsWorld.h"
#include <array>
#include <cstddef>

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
    // Static structure-of-arrays data for four disjoint joints. Keep native
    // vector types out of the header so every target has the same layout.
    using Lanes = std::array<float, 4>;
    struct alignas(16) PackedLimits {
        Lanes low[3], high[3], divisor[3];
    };
    struct LimitFlags {
        bool locked{}, compliant{};
    };
    struct alignas(16) Batch {
        struct Side {
            std::size_t index[4];
            Lanes weight, inertia, arm[3], frame[4];
        } a, b;
        PackedLimits linear, angular;
        // Keep both flags after the vectors so angular lanes stay aligned
        // without a separate padding gap between the two limit blocks.
        LimitFlags linearFlags, angularFlags;
    };
    static_assert(sizeof(Lanes) == 16 && sizeof(PackedLimits) == 9 * sizeof(Lanes));
    static_assert(offsetof(Batch::Side, weight) % 16 == 0 && sizeof(Batch::Side) % 16 == 0);
    static_assert(alignof(Batch) == 16 && offsetof(Batch, linear) % 16 == 0 &&
                  offsetof(Batch, angular) % 16 == 0);
    // Eight body indices, 36 vectors and one 16-byte tail on both 32- and 64-bit targets.
    static_assert(sizeof(Batch) == 8 * sizeof(std::size_t) + 37 * sizeof(Lanes));
    struct Work {
        std::size_t index;
        bool packed;
    };
    std::vector<Batch> batches_;
    std::vector<Work> schedule_;
    void prepare_batches();
    void project_batch(const Batch &);
    void project_joints();

    SimplePhysicsWorld world_;
    std::vector<Particle> particles_;
    std::vector<Constraint> constraints_;
    std::vector<BodyState> states_;
    // Two candidates per 64-byte line. Slots fit in the same range as
    // BodyId, while the sweep retains its own zero-based indexing.
    struct alignas(32) SweepEntry {
        std::uint32_t index;
        float lower;
        CollisionFilter filter;
        float bound;
        math::Vec3 center;
    };
    static_assert(sizeof(SweepEntry) == 32);
    std::vector<SweepEntry> sweep_;
    unsigned contacts_{};

    void project(const Constraint &joint);
    void collide();

  public:
    static constexpr float stepSeconds = 1.f / 60;
    explicit SpringRig(math::Vec3 gravity = {0,-9.81f,0});
    // A centered sphere, capsule, or box. Local rotation orients the capsule
    // (or the box's inscribed rod). Disabled shapes still integrate and solve joints.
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
