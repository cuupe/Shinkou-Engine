#pragma once

#include "shinkou/audio/AudioDSP.h"
#include "shinkou/core/Handle.h"
#include <array>
#include <memory>
#include <string>
#include <vector>

namespace shinkou::audio {

using AudioAssetId = std::uint32_t;
using AudioVoiceId = std::uint32_t;
using AudioTrackId = std::uint32_t;

constexpr std::uint32_t AudioHandleIndexBits = 16;
constexpr std::uint32_t AudioHandleIndexMask = (1u << AudioHandleIndexBits) - 1u;
constexpr std::uint32_t AudioHandleGenerationMask = AudioHandleIndexMask;
using AudioHandleCodec = core::PackedHandleCodec<std::uint32_t, AudioHandleIndexBits>;
constexpr std::uint32_t make_audio_handle(std::uint32_t index, std::uint32_t generation) noexcept {
    return AudioHandleCodec::pack(index, generation);
}
constexpr std::uint32_t audio_handle_index(std::uint32_t handle) noexcept {
    return AudioHandleCodec::index(handle);
}
constexpr std::uint32_t audio_handle_generation(std::uint32_t handle) noexcept {
    return AudioHandleCodec::generation(handle);
}

enum class AudioBus : std::uint8_t { Master = 0, Music, Sfx, Voice, Ambient, UI, Count };

constexpr std::size_t AudioBusCount = static_cast<std::size_t>(AudioBus::Count);
constexpr std::size_t MaxAudioInserts = 64;

struct AudioMeter {
    float inputPeak{}, peak{}, rms{}, cpuMilliseconds{};
    std::uint64_t clippedSamples{}; // Cumulative samples above unity, before device clipping.
};

struct AudioMixTarget {
    AudioBus bus{AudioBus::Master};
    AudioTrackId track{}; // A nonzero track takes precedence over bus.
};

struct AudioSend {
    AudioMixTarget target{};
    float gain{1.0f};
    bool preFader{false}; // After inserts, before gain and pan. Mute also silences sends.
};

struct AudioGainPoint {
    std::uint64_t frame{}; // Absolute mix frame, linear interpolation between points.
    float gain{1.0f};
};

struct AudioMixStrip {
    float volume{1.0f};
    bool muted{};
    bool solo{};
    float pan{}; // Balance of the first stereo pair, -1 left to +1 right.
    std::vector<AudioEffectDesc> effects{};
    std::vector<AudioSend> sends{};
    AudioMixTarget sidechain{AudioBus::Count, 0}; // Count and no track means self detection.
    std::vector<AudioGainPoint> automation{}; // Multiplier, first and last values held.
    float dryGain{1.0f}; // Main route only. Set to zero for a send-only channel.
};

struct AudioMixTrack {
    AudioTrackId track{};
    AudioBus bus{AudioBus::Sfx};
    AudioMixStrip strip{};
};

struct AudioMixSnapshot {
    std::array<AudioMixStrip, AudioBusCount> buses{};
    std::vector<AudioMixTrack> tracks{};

    AudioMixTrack *find_track(AudioTrackId id) noexcept;
    const AudioMixTrack *find_track(AudioTrackId id) const noexcept;
};

struct AudioMixStats {
    std::uint64_t frames{}, overBudgetBlocks{}, rejectedGraphs{};
    float cpuMilliseconds{}, maxCpuMilliseconds{};
};

// One control writer (publish, snapshot, meter, stats) and one audio reader (process).
// Stop the reader before destroying the mixer. No device or decoder is required.
class AudioMixer final {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    AudioMixer(AudioFormat format, std::uint32_t maxTracks, std::uint32_t blockFrames,
               bool enableMeters = true);
    ~AudioMixer();
    AudioMixer(const AudioMixer &) = delete;
    AudioMixer &operator=(const AudioMixer &) = delete;

    // Invalid routes, cycles and malformed curves leave the last valid plan intact.
    bool publish(AudioMixSnapshot snapshot, std::uint32_t rampFrames = 0);
    const AudioMixSnapshot &snapshot() const noexcept;
    const std::string &last_error() const noexcept;
    AudioMeter meter(AudioMixTarget target) const noexcept;
    AudioMixStats stats() const noexcept;

    // Inputs [0, AudioBusCount) are direct bus feeds. Tracks use
    // AudioBusCount + audio_handle_index(id). Missing inputs are silent.
    // Buffers are interleaved, same format, at most blockFrames per call.
    bool process(const float *const *inputs, std::size_t inputCount, float *output,
                 std::uint32_t frames) noexcept;
};
} // namespace shinkou::audio
