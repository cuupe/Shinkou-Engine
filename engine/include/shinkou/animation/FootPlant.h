#pragma once
#include "shinkou/animation/Avatar.h"

namespace shinkou::animation {
enum class FootContact { Detect, Plant, Release };
struct FootPlantSettings {
    // Height and speed thresholds are fractions of each source leg's length.
    float contactHeight{.035f}, contactSpeed{.20f}, fadeSeconds{.065f};
    float maxHipDrop{.08f};               // fraction of the shorter target leg
    float groundOffset{};                 // target model units above the bind-pose floor
    std::array<FootContact, 2> contact{}; // left, right
};
struct FootPlantState {
    struct Foot {
        math::Vec3 previous{}, anchor{};
        float weight{}, error{};
        bool planted{};
    };
    std::array<Foot, 2> feet{};
    float time{-1}, hipDrop{};
    void reset() noexcept {
        *this = {};
    }
};

// Immutable binding. Keep both rigs alive and use a separate state per actor.
// Source and target poses must be current, uncorrected poses in model space.
// A seek or gap longer than 250 ms starts a new contact interval.
class FootPlantSolver {
    struct Leg {
        BoneIndex sourceFoot{InvalidBone}, upper{InvalidBone}, knee{InvalidBone}, foot{InvalidBone};
        float sourceFloor{}, targetFloor{}, sourceLength{}, targetLength{};
    };
    std::array<Leg, 2> legs_{};
    const Skeleton *source_{}, *target_{};
    math::Vec3 sourceUp_{}, targetUp_{}, forward_{};
    BoneIndex hips_{InvalidBone};

  public:
    bool bind(const Skeleton &source, const Avatar &from, const Skeleton &target, const Avatar &to);
    bool apply(const Pose &source, Pose &target, float seconds, FootPlantState &state,
               const FootPlantSettings &settings = {}) const noexcept;
};
} // namespace shinkou::animation
