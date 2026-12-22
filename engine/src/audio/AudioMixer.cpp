#include "shinkou/audio/AudioMixer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace shinkou::audio {

const AudioMixTrack *AudioMixSnapshot::find_track(AudioTrackId id) const noexcept {
    for (const auto &track : tracks)
        if (track.track == id)
            return &track;
    return nullptr;
}

AudioMixTrack *AudioMixSnapshot::find_track(AudioTrackId id) noexcept {
    return const_cast<AudioMixTrack *>(std::as_const(*this).find_track(id));
}

namespace {
using Clock = std::chrono::steady_clock;
constexpr std::size_t noSlot = static_cast<std::size_t>(-1);
constexpr unsigned dirty = 4;
constexpr auto relaxed = std::memory_order_relaxed;
static_assert(std::atomic<unsigned>::is_always_lock_free &&
              std::atomic<float>::is_always_lock_free, "Audio requires lock-free 32-bit atomics");

float milliseconds(Clock::time_point start) noexcept {
    return std::chrono::duration<float, std::milli>(Clock::now() - start).count();
}

std::size_t slot(AudioMixTarget target) noexcept {
    if (target.track)
        return AudioBusCount + audio_handle_index(target.track);
    return target.bus < AudioBus::Count ? static_cast<std::size_t>(target.bus) : noSlot;
}

bool valid_gain(float gain) noexcept {
    return std::isfinite(gain) && gain >= 0 && gain <= 16;
}

struct Ramp {
    float value{1}, target{1}, step{};
    std::uint32_t left{};

    void set(float next, std::uint32_t frames) noexcept {
        if (target == next)
            return;
        target = next;
        left = frames;
        if (frames)
            step = (next - value) / frames;
        else
            value = next;
    }
    float advance() noexcept {
        if (left && --left)
            value += step;
        else
            value = target;
        return value;
    }
};

// Ownership changes on the control thread only. The DSP, ramps and cursor are
// exclusively written by process(). Meter reads are independent observations.
struct StripState {
    Ramp gain{}, pan{0, 0};
    bool started{};
    std::atomic<float> inputPeak{0}, peak{0}, rms{0}, cpu{0};
    std::atomic<std::uint64_t> clipped{0};

    AudioMeter read() const noexcept {
        return {inputPeak.load(relaxed), peak.load(relaxed), rms.load(relaxed),
                cpu.load(relaxed), clipped.load(relaxed)};
    }
};

struct Route {
    std::size_t destination;
    float gain;
    bool pre;
    Ramp level{0, 0};
};

struct Node {
    AudioTrackId track{};
    const AudioMixStrip *strip{};
    std::shared_ptr<StripState> state;
    std::shared_ptr<AudioEffectChain> chain;
    std::vector<Route> routes;
    std::size_t key{noSlot}, point{};
    bool audible{true};
};

struct Plan {
    AudioMixSnapshot snapshot;
    std::vector<Node> nodes;
    std::vector<std::size_t> order;
    std::uint32_t ramp{};
    bool trackSolo{};

    bool contains(AudioMixTarget target) const noexcept {
        const auto id = slot(target);
        return id < nodes.size() && nodes[id].strip && nodes[id].track == target.track;
    }
};

float automation(Node &node, std::uint64_t frame) noexcept {
    const auto &points = node.strip->automation;
    if (points.empty())
        return 1;
    while (node.point + 1 < points.size() && points[node.point + 1].frame <= frame)
        ++node.point;
    const auto &a = points[node.point];
    if (frame <= a.frame || node.point + 1 == points.size())
        return a.gain;
    const auto &b = points[node.point + 1];
    const auto t = static_cast<double>(frame - a.frame) / static_cast<double>(b.frame - a.frame);
    return a.gain + static_cast<float>(t) * (b.gain - a.gain);
}

void accumulate(float *destination, const float *samples, std::size_t count,
                std::uint32_t channels, Ramp &level) noexcept {
    std::size_t i = 0;
    while (level.left && i < count) {
        const auto gain = level.advance();
        for (std::uint32_t ch = 0; ch < channels; ++ch, ++i)
            destination[i] += samples[i] * gain;
    }
    if (level.value)
        for (; i < count; ++i)
            destination[i] += samples[i] * level.value;
}
} // namespace

struct AudioMixer::Impl {
    AudioFormat format;
    std::size_t slots, stride;
    std::uint32_t blockFrames;
    bool meters;
    std::vector<float> scratch;
    std::string error;

    // Four exclusive owners: control, mailbox, audio, and audio's previous
    // plan. One exchange per hand-off. The previous plan stays alive until
    // after state transfer. Only the writer ever deletes or copies a plan.
    std::array<std::unique_ptr<Plan>, 4> plans;
    unsigned back{0}, front{2}, spare{3};
    std::atomic<unsigned> mailbox{1};
    const Plan *latest{};
    std::uint64_t rejected{};
    std::atomic<std::uint64_t> clock{0}, overBudget{0};
    std::atomic<float> cpu{0}, worst{0};

    Impl(AudioFormat f, std::uint32_t tracks, std::uint32_t frames, bool enableMeters)
        : format(f), slots(AudioBusCount + tracks), stride(std::size_t(frames) * f.channels),
          blockFrames(frames), meters(enableMeters) {
        if (!frames || frames > 16384 || !f.channels || f.channels > MaxAudioChannels ||
            f.sampleFormat != AudioSampleFormat::Float32 || f.sampleRate < 8000 ||
            f.sampleRate > 384000 || tracks > AudioHandleIndexMask ||
            stride > (64u * 1024 * 1024 / sizeof(float)) / slots)
            throw std::invalid_argument("invalid mixer format or workspace exceeds 64 MiB");
        scratch.resize(slots * stride);
    }

    bool fail(const char *message) {
        error = message;
        ++rejected;
        return false;
    }

    bool compile(Plan &plan) {
        auto &nodes = plan.nodes;
        auto &mix = plan.snapshot;
        nodes.resize(slots);
        bool busSolo = false;
        for (std::size_t i = 0; i < AudioBusCount; ++i) {
            nodes[i].strip = &mix.buses[i];
            busSolo |= i != 0 && mix.buses[i].solo;
        }
        for (const auto &track : mix.tracks) {
            const auto id = slot({track.bus, track.track});
            if (!track.track || track.bus >= AudioBus::Count || id >= slots || nodes[id].strip)
                return fail("invalid or duplicate mix track");
            nodes[id].track = track.track;
            nodes[id].strip = &track.strip;
            plan.trackSolo |= track.strip.solo;
        }

        // Compile all dependencies, including sidechains, before allocating DSP.
        std::vector<std::vector<std::size_t>> edges(slots);
        std::vector<std::size_t> degree(slots);
        auto connect = [&](std::size_t from, std::size_t to) {
            edges[from].push_back(to);
            ++degree[to];
        };
        for (const auto &track : mix.tracks) {
            const auto from = slot({track.bus, track.track});
            const auto to = static_cast<std::size_t>(track.bus);
            nodes[from].routes.push_back({to, track.strip.dryGain, false});
            connect(from, to);
        }
        std::size_t remaining = 64u * 1024u * 1024u;
        for (std::size_t id = 0; id < slots; ++id) {
            auto &node = nodes[id];
            if (!node.strip)
                continue;
            const auto &strip = *node.strip;
            node.audible = !strip.muted &&
                (!id || strip.solo || !(node.track ? plan.trackSolo : busSolo));
            if (!valid_gain(strip.volume) || !valid_gain(strip.dryGain) ||
                !std::isfinite(strip.pan) || std::abs(strip.pan) > 1 ||
                strip.effects.size() > MaxAudioInserts || strip.sends.size() > 64 ||
                strip.automation.size() > 65536)
                return fail("invalid mixer gain, pan or strip capacity");
            if (!id && (!strip.sends.empty() || strip.solo || strip.dryGain != 1))
                return fail("master cannot solo, send or change its main route");
            for (const auto &effect : strip.effects) {
                const auto bytes = audio_effect_delay_bytes(effect.type, format) +
                                   sizeof(AudioEffectChain::EffectState);
                if (effect.name.size() > 512 || bytes > remaining)
                    return fail("effect name exceeds 512 bytes or DSP exceeds 64 MiB per plan");
                remaining -= bytes;
            }
            for (std::size_t j = 0; j < strip.automation.size(); ++j) {
                const auto &point = strip.automation[j];
                if (!valid_gain(point.gain) || (j && strip.automation[j - 1].frame >= point.frame))
                    return fail("invalid automation gain or frame order");
            }
            if (id && id < AudioBusCount) {
                node.routes.push_back({0, strip.dryGain, false});
                connect(id, 0);
            }
            for (const auto &send : strip.sends) {
                if (!plan.contains(send.target) || !valid_gain(send.gain))
                    return fail("invalid send target or level");
                const auto to = slot(send.target);
                node.routes.push_back({to, send.gain, send.preFader});
                connect(id, to);
            }
            if (strip.sidechain.track || strip.sidechain.bus != AudioBus::Count) {
                if (!plan.contains(strip.sidechain))
                    return fail("invalid sidechain source");
                node.key = slot(strip.sidechain);
                connect(node.key, id);
            }
        }
        for (std::size_t i = 0; i < slots; ++i)
            if (nodes[i].strip && !degree[i])
                plan.order.push_back(i);
        for (std::size_t i = 0; i < plan.order.size(); ++i)
            for (const auto dest : edges[plan.order[i]])
                if (--degree[dest] == 0)
                    plan.order.push_back(dest);
        if (plan.order.size() != AudioBusCount + mix.tracks.size())
            return fail("cycle in audio routing or sidechain");

        for (const auto id : plan.order) {
            auto &node = nodes[id];
            const auto *old = latest ? &latest->nodes[id] : nullptr;
            if (old && old->track == node.track && old->strip) {
                node.state = old->state;
                if (old->strip->effects == node.strip->effects)
                    node.chain = old->chain;
            }
            if (!node.state)
                node.state = std::make_shared<StripState>();
            if (!node.chain && !node.strip->effects.empty()) {
                node.chain = std::make_shared<AudioEffectChain>(format);
                for (const auto &effect : node.strip->effects) {
                    if (effect.type >= AudioEffectType::Count)
                        return fail("unknown audio effect type");
                    node.chain->add(effect);
                }
                if (!node.chain->ready())
                    return fail("effect preparation failed");
            }
        }
        return true;
    }

    void activate(std::uint64_t frame) noexcept {
        if (!(mailbox.load(std::memory_order_acquire) & dirty))
            return;
        const auto next = mailbox.exchange(spare, std::memory_order_acq_rel) & ~dirty;
        spare = front;
        front = next;
        auto &plan = *plans[front];
        for (const auto id : plan.order) {
            auto &node = plan.nodes[id];
            auto &state = *node.state;
            const auto ramp = state.started ? plan.ramp : 0u;
            state.gain.set(node.audible ? node.strip->volume : 0, ramp);
            state.pan.set(node.strip->pan, ramp);
            // Keep the gain of matching sends across snapshot changes. A
            // replaced destination starts at zero, never at the old return level.
            for (std::size_t j = 0; j < node.routes.size(); ++j) {
                auto &route = node.routes[j];
                if (plans[spare]) {
                    const auto &old = plans[spare]->nodes[id];
                    if (old.state == node.state && j < old.routes.size() &&
                        old.routes[j].destination == route.destination &&
                        old.routes[j].pre == route.pre &&
                        plans[spare]->nodes[route.destination].track == plan.nodes[route.destination].track)
                        route.level = old.routes[j].level;
                }
                route.level.set(route.pre && !node.audible ? 0 : route.gain, ramp);
            }
            state.started = true;
            const auto &curve = node.strip->automation;
            const auto p = std::upper_bound(curve.begin(), curve.end(), frame,
                [](std::uint64_t f, const AudioGainPoint &point) { return f < point.frame; });
            node.point = p == curve.begin() ? 0 : std::size_t(p - curve.begin() - 1);
            if (node.chain && plans[spare]) {
                auto &old = plans[spare]->nodes[id];
                if (old.state == node.state && old.chain && old.chain != node.chain)
                    node.chain->inherit_state(*old.chain);
            }
        }
    }

    float *buffer(std::size_t id) noexcept {
        return scratch.data() + id * stride;
    }

    void render_node(Node &node, float *samples, std::uint32_t frames,
                     std::uint64_t start) noexcept {
        const auto begin = meters ? Clock::now() : Clock::time_point{};
        const auto channels = format.channels;
        const std::size_t count = std::size_t(channels) * frames;
        auto &state = *node.state;
        float peakIn = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (!std::isfinite(samples[i]))
                samples[i] = 0;
            if (meters)
                peakIn = std::max(peakIn, std::abs(samples[i]));
        }
        if (node.chain) {
            AudioRealtimeBuffer block{format, samples, frames, frames};
            node.chain->process(block, node.key == noSlot ? nullptr : buffer(node.key));
        }
        for (auto &route : node.routes)
            if (route.pre)
                accumulate(buffer(route.destination), samples, count, channels, route.level);

        const bool canOverflow = state.gain.value > 1 || state.gain.target > 1 ||
                                 !node.strip->automation.empty();
        if (state.gain.left || state.pan.left || state.pan.value ||
            !node.strip->automation.empty()) {
            for (std::uint32_t f = 0; f < frames; ++f) {
                auto *s = samples + std::size_t(f) * channels;
                const auto gain = state.gain.advance() * automation(node, start + f);
                const auto pan = state.pan.advance();
                for (std::uint32_t c = 0; c < channels; ++c)
                    s[c] *= gain;
                if (channels >= 2) {
                    s[0] *= 1 - std::max(pan, 0.0f);
                    s[1] *= 1 + std::min(pan, 0.0f);
                }
            }
        } else if (state.gain.value != 1) {
            for (std::size_t i = 0; i < count; ++i)
                samples[i] *= state.gain.value;
        }
        float peak = 0;
        double energy = 0;
        std::uint32_t clips = 0;
        if (meters || node.chain || canOverflow) {
            for (std::size_t i = 0; i < count; ++i) {
                if (!std::isfinite(samples[i]))
                    samples[i] = 0;
                if (meters) {
                    peak = std::max(peak, std::abs(samples[i]));
                    energy += double(samples[i]) * samples[i];
                    clips += std::abs(samples[i]) > 1;
                }
            }
        }
        for (auto &route : node.routes)
            if (!route.pre)
                accumulate(buffer(route.destination), samples, count, channels, route.level);
        if (meters) {
            state.inputPeak.store(peakIn, relaxed);
            state.peak.store(peak, relaxed);
            state.rms.store(static_cast<float>(std::sqrt(energy / count)), relaxed);
            if (clips)
                state.clipped.fetch_add(clips, relaxed);
            state.cpu.store(milliseconds(begin), relaxed);
        }
    }
};

AudioMixer::AudioMixer(AudioFormat format, std::uint32_t tracks, std::uint32_t frames, bool meters)
    : impl_(std::make_unique<Impl>(format, tracks, frames, meters)) {
    if (!publish({}))
        throw std::runtime_error(impl_->error);
}
AudioMixer::~AudioMixer() = default;

bool AudioMixer::publish(AudioMixSnapshot snapshot, std::uint32_t rampFrames) {
    auto &m = *impl_;
    try {
        auto plan = std::make_unique<Plan>();
        plan->snapshot = std::move(snapshot);
        plan->ramp = rampFrames;
        if (!m.compile(*plan))
            return false;
        m.latest = plan.get();
        m.plans[m.back] = std::move(plan);
        m.back = m.mailbox.exchange(m.back | dirty, std::memory_order_acq_rel) & ~dirty;
        m.plans[m.back].reset();
        m.error.clear();
        return true;
    } catch (const std::exception &) {
        return m.fail("failed to prepare audio graph");
    }
}

const AudioMixSnapshot &AudioMixer::snapshot() const noexcept {
    return impl_->latest->snapshot;
}
const std::string &AudioMixer::last_error() const noexcept {
    return impl_->error;
}
AudioMeter AudioMixer::meter(AudioMixTarget target) const noexcept {
    const auto &last = *impl_->latest;
    return last.contains(target) ? last.nodes[slot(target)].state->read() : AudioMeter{};
}
AudioMixStats AudioMixer::stats() const noexcept {
    const auto &m = *impl_;
    return {m.clock.load(relaxed), m.overBudget.load(relaxed), m.rejected,
            m.cpu.load(relaxed), m.worst.load(relaxed)};
}

bool AudioMixer::process(const float *const *inputs, std::size_t inputCount, float *output,
                         std::uint32_t frames) noexcept {
    auto &m = *impl_;
    if (!output || !frames || frames > m.blockFrames)
        return false;
    const auto begin = Clock::now();
    const auto frame = m.clock.load(relaxed);
    m.activate(frame);
    auto &plan = *m.plans[m.front];
    const auto count = std::size_t(frames) * m.format.channels;
    for (const auto id : plan.order) {
        if (inputs && id < inputCount && inputs[id] && (!plan.trackSolo || id >= AudioBusCount))
            std::copy_n(inputs[id], count, m.buffer(id));
        else
            std::fill_n(m.buffer(id), count, 0.0f);
    }
    for (const auto id : plan.order)
        m.render_node(plan.nodes[id], m.buffer(id), frames, frame);
    std::copy_n(m.buffer(0), count, output);
    m.clock.store(frame + frames, relaxed);
    const float elapsed = milliseconds(begin);
    m.cpu.store(elapsed, relaxed);
    if (elapsed > m.worst.load(relaxed))
        m.worst.store(elapsed, relaxed);
    if (elapsed * m.format.sampleRate > 1000.0f * frames)
        m.overBudget.fetch_add(1, relaxed);
    return true;
}
} // namespace shinkou::audio
