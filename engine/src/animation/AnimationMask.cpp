#include "AnimationBinary.h"
#include "shinkou/animation/AnimationLayers.h"
#include "shinkou/animation/AnimationStream.h"
#include <algorithm>
#include <sstream>

namespace shinkou::animation {
namespace {
using namespace detail::animation_stream;
constexpr std::uint32_t maskTag = 0x4b534d53, stackTag = 0x58494d53;
bool signature(const Skeleton &s, std::uint32_t &signature) {
    return s.bone_count() && s.valid() && rig_signature(s, signature);
}
void encode(Writer &w, const AvatarMask &m) {
    w.word(static_cast<std::uint32_t>(m.weights.size()));
    for (float f : m.weights)
        w.scalar(f);
}
bool decode(Reader &r, const Skeleton &s, AvatarMask &m) {
    auto count = r.word();
    if ((count && count != s.bone_count()) || !r.fits(count, 4))
        return false;
    m.weights.resize(count);
    for (auto &w : m.weights)
        w = r.scalar();
    return r.valid && m.valid_for(s);
}
} // namespace
bool AvatarMask::valid_for(const Skeleton &s) const noexcept {
    return (weights.empty() || weights.size() == s.bone_count()) &&
           std::all_of(weights.begin(), weights.end(), [](float w) { return w >= 0 && w <= 1; });
}
bool AvatarMask::paint(const Skeleton &s, BoneIndex id, float weight, bool descendants) {
    if (!s.valid() || !valid_for(s) || id >= s.bone_count() || !(weight >= 0 && weight <= 1))
        return false;
    if (weights.empty())
        weights.assign(s.bone_count(), 1.f);
    if (!descendants) {
        weights[id] = weight;
        return true;
    }
    std::vector<float> branch(s.bone_count());
    if (!subtree_mask(s, id, {branch.data(), branch.size()}))
        return false;
    for (size_t i = id; i < weights.size(); ++i)
        if (branch[i])
            weights[i] = weight;
    return true;
}
bool AvatarMask::select(const Skeleton &s, const Avatar &a, BodyRegion region) {
    if (!s.valid() || !s.bone_count())
        return false;
    if (region == BodyRegion::Full) {
        weights.clear();
        return true;
    }
    if (a.kind != AvatarKind::Humanoid)
        return false;
    auto branch = [&](std::string_view slot, std::string_view fallback = {}) {
        auto root = a.bone(slot);
        if (root == InvalidBone && !fallback.empty())
            root = a.bone(fallback);
        std::vector<float> result(s.bone_count());
        if (!subtree_mask(s, root, {result.data(), result.size()}))
            return false;
        weights = std::move(result);
        return true;
    };
    switch (region) {
    case BodyRegion::Upper:
        return branch("spine");
    case BodyRegion::Lower: {
        auto left = a.bone("leftUpperLeg"), right = a.bone("rightUpperLeg"), hips = a.bone("hips");
        if (left >= s.bone_count() || right >= s.bone_count() || hips >= s.bone_count())
            return false;
        AvatarMask next;
        next.weights.resize(s.bone_count());
        if (!next.paint(s, left, 1, true) || !next.paint(s, right, 1, true))
            return false;
        next.weights[hips] = 1;
        weights = std::move(next.weights);
        return true;
    }
    case BodyRegion::Head:
        return branch("neck", "head");
    case BodyRegion::LeftArm:
        return branch("leftShoulder", "leftUpperArm");
    case BodyRegion::RightArm:
        return branch("rightShoulder", "rightUpperArm");
    case BodyRegion::LeftLeg:
        return branch("leftUpperLeg");
    case BodyRegion::RightLeg:
        return branch("rightUpperLeg");
    case BodyRegion::LeftHand:
        return branch("leftHand");
    case BodyRegion::RightHand:
        return branch("rightHand");
    default:
        return false;
    }
}
bool write_mask(std::ostream &out, const Skeleton &s, const AvatarMask &m) {
    Writer w;
    std::uint32_t id;
    if (!signature(s, id) || !m.valid_for(s))
        return false;
    w.word(id);
    encode(w, m);
    return emit(out, maskTag, w);
}
bool read_mask(std::istream &in, const Skeleton &s, AvatarMask &m) {
    AvatarMask next;
    Reader r;
    std::uint32_t id;
    if (!signature(s, id) || !receive(in, maskTag, r) || r.word() != id || !decode(r, s, next) ||
        !r.done())
        return false;
    m = std::move(next);
    return true;
}
bool write_layers(std::ostream &out, const Skeleton &s, const std::vector<MotionLayer> &layers) {
    Writer w;
    std::uint32_t id;
    if (!signature(s, id) || layers.empty() || layers.size() > AnimationLayers::MaxLayers ||
        !AnimationLayers::compile(s, layers))
        return false;
    w.word(id);
    w.word(static_cast<std::uint32_t>(layers.size()));
    for (auto &l : layers) {
        if (!l.clip || l.space || l.envelope.size() > 65536)
            return false;
        w.word(static_cast<unsigned>(l.mode));
        w.word(static_cast<unsigned>(l.playback));
        w.word(l.enabled | (l.syncPhase << 1) | (l.firstFrame << 2) |
               (l.channels.translation << 3) | (l.channels.rotation << 4) |
               (l.channels.scale << 5));
        w.scalar(l.weight);
        w.scalar(l.speed);
        w.scalar(l.offset);
        encode(w, l.mask);
        w.word(static_cast<std::uint32_t>(l.envelope.size()));
        for (auto key : l.envelope) {
            w.scalar(key.time);
            w.scalar(key.value);
        }
        std::ostringstream clip(std::ios::binary);
        if (!w.valid || !bake_animation(clip, s, *l.clip, std::max(1.f, l.clip->duration())))
            return false;
        w.string(clip.str());
        if (!w.valid)
            return false;
    }
    return emit(out, stackTag, w);
}
bool read_layers(std::istream &in, const Skeleton &s, std::vector<MotionLayer> &out) {
    Reader r;
    std::uint32_t id;
    if (!signature(s, id) || !receive(in, stackTag, r) || r.word() != id)
        return false;
    auto count = r.word();
    if (!count || count > AnimationLayers::MaxLayers)
        return false;
    std::vector<MotionLayer> layers(count);
    for (auto &l : layers) {
        auto mode = r.word(), playback = r.word(), flags = r.word();
        if (mode > 1 || playback > 2 || flags > 63)
            return false;
        l.mode = LayerMode(mode);
        l.playback = PlaybackMode(playback);
        l.enabled = flags & 1;
        l.syncPhase = flags & 2;
        l.firstFrame = flags & 4;
        l.channels = {bool(flags & 8), bool(flags & 16), bool(flags & 32)};
        l.weight = r.scalar();
        l.speed = r.scalar();
        l.offset = r.scalar();
        if (!decode(r, s, l.mask))
            return false;
        auto keys = r.word();
        if (keys > 65536 || !r.fits(keys, 8))
            return false;
        l.envelope.resize(keys);
        for (auto &k : l.envelope)
            k = {r.scalar(), r.scalar()};
        std::istringstream bytes(r.string(), std::ios::binary);
        AnimationStream stream;
        auto clip = std::make_shared<AnimationClip>();
        if (!r.valid || !stream.open(bytes, s) || stream.profile() ||
            !stream.read_take(bytes, *clip))
            return false;
        l.clip = std::move(clip);
    }
    if (!r.done() || !AnimationLayers::compile(s, layers))
        return false;
    out = std::move(layers);
    return true;
}
} // namespace shinkou::animation
