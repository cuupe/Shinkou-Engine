#pragma once
#include "shinkou/animation/Animation.h"

namespace shinkou::animation::detail {
// Internal fast paths. Bindings have already been validated by the caller.
math::Transform sample_bone(const Skeleton &skeleton, const AnimationClip &clip, std::size_t i,
                            float time, SampleCursor &cursor) noexcept;
void build_models(const Skeleton &skeleton, Pose &pose) noexcept;
} // namespace shinkou::animation::detail
