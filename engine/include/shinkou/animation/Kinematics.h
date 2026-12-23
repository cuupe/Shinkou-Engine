#pragma once
#include "shinkou/animation/AnimationRig.h"
namespace shinkou::animation {
// Model-space goals. Constraints are relative to the bind-pose local rotations.
// The chain is bounded to 128 segments. No local translation or scale is edited.
bool solve_fabrik_ik(const Skeleton &, Pose &, BoneIndex root, BoneIndex tip, math::Vec3 target,
                     math::ConstArrayView<JointLimit>, IkResult &, unsigned iterations = 24,
                     float relativeTolerance = 1.e-4f) noexcept;

struct IkGoal {
    BoneIndex root{InvalidBone}, tip{InvalidBone};
    math::Vec3 target{};
    float weight{1};
};
// Ordered alternating passes for intersecting chains. Each weight interpolates
// once from the input tip position. Results describe the final, shared pose.
// Scratch must be pre-sized and distinct. Failure leaves the input pose untouched.
bool solve_ik_goals(const Skeleton &, Pose &, Pose &scratch, math::ConstArrayView<IkGoal>,
                    math::ConstArrayView<JointLimit>, math::ArrayView<IkResult>,
                    unsigned passes = 4, float relativeTolerance = 1.e-4f) noexcept;
} // namespace shinkou::animation
