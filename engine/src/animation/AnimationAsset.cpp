#include "shinkou/animation/AnimationAsset.h"
#include "AnimationInternal.h"
#include <cmath>
#include <unordered_set>

namespace shinkou::animation {
bool AvatarProfile::valid_for(const Skeleton &s) const {
    if (!s.valid() || !s.bone_count() || kind < AvatarKind::Automatic ||
        kind > AvatarKind::Generic || limits.size() > s.bone_count())
        return false;
    for (auto group : {&declarations, &overrides}) {
        if (group->size() > InvalidBone)
            return false;
        std::unordered_set<std::string_view> names;
        for (auto &[name, id] : *group)
            if (name.empty() || name.size() > 4096 || id >= s.bone_count() ||
                !names.insert(name).second)
                return false;
    }
    if (!reference.empty() && (reference.size() != s.bone_count() || kind == AvatarKind::Generic))
        return false;
    for (auto q : reference)
        if (!(std::abs(math::LengthSquared(q) - 1.f) < 1.e-3f))
            return false;
    std::unordered_set<BoneIndex> used;
    for (auto &l : limits) {
        if (l.bone >= s.bone_count() || !used.insert(l.bone).second)
            return false;
        for (int i = 0; i < 3; ++i)
            if (!(l.minimum[i] >= -math::Pi && l.maximum[i] <= math::Pi &&
                  l.minimum[i] <= l.maximum[i]))
                return false;
    }
    return true;
}
Avatar AvatarProfile::resolve(const Skeleton &s) const {
    if (!valid_for(s))
        return {};
    auto result = Avatar::detect(s, declarations, overrides, kind);
    result.limits = limits;
    result.reference = reference;
    return result;
}
bool AnimationAsset::valid() const {
    return profile.valid_for(skeleton) && clip.valid_for(skeleton);
}

bool AnimationSource::import(AnimationAsset &destination, unsigned rate) const {
    if (!skeleton || !clip || !profile.valid_for(*skeleton) || !clip->valid_for(*skeleton))
        return false;
    AnimationClip result;
    if (sample) {
        if (!capture_animation(*skeleton, *clip, sample, result, rate))
            return false;
    } else
        result = *clip;
    destination = {*skeleton, profile, std::move(result)};
    return true;
}

std::shared_ptr<const AnimationResource> AnimationResource::publish(AnimationAsset a) {
    if (!a.valid())
        return {};
    return std::shared_ptr<const AnimationResource>(new AnimationResource(std::move(a)));
}
std::shared_ptr<const AnimationResource> AnimationResource::load(std::istream &in) {
    AnimationAsset asset;
    if (!read_animation(in, asset))
        return {};
    return publish(std::move(asset));
}
void Animator::release() noexcept {
    // Drop every borrow before the last reference to its owner can go away.
    auto pose = std::move(pose_);
    auto cursors = std::move(cursors_);
    pose.local.clear();
    pose.model.clear();
    cursors.clear();
    *this = Animator{};
    pose_ = std::move(pose);
    cursors_ = std::move(cursors);
}
bool Animator::bind_resource(std::shared_ptr<const AnimationResource> resource) {
    if (!resource)
        return false;
    release();
    auto &asset = resource->asset();
    pose_.resize(asset.skeleton.bone_count());
    cursors_.resize(asset.skeleton.bone_count());
    resource_ = std::move(resource);
    skeleton_ = &asset.skeleton;
    clip_ = &asset.clip;
    evaluate();
    return true;
}

namespace {
template <class Key, class V> void append(std::vector<Key> &keys, float time, V value) {
    // Bound temporary storage for stationary tracks while preserving both ends of plateaus.
    if (keys.size() >= 2 && math::LengthSquared(keys.back().value - value) == 0 &&
        math::LengthSquared(keys[keys.size() - 2].value - value) == 0)
        keys.back().time = time;
    else
        keys.push_back({time, value});
}
} // namespace
bool capture_animation(const Skeleton &s, const AnimationClip &input,
                       const AvatarTransfer::PoseSampler &sample, AnimationClip &out,
                       unsigned rate) {
    if (!sample || !rate || rate > 240 || !s.bone_count() || !input.valid_for(s) ||
        input.duration() > 3600)
        return false;
    auto count = detail::sample_intervals(input.duration(), rate);
    if (count + 1 > 32000000 / s.bone_count())
        return false;
    AnimationClip next(s.bone_count());
    next.set_name(std::string(input.name()));
    next.set_duration(input.duration());
    next.events = input.events;
    next.curves = input.curves;
    for (std::size_t k = 0; k <= count; ++k) {
        const float time = k == count ? input.duration() : float(double(k) / rate);
        auto *p = sample(time);
        if (!p || !p->compatible(s))
            return false;
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < s.bone_count(); ++i) {
            auto &track = next.track(i);
            auto &local = p->local[i];
            auto q = local.rotation;
            if (!track.rotations.empty() && math::Dot(track.rotations.back().value, q) < 0)
                q = -q;
            append(track.rotations, time, q);
            append(track.positions, time, local.position);
            append(track.scales, time, local.scale);
            bytes += track.rotations.size() * sizeof(QuatKey) +
                     (track.positions.size() + track.scales.size()) * sizeof(Vec3Key);
        }
        if (bytes > (192u << 20))
            return false;
    }
    next.compact_constant_keys();
    if (!next.valid_for(s))
        return false;
    out = std::move(next);
    return true;
}
} // namespace shinkou::animation
