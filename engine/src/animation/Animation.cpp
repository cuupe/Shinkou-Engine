#include "AnimationInternal.h"
#include "PoseMatrix.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

namespace shinkou::animation {
namespace {

bool finite_value(float v) noexcept { return math::IsFinite(v); }
bool finite_value(math::Vec3 v) noexcept {
    return finite_value(v.x) && finite_value(v.y) && finite_value(v.z);
}
bool finite_value(math::Quat q) noexcept {
    return finite_value(q.x) && finite_value(q.y) && finite_value(q.z) && finite_value(q.w);
}
bool valid_rotation(math::Quat q) noexcept {
    const float length2 = math::LengthSquared(q);
    return finite_value(length2) && length2 > math::Epsilon * math::Epsilon;
}

bool equal_value(float a, float b) noexcept { return a == b; }
bool equal_value(math::Vec3 a, math::Vec3 b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}
bool equal_value(math::Quat a, math::Quat b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

template <class Key>
std::size_t compact(std::vector<Key> &keys, Interpolation mode) {
    const auto count = keys.size();
    if (mode == Interpolation::CubicSpline || count < 2)
        return 0;
    std::size_t write = 0;
    for (std::size_t start = 0; start < count;) {
        auto end = start + 1;
        while (end < count && equal_value(keys[start].value, keys[end].value))
            ++end;
        // A linear plateau needs both endpoints wherever an adjacent ramp meets it.
        if (start || end == count || mode == Interpolation::Step)
            keys[write++] = keys[start];
        if (mode == Interpolation::Linear && end < count && (!start || end > start + 1))
            keys[write++] = keys[end - 1];
        start = end;
    }
    if (write != count) {
        keys.resize(write);
        keys.shrink_to_fit();
    }
    return count - write;
}

template <class Key, class T>
bool valid_channel(const std::vector<Key> &keys, Interpolation mode,
                   const std::vector<Tangents<T>> &tangents, float duration) noexcept {
    if (mode != Interpolation::Step && mode != Interpolation::Linear &&
        mode != Interpolation::CubicSpline)
        return false;
    if (mode == Interpolation::CubicSpline) {
        if (tangents.size() != keys.size())
            return false;
        for (const auto &t : tangents)
            if (!finite_value(t.in) || !finite_value(t.out))
                return false;
    }
    float previous = -1;
    for (const auto &key : keys) {
        if (!(key.time >= 0 && key.time > previous && key.time <= duration) ||
            !finite_value(key.value))
            return false;
        if constexpr (std::is_same_v<T, math::Quat>)
            if (!valid_rotation(key.value))
                return false;
        previous = key.time;
    }
    return true;
}

template <class Key, class T>
T sample_key(const std::vector<Key> &keys, float time, std::size_t &cursor, T fallback,
             Interpolation mode, const std::vector<Tangents<T>> &tangents) noexcept {
    if (keys.empty())
        return fallback;
    if (time <= keys.front().time) {
        cursor = 0;
        return keys.front().value;
    }
    if (time >= keys.back().time) {
        cursor = keys.size() - 1;
        return keys.back().value;
    }
    // One neighbouring interval in either direction is the usual case. Never scan a long seek.
    if (cursor >= keys.size())
        cursor = 0;
    if (cursor && time < keys[cursor].time)
        --cursor;
    else if (cursor + 1 < keys.size() && time >= keys[cursor + 1].time)
        ++cursor;
    if (time < keys[cursor].time || cursor + 1 >= keys.size() || time >= keys[cursor + 1].time) {
        const auto upper = std::upper_bound(keys.begin(), keys.end(), time,
            [](float t, const Key &key) { return t < key.time; });
        if (upper == keys.begin() || upper == keys.end())
            return fallback;
        cursor = static_cast<std::size_t>(upper - keys.begin() - 1);
    }
    const auto &a = keys[cursor];
    const auto &b = keys[cursor + 1];
    if (mode == Interpolation::Step || time == a.time)
        return a.value;
    const float span = b.time - a.time;
    if (!(span > 0))
        return fallback;
    const float t = (time - a.time) / span;
    T result;
    if (mode == Interpolation::CubicSpline) {
        if (tangents.size() != keys.size())
            return fallback;
        // Component Hermite. Flipping quaternion signs here would invalidate authored derivatives.
        const float u = 1 - t;
        result = a.value * ((1 + 2 * t) * u * u) + b.value * ((1 + 2 * u) * t * t) +
                 tangents[cursor].out * (span * t * u * u) -
                 tangents[cursor + 1].in * (span * t * t * u);
    } else if constexpr (std::is_same_v<T, math::Quat>) {
        // For dense unit-key curves use the same small-angle branch as math::Slerp.
        // The destination is normalized once in sample_bone, including the endpoint cases.
        const float dot = math::Dot(a.value, b.value);
        constexpr float unitTolerance = 4 * std::numeric_limits<float>::epsilon();
        if (std::abs(dot) > 0.9995f &&
            std::abs(math::LengthSquared(a.value) - 1) <= unitTolerance &&
            std::abs(math::LengthSquared(b.value) - 1) <= unitTolerance)
            return a.value + ((dot < 0 ? -b.value : b.value) - a.value) * t;
        return math::Slerp(a.value, b.value, t);
    } else {
        result = a.value * (1 - t) + b.value * t;
    }
    return finite_value(result) ? result : fallback;
}

float normalized_time(float time, float duration) noexcept {
    return std::isnan(time) ? 0.0f : std::clamp(time, 0.0f, duration);
}

math::Transform bind(const Skeleton &skeleton, std::size_t i) noexcept {
    return skeleton.bindPose.empty() ? math::Transform{} : skeleton.bindPose[i];
}

} // namespace
namespace detail {

math::Transform sample_bone(const Skeleton &skeleton, const AnimationClip &clip, std::size_t i,
                            float time, SampleCursor &cursor) noexcept {
    const auto &track = clip.track(i);
    auto value = bind(skeleton, i);
    value.position = sample_key(track.positions, time, cursor.position, value.position,
                                track.positionInterpolation, track.positionTangents);
    if (!track.rotations.empty()) {
        const auto q = sample_key(track.rotations, time, cursor.rotation, value.rotation,
                                  track.rotationInterpolation, track.rotationTangents);
        value.rotation = valid_rotation(q) ? q * (1.0f / std::sqrt(math::LengthSquared(q)))
                                           : math::Normalize(value.rotation);
    }
    value.scale = sample_key(track.scales, time, cursor.scale, value.scale,
                             track.scaleInterpolation, track.scaleTangents);
    cursor.lastTime = time;
    return value;
}

// Direct TRS construction avoids two general matrix products per bone. Parent multiplication
// remains a matrix operation so rotated children of non-uniformly scaled parents retain shear.
void build_models(const Skeleton &skeleton, Pose &pose) noexcept {
    for (std::size_t i = 0; i < pose.local.size(); ++i) {
        const auto parent = skeleton.parents[i];
        pose.model[i] = pose_matrix(pose.local[i], parent < i ? &pose.model[parent] : nullptr);
    }
}

} // namespace detail

using detail::build_models;
using detail::sample_bone;

bool Skeleton::valid() const noexcept {
    const auto count = parents.size();
    if (count > InvalidBone || count != inverseBindMatrices.size() ||
        (!bindPose.empty() && bindPose.size() != count) || (!names.empty() && names.size() != count))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        if (parents[i] != InvalidBone && parents[i] >= i)
            return false;
        if (!bindPose.empty() && (!finite_value(bindPose[i].position) ||
            !valid_rotation(bindPose[i].rotation) || !finite_value(bindPose[i].scale)))
            return false;
        for (float v : inverseBindMatrices[i].m)
            if (!finite_value(v))
                return false;
    }
    return true;
}

BoneIndex Skeleton::find_bone(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < names.size() && i < InvalidBone; ++i)
        if (names[i] == name)
            return static_cast<BoneIndex>(i);
    return InvalidBone;
}

void Pose::resize(std::size_t boneCount) {
    local.resize(boneCount);
    model.resize(boneCount, math::Mat4::Identity());
}

void Pose::reset_to_bind_pose(const Skeleton &skeleton) {
    if (!skeleton.valid())
        return;
    resize(skeleton.bone_count());
    if (!skeleton.bindPose.empty())
        local = skeleton.bindPose;
    else
        std::fill(local.begin(), local.end(), math::Transform{});
    build_models(skeleton, *this);
}

bool Pose::compatible(const Skeleton &skeleton) const noexcept {
    return local.size() == skeleton.bone_count() && model.size() == local.size() && skeleton.valid();
}

bool update_model_matrices(const Skeleton &skeleton, Pose &pose) noexcept {
    if (!pose.compatible(skeleton))
        return false;
    build_models(skeleton, pose);
    return true;
}

bool AnimationClip::valid_for(const Skeleton &skeleton) const noexcept {
    if (tracks_.size() != skeleton.bone_count() || !skeleton.valid())
        return false;
    for (const auto &t : tracks_) {
        if (!valid_channel(t.positions, t.positionInterpolation, t.positionTangents, duration_) ||
            !valid_channel(t.rotations, t.rotationInterpolation, t.rotationTangents, duration_) ||
            !valid_channel(t.scales, t.scaleInterpolation, t.scaleTangents, duration_))
            return false;
    }
    for (const auto &curve : curves)
        if (!valid_channel(curve.keys, curve.interpolation, curve.tangents, duration_))
            return false;
    float previous = 0;
    for (const auto &event : events) {
        if (!(event.time >= previous && event.time <= duration_) || !finite_value(event.payload))
            return false;
        previous = event.time;
    }
    return true;
}

float AnimationClip::sample_curve(std::size_t index, float time, float fallback) const noexcept {
    if (index >= curves.size())
        return fallback;
    const auto &c = curves[index];
    std::size_t cursor = 0;
    return sample_key(c.keys, normalized_time(time, duration_), cursor, fallback,
                      c.interpolation, c.tangents);
}

std::size_t AnimationClip::compact_constant_keys() {
    std::size_t removed = 0;
    for (auto &t : tracks_) {
        removed += compact(t.positions, t.positionInterpolation);
        removed += compact(t.rotations, t.rotationInterpolation);
        removed += compact(t.scales, t.scaleInterpolation);
    }
    for (auto &curve : curves)
        removed += compact(curve.keys, curve.interpolation);
    return removed;
}

math::Transform AnimationClip::sample_local(const Skeleton &s, BoneIndex bone,
                                            float time) const noexcept {
    if (bone >= tracks_.size() || bone >= s.bone_count() || !std::isfinite(time))
        return {};
    SampleCursor cursor;
    return sample_bone(s, *this, bone, std::clamp(time, 0.f, duration_), cursor);
}

void AnimationClip::sample(const Skeleton &skeleton, float time, Pose &output,
                           std::vector<SampleCursor> &cursors) const noexcept {
    if (!valid_for(skeleton) || output.local.size() != tracks_.size() ||
        output.model.size() != tracks_.size() || cursors.size() != tracks_.size())
        return;
    const float sampleTime = normalized_time(time, duration_);
    for (std::size_t i = 0; i < tracks_.size(); ++i)
        output.local[i] = sample_bone(skeleton, *this, i, sampleTime, cursors[i]);
    build_models(skeleton, output);
}

void Animator::evaluate() noexcept {
    evaluate_tracks(nullptr, nullptr);
}

bool Animator::evaluate_tracks(const AnimationClip *page, const AnimationClip *outgoingPage) noexcept {
    if (!skeleton_ || !clip_)
        return false;
    const auto count = skeleton_->bone_count();
    if (pose_.local.size() != count || pose_.model.size() != count || cursors_.size() != count ||
        clip_->track_count() != count || (outgoing_ && outgoing_->track_count() != count) ||
        (page && page->track_count() != count) ||
        (outgoingPage && outgoingPage->track_count() != count) ||
        (transitioning() && (outgoing_ ? outgoingCursors_.size() : fadeSource_.size()) != count) ||
        (!skeleton_->bindPose.empty() && skeleton_->bindPose.size() != count))
        return false;

    const float alpha = transitioning() ? static_cast<float>(fadeElapsed_ / fadeDuration_) : 1;
    for (std::size_t i = 0; i < count; ++i) {
        const bool child = skeleton_->parents[i] != InvalidBone;
        const auto *current = child && page ? page : clip_;
        auto t = sample_bone(*skeleton_, *current, i, time(), cursors_[i]);
        if (transitioning()) {
            const auto *source = child && outgoingPage ? outgoingPage : outgoing_;
            const auto from = source ? sample_bone(*skeleton_, *source, i,
                outgoing_time(), outgoingCursors_[i]) : fadeSource_[i];
            t = math::Blend(from, t, alpha);
        }
        if (i == root_ && removeRoot_) {
            const auto rest = bind(*skeleton_, i);
            if (rootChannels_.x)
                t.position.x = rest.position.x;
            if (rootChannels_.y)
                t.position.y = rest.position.y;
            if (rootChannels_.z)
                t.position.z = rest.position.z;
            if (rootChannels_.rotation == RootRotation::Full)
                t.rotation = rest.rotation;
            else if (rootChannels_.rotation == RootRotation::Yaw) {
                const auto yaw = detail::yaw_component(t.rotation *
                    math::Conjugate(math::Normalize(rest.rotation)));
                t.rotation = math::Normalize(math::Conjugate(yaw) * t.rotation);
            }
        }
        pose_.local[i] = t;
    }
    build_models(*skeleton_, pose_);
    dirty_ = false;
    return true;
}

void blend(const Skeleton &skeleton, const Pose &a, const Pose &b, float weight,
           Pose &output) noexcept {
    if (!skeleton.valid() || !finite_value(weight) || a.local.size() != b.local.size() ||
        output.local.size() != a.local.size() || output.local.size() != skeleton.bone_count())
        return;
    const float alpha = math::Clamp01(weight);
    for (std::size_t i = 0; i < a.local.size(); ++i)
        output.local[i] = math::Blend(a.local[i], b.local[i], alpha);
    output.model.resize(output.local.size());
    build_models(skeleton, output);
}

bool subtree_mask(const Skeleton &skeleton, BoneIndex root, math::ArrayView<float> output) noexcept {
    if (!skeleton.valid() || root >= skeleton.bone_count() ||
        output.size() != skeleton.bone_count() || !output.data())
        return false;
    for (std::size_t i = 0; i < output.size(); ++i) {
        const auto parent = skeleton.parents[i];
        output[i] = i == root ? 1.0f : (parent == InvalidBone ? 0.0f : output[parent]);
    }
    return true;
}

bool blend_layers(const Skeleton &skeleton, const Pose &base, math::ConstArrayView<PoseLayer> layers,
                  Pose &output) noexcept {
    const auto count = skeleton.bone_count();
    if (!output.compatible(skeleton) || base.local.size() != count ||
        (!layers.empty() && !layers.data()))
        return false;
    for (const auto &layer : layers) {
        if (!layer.pose || layer.pose->local.size() != count || !finite_value(layer.weight) ||
            (layer.reference && layer.reference->local.size() != count) ||
            (layer.mode != LayerMode::Override && layer.mode != LayerMode::Additive) ||
            (!layer.mask.empty() && (!layer.mask.data() || layer.mask.size() != count)))
            return false;
        for (float weight : layer.mask)
            if (!finite_value(weight))
                return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        auto result = base.local[i];
        for (const auto &layer : layers) {
            const float w = math::Clamp01(layer.weight) *
                            (layer.mask.empty() ? 1.0f : math::Clamp01(layer.mask[i]));
            if (!w)
                continue;
            const auto &t = layer.pose->local[i];
            if (layer.mode == LayerMode::Override) {
                result = math::Blend(result, t, w);
            } else {
                const auto ref = layer.reference ? layer.reference->local[i] : bind(skeleton, i);
                const auto delta = math::Conjugate(math::Normalize(ref.rotation)) * t.rotation;
                result.position += (t.position - ref.position) * w;
                result.rotation = math::Normalize(result.rotation * math::Slerp({}, delta, w));
                result.scale += (t.scale - ref.scale) * w;
            }
        }
        output.local[i] = result;
    }
    build_models(skeleton, output);
    return true;
}

void build_skin_matrices(const Skeleton &skeleton, const Pose &pose,
                         std::vector<math::Mat4> &output) noexcept {
    if (!pose.compatible(skeleton))
        return;
    output.resize(skeleton.bone_count());
    for (std::size_t i = 0; i < skeleton.bone_count(); ++i)
        output[i] = pose.model[i] * skeleton.inverseBindMatrices[i];
}

} // namespace shinkou::animation
