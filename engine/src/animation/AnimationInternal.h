#pragma once
#include "shinkou/animation/Animation.h"

namespace shinkou::animation::detail {
// Internal fast paths. Bindings have already been validated by the caller.
math::Transform sample_bone(const Skeleton &skeleton, const AnimationClip &clip, std::size_t i,
                            float time, SampleCursor &cursor) noexcept;
// The caller validates the limb hierarchy and rebuilds model matrices after both legs.
bool plant_leg(const Skeleton &, Pose &, BoneIndex upper, BoneIndex knee, BoneIndex foot,
               math::Vec3 target, math::Vec3 forward) noexcept;
bool inverse_parent_basis(const Pose &, BoneIndex parent, math::Mat4 &inverse) noexcept;
void build_models(const Skeleton &skeleton, Pose &pose) noexcept;
} // namespace shinkou::animation::detail
