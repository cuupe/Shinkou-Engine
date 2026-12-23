#pragma once

#include "shinkou/animation/Animation.h"

namespace shinkou::animation {

// Bind once per pair of skeletons. Rebind after changing either rest pose or hierarchy.
// The map owns its corrections and can be shared by concurrent evaluations.
class RetargetMap {
    struct Binding {
        BoneIndex source{InvalidBone};
        BoneIndex parent{InvalidBone};
        math::Vec3 origin{};
        math::Quat parentFrame{};
        math::Quat postRotation{};
    };

    std::vector<Binding> bindings_;
    std::size_t sourceCount_{};
    float translationScale_{1};

  public:
    // Exact nonempty names. Ambiguous matches require an explicit map.
    bool bind_by_name(const Skeleton &source, const Skeleton &target, float translationScale = 1);
    // One source index per target bone. InvalidBone keeps the target at rest.
    // A failed bind leaves the previous mapping usable.
    bool bind(const Skeleton &source, const Skeleton &target,
              math::ConstArrayView<BoneIndex> sourceByTarget, float translationScale = 1);

    // Transfers local rotation and translation deltas in the parents' rest frames.
    // Scale stays at target rest. Use separate, pre-sized poses and discard output on failure.
    bool apply(const Pose &source, const Skeleton &target, Pose &output) const noexcept;
};

// Constraints take model-space points and require current pose.model matrices.
// They clamp weight to [0, 1] and refresh the hierarchy in place without allocating.
// The three joints must form a direct chain. The root requires uniform nonzero scale.
// Out-of-reach targets clamp to the nearest reachable distance in root-parent space.
bool solve_two_bone_ik(const Skeleton &skeleton, Pose &pose, BoneIndex root, BoneIndex middle,
                       BoneIndex tip, math::Vec3 target, math::Vec3 pole,
                       float weight = 1) noexcept;

// Shortest swing from the bone's local axis to the target, preserving the remaining twist.
bool aim_at(const Skeleton &skeleton, Pose &pose, BoneIndex bone, math::Vec3 localAxis,
            math::Vec3 target, float weight = 1) noexcept;

// CCD with a bounded ancestor chain. Limits are XYZ radians relative to bind pose.
// Failure denotes invalid input. An unreachable target returns the best pose found.
struct JointLimit {
    BoneIndex bone{InvalidBone};
    math::Vec3 minimum{}, maximum{};
};
struct IkResult {
    float error{};
    unsigned iterations{};
    bool reached{};
};
bool solve_chain_ik(const Skeleton &, Pose &, BoneIndex root, BoneIndex tip, math::Vec3 goal,
                    math::ConstArrayView<JointLimit> limits, IkResult &, unsigned iterations = 16,
                    float relativeTolerance = 1e-4f) noexcept;
} // namespace shinkou::animation
