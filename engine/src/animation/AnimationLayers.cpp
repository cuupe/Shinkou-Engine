#include "shinkou/animation/AnimationLayers.h"
#include "AnimationBinary.h"
#include "AnimationInternal.h"
#include <algorithm>
#include <cmath>

namespace shinkou::animation {
namespace {
bool unit(float v) {
    return v >= 0 && v <= 1;
}
bool valid(const MotionLayer &l, const Skeleton &s) {
    if (bool(l.clip) == bool(l.space) || !l.mask.valid_for(s) || !unit(l.weight) ||
        !math::IsFinite(l.speed) || !math::IsFinite(l.offset) ||
        l.playback > PlaybackMode::PingPong || l.mode > LayerMode::Additive)
        return false;
    if (l.clip ? !l.clip->valid_for(s)
               : (!l.space->skeleton() || !matching_rig(*l.space->skeleton(), s) ||
                  !l.space->weights(l.parameter).count))
        return false;
    float previous = -1;
    for (auto &key : l.envelope) {
        if (!unit(key.time) || !unit(key.value) || key.time <= previous)
            return false;
        previous = key.time;
    }
    return true;
}
bool contributes(const MotionLayer &l) noexcept {
    return l.enabled &&
           (l.envelope.empty() || std::any_of(l.envelope.begin(), l.envelope.end(),
                                              [](auto &key) { return key.value > 0; }));
}
float envelope(const std::vector<FloatKey> &keys, float phase) noexcept {
    if (keys.empty())
        return 1;
    if (phase <= keys.front().time)
        return keys.front().value;
    if (phase >= keys.back().time)
        return keys.back().value;
    auto it = std::upper_bound(keys.begin(), keys.end(), phase,
                               [](float t, const FloatKey &k) { return t < k.time; });
    auto &a = *(it - 1);
    return math::Lerp(a.value, it->value, (phase - a.time) / (it->time - a.time));
}
float layer_time(const MotionLayer &l, double time, double phase,
                 const BlendWeights &blend) noexcept {
    if (!l.syncPhase) {
        double duration = 0;
        for (size_t i = 0; i < blend.count; ++i)
            duration += double(blend.samples[i].weight) * blend.samples[i].clip->duration();
        phase = duration > 0 ? time / duration : 0;
    }
    auto value = phase * l.speed + l.offset;
    if (l.playback == PlaybackMode::Once)
        return float(std::clamp(value, 0., 1.));
    auto period = l.playback == PlaybackMode::Loop ? 1. : 2.;
    value = std::fmod(value, period);
    if (value < 0)
        value += period;
    return float(value > 1 ? 2 - value : value);
}
LayerChannels animated(const MotionLayer &l, const BlendWeights &blend, std::size_t id) noexcept {
    LayerChannels use{false, false, false};
    for (size_t i = 0; i < blend.count; ++i) {
        auto &t = blend.samples[i].clip->track(id);
        use.translation |= l.channels.translation && !t.positions.empty();
        use.rotation |= l.channels.rotation && !t.rotations.empty();
        use.scale |= l.channels.scale && !t.scales.empty();
    }
    return use;
}
BlendWeights sources(const MotionLayer &l, math::Vec2 parameter) noexcept {
    if (l.space) {
        auto blend = l.space->weights(parameter);
        detail::dominant_first(blend);
        return blend;
    }
    BlendWeights blend;
    blend.count = 1;
    blend.samples[0] = {l.clip.get(), 1};
    return blend;
}
} // namespace
bool matching_rig(const Skeleton &a, const Skeleton &b) {
    std::uint32_t x, y;
    return a.valid() && b.valid() && a.bone_count() == b.bone_count() &&
           detail::animation_stream::rig_signature(a, x) &&
           detail::animation_stream::rig_signature(b, y) && x == y;
}
std::shared_ptr<const AnimationLayers> AnimationLayers::compile(const Skeleton &s,
                                                                std::vector<MotionLayer> layers) {
    if (layers.empty() || layers.size() > MaxLayers || !s.valid() || !s.bone_count())
        return {};
    auto stack = std::shared_ptr<AnimationLayers>(new AnimationLayers);
    if (!detail::animation_stream::rig_signature(s, stack->signature_))
        return {};
    for (auto &l : layers) {
        if (!valid(l, s))
            return {};
        Entry entry;
        if (contributes(l)) {
            auto blend = sources(l, l.parameter);
            for (size_t i = 0; i < s.bone_count(); ++i) {
                auto w = l.mask.at(BoneIndex(i));
                if (!w)
                    continue;
                if (l.clip) {
                    auto active = animated(l, blend, i);
                    if (!active.translation && !active.rotation && !active.scale)
                        continue;
                }
                entry.joints.push_back({BoneIndex(i), w});
            }
        }
        entry.layer = std::move(l);
        stack->entries_.push_back(std::move(entry));
    }
    return stack;
}
bool Animator::set_layers(std::shared_ptr<const AnimationLayers> stack) {
    if (layers_ == stack)
        return true;
    std::vector<LayerState> states;
    if (stack) {
        std::uint32_t signature;
        if (!skeleton_ || !skeleton_->valid() ||
            !detail::animation_stream::rig_signature(*skeleton_, signature) ||
            stack->signature_ != signature)
            return false;
        states.resize(stack->size());
        for (size_t i = 0; i < states.size(); ++i) {
            auto &entry = stack->entries_[i];
            states[i].weight = entry.layer.weight;
            states[i].parameter = entry.layer.parameter;
            states[i].cursors.resize(entry.joints.size() * (entry.layer.space ? 3 : 1));
        }
        unlayered_.resize(skeleton_->bone_count());
    } else
        unlayered_.clear();
    layerStates_ = std::move(states);
    layers_ = std::move(stack);
    dirty_ = true;
    return true;
}
bool Animator::set_layer_weight(size_t index, float weight) noexcept {
    if (index >= layerStates_.size() || !unit(weight))
        return false;
    dirty_ |= layerStates_[index].weight != weight;
    layerStates_[index].weight = weight;
    return true;
}
bool Animator::set_layer_parameter(size_t index, math::Vec2 p) noexcept {
    if (index >= layerStates_.size() || !layers_->layer(index).space || !math::IsFinite(p.x) ||
        !math::IsFinite(p.y))
        return false;
    auto &old = layerStates_[index].parameter;
    dirty_ |= old.x != p.x || old.y != p.y;
    old = p;
    return true;
}
void Animator::apply_layers() noexcept {
    // Freeze the base alone on interrupted transitions, so additive layers are applied once.
    std::copy(pose_.local.begin(), pose_.local.end(), unlayered_.begin());
    double phase = clip_->duration() > 0 ? time_ / clip_->duration() : 0;
    for (size_t i = 0; i < layerStates_.size(); ++i) {
        const auto &entry = layers_->entries_[i];
        auto &l = entry.layer;
        auto &state = layerStates_[i];
        float weight = state.weight * envelope(l.envelope, float(phase));
        if (!weight || entry.joints.empty())
            continue;
        auto blend = sources(l, state.parameter);
        if (!blend.count)
            continue;
        float at = layer_time(l, time_, phase, blend);
        auto *cursor = state.cursors.data();
        for (auto [id, mask] : entry.joints) {
            const auto t = detail::sample_mixture(*skeleton_, blend, id, at, cursor);
            cursor += l.space ? 3 : 1;
            auto &base = pose_.local[id];
            auto ref = skeleton_->bindPose.empty() ? math::Transform{} : skeleton_->bindPose[id];
            if (l.mode == LayerMode::Additive && l.firstFrame) {
                SampleCursor temp[3]{};
                ref = detail::sample_mixture(*skeleton_, blend, id, 0, temp);
            }
            auto channels = animated(l, blend, id);
            const auto mixed = detail::mix_local(base, t, ref, l.mode, mask * weight);
            if (channels.translation)
                base.position = mixed.position;
            if (channels.rotation)
                base.rotation = mixed.rotation;
            if (channels.scale)
                base.scale = mixed.scale;
        }
    }
}
bool bake_layers(const Skeleton &s, const AnimationClip &base,
                 std::shared_ptr<const AnimationLayers> layers, AnimationClip &out, unsigned rate) {
    Animator player;
    if (!layers || !player.set_skeleton(s) || !player.set_clip(&base) || !player.set_layers(layers))
        return false;
    if (!rate || rate > 240)
        return false;
    std::vector<LayerChannels> used(s.bone_count(), {false, false, false});
    for (size_t i = 0; i < layers->size(); ++i) {
        auto &l = layers->layer(i);
        if (!contributes(l) || !l.weight)
            continue;
        auto blend = sources(l, l.parameter);
        for (size_t j = 0; j < used.size(); ++j) {
            if (!l.mask.at(BoneIndex(j)))
                continue;
            auto channels = animated(l, blend, j);
            used[j].translation |= channels.translation;
            used[j].rotation |= channels.rotation;
            used[j].scale |= channels.scale;
        }
    }
    if (std::none_of(used.begin(), used.end(),
                     [](const auto &ch) { return ch.translation || ch.rotation || ch.scale; })) {
        out = base;
        return true;
    }
    AnimationClip next;
    if (!capture_animation(
            s, base,
            [&](float time) {
                player.seek(time);
                return &player.pose();
            },
            next, rate))
        return false;
    for (size_t i = 0; i < used.size(); ++i) {
        auto &src = base.track(i);
        auto &t = next.track(i);
        if (!used[i].translation) {
            t.positions = src.positions;
            t.positionTangents = src.positionTangents;
            t.positionInterpolation = src.positionInterpolation;
        }
        if (!used[i].rotation) {
            t.rotations = src.rotations;
            t.rotationTangents = src.rotationTangents;
            t.rotationInterpolation = src.rotationInterpolation;
        }
        if (!used[i].scale) {
            t.scales = src.scales;
            t.scaleTangents = src.scaleTangents;
            t.scaleInterpolation = src.scaleInterpolation;
        }
    }
    out = std::move(next);
    return true;
}
} // namespace shinkou::animation
