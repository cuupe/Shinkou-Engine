#include "shinkou/components/ReverbComponents.h"
#include "shinkou/audio/AudioSystem.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace shinkou::components {
namespace {
using Zone = AudioReverbZoneComponent;
using Result = ReverbApplyResult;

struct Layer {
    double weight{}, wet{}, delay{}, feedback{}, damping{};
};

bool valid(ReverbSample s) noexcept {
    return s.wet >= 0 && s.wet <= 1 && s.delaySeconds >= 0 && s.delaySeconds <= 2 &&
           s.feedback >= -.99f && s.feedback <= .99f && s.damping >= 0 && s.damping <= .99f;
}

double influence(const Zone &z, math::Vec3 listener) noexcept {
    const auto *transform = z.game_object().transform_component();
    if (!transform || !(z.outerRadius > 0) || !std::isfinite(z.outerRadius) ||
        !std::isfinite(z.innerRadius))
        return 0;
    const auto center = math::TransformPoint(transform->world_matrix(), {});
    // Widen before subtracting and squaring. The squared comparison also
    // rejects a nonfinite center and avoids sqrt outside the transition band.
    const double dx = double(center.x) - listener.x, dy = double(center.y) - listener.y,
                 dz = double(center.z) - listener.z;
    const double d2 = dx * dx + dy * dy + dz * dz;
    const double outer = z.outerRadius;
    if (!(d2 < outer * outer))
        return 0;
    const double inner = std::clamp(z.innerRadius, 0.f, z.outerRadius);
    if (d2 <= inner * inner)
        return 1;
    const double t = (outer - std::sqrt(d2)) / (outer - inner);
    return t * t * (3 - 2 * t);
}

float approach(float from, float to, float alpha) noexcept {
    const float next = math::Lerp(from, to, alpha);
    // A bounded DSP control below one millionth of a unit from the target
    // settles exactly, so a stationary listener stops issuing rack updates.
    return std::abs(next - to) <= 1.e-6f ? to : next;
}

template <class Snapshot>
auto find_slot(Snapshot &snapshot, const ReverbSlot &slot) noexcept
    -> decltype(&snapshot.buses[0].effects[0]) {
    if (slot.name.empty() || slot.index >= audio::MaxAudioInserts)
        return nullptr;
    const auto rack = [&]() -> decltype(&snapshot.buses[0]) {
        if (slot.target.track) {
            auto *track = snapshot.find_track(slot.target.track);
            return track ? &track->strip : nullptr;
        }
        const auto bus = static_cast<std::size_t>(slot.target.bus);
        return bus < snapshot.buses.size() ? &snapshot.buses[bus] : nullptr;
    }();
    if (!rack || slot.index >= rack->effects.size())
        return nullptr;
    auto &effect = rack->effects[slot.index];
    if (effect.type != audio::AudioEffectType::Reverb || effect.name != slot.name)
        return nullptr;
    for (const auto &other : rack->effects)
        if (&other != &effect && other.name == slot.name)
            return nullptr;
    return &effect;
}

Result check(const audio::AudioEffectDesc *effect, ReverbSample s) noexcept {
    if (!valid(s))
        return Result::InvalidSample;
    if (!effect)
        return Result::InvalidSlot;
    if (effect->wet == s.wet && (!s.wet || (effect->delaySeconds == s.delaySeconds &&
        effect->feedback == s.feedback && effect->damping == s.damping)))
        return Result::Unchanged;
    return Result::Applied;
}
} // namespace

void AudioReverbZoneComponent::define_properties(PropertyBuilder &p) {
    constexpr auto saved = PropertyFlags::Serialized;
    p.add("priority", &priority, saved, minPriority, maxPriority, 1);
    p.add("mask", &mask);
    p.add("innerRadius", &innerRadius, saved, 0, 1000000, .1);
    p.add("outerRadius", &outerRadius, saved, 0, 1000000, .1);
    p.add("wet", &wet, saved, 0, 1, .01);
    p.add("delaySeconds", &delaySeconds, saved, 0, 2, .001);
    // Persisted floats widen to double when a document is read back.
    p.add("feedback", &feedback, saved, -.99f, .99f, .01);
    p.add("damping", &damping, saved, 0, .99f, .01);
}

void register_reverb_components(World &world) {
    world.register_component_type<Zone>("AudioReverbZone");
}

ReverbSample sample_reverb(const World &world, math::Vec3 listener, std::uint32_t mask) noexcept {
    if (!mask || !std::isfinite(listener.x) || !std::isfinite(listener.y) ||
        !std::isfinite(listener.z))
        return {};
    // Fixed layers avoid per-frame collection, sorting or heap allocation.
    std::array<Layer, Zone::maxPriority - Zone::minPriority + 1> layers{};
    std::size_t end = 0;
    world.each_component<Zone>([&](const Zone &z) {
        if (!(z.mask & mask) || !z.is_active_and_enabled())
            return;
        const double w = influence(z, listener);
        if (w <= 0 || !valid({z.wet, z.delaySeconds, z.feedback, z.damping}))
            return;
        const auto index = static_cast<std::size_t>(
            std::clamp(z.priority, Zone::minPriority, Zone::maxPriority) - Zone::minPriority);
        auto &layer = layers[index];
        end = std::max(end, index + 1);
        layer.weight += w;
        // Premultiply the room parameters by the audible signal. A dry
        // region can mask a lower priority room without detuning its tail.
        const double gain = w * z.wet;
        layer.wet += gain;
        layer.delay += gain * z.delaySeconds;
        layer.feedback += gain * z.feedback;
        layer.damping += gain * z.damping;
    });
    Layer sum{};
    double remaining = 1;
    while (end && remaining > 0) {
        const auto &layer = layers[--end];
        if (layer.weight == 0)
            continue;
        const double coverage = std::min(1., layer.weight);
        const double scale = remaining * coverage / layer.weight;
        sum.wet += scale * layer.wet;
        sum.delay += scale * layer.delay;
        sum.feedback += scale * layer.feedback;
        sum.damping += scale * layer.damping;
        remaining *= 1 - coverage;
    }
    if (!(sum.wet > 0))
        return {};
    return {float(sum.wet), float(sum.delay / sum.wet), float(sum.feedback / sum.wet),
            float(sum.damping / sum.wet)};
}

ReverbSample ReverbZoneRuntime::update(const World &world, math::Vec3 listener, Seconds dt,
                                      std::uint32_t mask) noexcept {
    if (worldId_ != world.instance_id()) {
        current_ = {};
        worldId_ = world.instance_id();
    }
    if (!std::isfinite(dt) || dt < 0)
        return current_;
    const auto target = sample_reverb(world, listener, mask);
    if (!(halfLifeSeconds > 0) || !std::isfinite(halfLifeSeconds))
        return current_ = target;
    if (dt == 0)
        return current_;
    const float alpha = float(-std::expm1(-0.6931471805599453 * dt / halfLifeSeconds));
    if (target.wet > 0) {
        const auto roomAlpha = current_.wet > 0 ? alpha : 1.f;
        current_.delaySeconds = approach(current_.delaySeconds, target.delaySeconds, roomAlpha);
        current_.feedback = approach(current_.feedback, target.feedback, roomAlpha);
        current_.damping = approach(current_.damping, target.damping, roomAlpha);
    }
    current_.wet = approach(current_.wet, target.wet, alpha);
    return current_;
}

Result apply_reverb(audio::AudioMixSnapshot &snapshot, const ReverbSlot &slot, ReverbSample s) noexcept {
    auto *effect = find_slot(snapshot, slot);
    const auto status = check(effect, s);
    if (status != Result::Applied)
        return status;
    effect->wet = s.wet;
    if (s.wet > 0) {
        effect->delaySeconds = s.delaySeconds;
        effect->feedback = s.feedback;
        effect->damping = s.damping;
    }
    return Result::Applied;
}

Result apply_reverb(audio::AudioMixer &mixer, const ReverbSlot &slot, ReverbSample s,
                    std::uint32_t rampFrames) {
    const auto status = check(find_slot(mixer.snapshot(), slot), s);
    if (status != Result::Applied)
        return status;
    auto snapshot = mixer.snapshot();
    apply_reverb(snapshot, slot, s);
    return mixer.publish(std::move(snapshot), rampFrames) ? Result::Applied : Result::PublishFailed;
}

Result apply_reverb(audio::AudioSystem &system, const ReverbSlot &slot, ReverbSample s,
                    std::uint32_t rampFrames) {
    if (!system.supports_mixing())
        return Result::PublishFailed;
    auto snapshot = system.mix_snapshot();
    const auto status = apply_reverb(snapshot, slot, s);
    if (status != Result::Applied)
        return status;
    return system.apply_mix(std::move(snapshot), rampFrames) ? Result::Applied : Result::PublishFailed;
}

} // namespace shinkou::components
