#pragma once
#include "shinkou/animation/Animation.h"

namespace shinkou::animation {
struct JointLimit;
struct BlendWeights;
} // namespace shinkou::animation
namespace shinkou::animation::detail {
void dominant_first(BlendWeights &) noexcept;
math::Transform sample_mixture(const Skeleton &, const BlendWeights &, std::size_t bone,
                               float phase, SampleCursor *) noexcept;
math::Quat clamp_rotation(math::Quat rest, math::Quat q, const JointLimit &) noexcept;
// Fixed-rate samples with a final partial interval. Compare in the same precision
// as authored key times to avoid a spurious extra tick (e.g. 0.8f at 60 Hz).
inline std::size_t sample_intervals(float seconds, unsigned rate) noexcept {
    auto full = static_cast<std::size_t>(double(seconds) * rate);
    return full + (float(double(full) / rate) < seconds);
}
inline math::Transform mix_local(math::Transform base, const math::Transform &t,
                                 const math::Transform &ref, LayerMode mode, float w) noexcept {
    if (mode == LayerMode::Override)
        return math::Blend(base, t, w);
    const auto delta = math::Conjugate(math::Normalize(ref.rotation)) * t.rotation;
    base.position += (t.position - ref.position) * w;
    base.rotation = math::Normalize(base.rotation * math::Slerp({}, delta, w));
    base.scale += (t.scale - ref.scale) * w;
    return base;
}
// Internal fast paths. Bindings have already been validated by the caller.
math::Transform sample_bone(const Skeleton &skeleton, const AnimationClip &clip, std::size_t i,
                            float time, SampleCursor &cursor) noexcept;
// Y-axis twist in the root parent frame, relative to the bind orientation.
inline math::Quat yaw_component(math::Quat q) noexcept {
    math::Quat yaw{0, q.y, 0, q.w};
    return math::LengthSquared(yaw) > math::Epsilon * math::Epsilon ? math::Normalize(yaw)
                                                                    : math::Quat{};
}
// The caller validates the limb hierarchy and rebuilds model matrices after both legs.
bool plant_leg(const Skeleton &, Pose &, BoneIndex upper, BoneIndex knee, BoneIndex foot,
               math::Vec3 target, math::Vec3 forward) noexcept;
bool inverse_parent_basis(const Pose &, BoneIndex parent, math::Mat4 &inverse) noexcept;
void build_models(const Skeleton &skeleton, Pose &pose) noexcept;
} // namespace shinkou::animation::detail
