#pragma once

#include "shinkou/Types.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace shinkou::audio {

constexpr std::uint32_t MaxAudioChannels = 32;

enum class AudioSampleFormat : std::uint8_t { Float32, Int16, Int24, Int32 };

enum class AudioChannelLayout : std::uint8_t {
    Mono,
    Stereo,
    Quad,
    FivePointOne,
    SevenPointOne,
    AmbisonicBFormat,
    Custom
};

struct AudioFormat {
    AudioSampleFormat sampleFormat{AudioSampleFormat::Float32};
    AudioChannelLayout layout{AudioChannelLayout::Stereo};
    std::uint32_t channels{2};
    std::uint32_t sampleRate{48000};
};

struct AudioPcmBuffer {
    AudioFormat format{};
    std::vector<float> samples{};

    std::size_t frame_count() const noexcept {
        return format.channels == 0 ? 0 : samples.size() / format.channels;
    }
    float *frame(std::uint32_t index) noexcept {
        return samples.data() + static_cast<std::size_t>(index) * format.channels;
    }
    const float *frame(std::uint32_t index) const noexcept {
        return samples.data() + static_cast<std::size_t>(index) * format.channels;
    }
    bool valid() const noexcept {
        return format.channels > 0 && format.sampleRate > 0 &&
               samples.size() % format.channels == 0;
    }
    void resize_frames(std::size_t frames) {
        samples.resize(frames * format.channels);
    }
};

struct AudioRealtimeBuffer {
    AudioFormat format{};
    float *samples{nullptr};
    std::uint32_t capacityFrames{0};
    std::uint32_t frames{0};

    bool valid() const noexcept {
        return samples != nullptr && format.channels > 0 && format.channels <= MaxAudioChannels &&
               frames <= capacityFrames;
    }
    std::uint32_t frame_count() const noexcept {
        return frames;
    }
    float *frame(std::uint32_t index) noexcept {
        return samples + static_cast<std::size_t>(index) * format.channels;
    }
    const float *frame(std::uint32_t index) const noexcept {
        return samples + static_cast<std::size_t>(index) * format.channels;
    }
};

enum class AudioEffectType : std::uint8_t {
    Gain,
    Pan,
    LowPass,
    HighPass,
    Compressor,
    Limiter,
    Delay,
    Reverb,
    ParametricEq,
    LowShelf,
    HighShelf,
    BandPass,
    Notch,
    NoiseGate,
    Saturation,
    SoftClip,
    Distortion,
    Chorus,
    Flanger,
    Tremolo,
    StereoWidth,
    MakeUpGain,
    Custom,
    Count
};

class IAudioEffectFactory;

struct AudioEffectDesc {
    AudioEffectType type{AudioEffectType::Gain};
    float amount{1.0f};
    float pan{0.0f};
    float cutoffHz{12000.0f};
    float q{0.707f};
    float thresholdDb{-12.0f};
    float ratio{4.0f};
    float attackSeconds{0.005f};
    float releaseSeconds{0.08f};
    float delaySeconds{0.25f};
    float feedback{0.35f};
    float wet{0.25f};
    // Use a unique name to keep the same effect's history across rack reorders.
    std::string name{};
    bool bypass{false};
    float mix{1.0f}; // Global dry/wet. Delay, reverb, chorus and flanger also apply wet.
    float gainDb{0.0f};
    float driveDb{6.0f};
    float ceilingDb{-0.3f}; // Sample peak ceiling for the fully wet limiter.
    float rateHz{1.0f};
    float depth{0.5f};
    float width{1.0f}; // Mid/side gain, 0 = mono, 1 = original.
    float smoothingSeconds{0.005f};
    float damping{0.25f};
    std::shared_ptr<const IAudioEffectFactory> custom{};
};

bool operator==(const AudioEffectDesc &lhs, const AudioEffectDesc &rhs) noexcept;

struct AudioEffectParameterInfo {
    const char *name;
    float minimum;
    float maximum;
    float defaultValue;
    float step;
    const char *unit;
    float AudioEffectDesc::*member;
    std::uint32_t typeMask;
    bool applies_to(AudioEffectType type) const noexcept;
};

const char *audio_effect_name(AudioEffectType type) noexcept;
// Exact preallocated delay storage for one built-in insert, excluding processor overhead.
std::size_t audio_effect_delay_bytes(AudioEffectType type, AudioFormat format) noexcept;
// Control-thread metadata for editors, automation and versioned presets.
const std::vector<AudioEffectParameterInfo> &audio_effect_parameters();

// A factory creates a separate processor per insert on the control thread.
// process() runs in place on the audio thread, including silent tail blocks.
// It must not allocate, block, retain the buffer, or change the frame count.
class IAudioEffectProcessor {
  public:
    virtual ~IAudioEffectProcessor() = default;
    virtual void reset() noexcept = 0;
    virtual void process(AudioRealtimeBuffer &buffer, const float *sidechain) noexcept = 0;
};

class IAudioEffectFactory {
  public:
    virtual ~IAudioEffectFactory() = default;
    virtual std::unique_ptr<IAudioEffectProcessor> create(const AudioFormat &format,
                                                         const AudioEffectDesc &desc) const = 0;
};

class AudioEffectChain final {
  public:
    struct Coefficients {
        std::array<double, 5> biquad{}; // b0, b1, b2, a1, a2 normalized by a0.
        float mix{}, gain{}, left{}, right{}, drive{}, threshold{}, slope{}, attack{}, release{};
        float delayFrames{}, feedback{}, damping{}, phaseIncrement{}, depth{}, width{};
    };

    struct EffectState {
        AudioEffectDesc desc{};
        std::array<float, MaxAudioChannels> previous{};
        std::unique_ptr<float[]> delayBuffer{};
        std::size_t delayCapacityFrames{0};
        std::size_t cursor{0};
        float envelope{1.0f};
        std::array<double, MaxAudioChannels> z1{}, z2{};
        std::array<float, 4 * MaxAudioChannels> reflections{};
        double phase{0.0};
        Coefficients current{}, target{};
        std::uint32_t rampFrames{0};
        std::unique_ptr<IAudioEffectProcessor> processor{};
        bool transferred{false};
    };

  private:
    AudioFormat format_{};
    std::vector<EffectState> effects_;
    bool prepared_{true};

    void prepare_state(EffectState &state);

  public:
    AudioEffectChain() = default;
    explicit AudioEffectChain(AudioFormat format) : format_(format) {
    }

    void set_format(AudioFormat format);
    const AudioFormat &format() const noexcept {
        return format_;
    }
    void clear();
    void add(AudioEffectDesc effect);
    bool ready() const noexcept;
    // Control thread: clear histories and reset custom processors without reallocation.
    void reset() noexcept;
    // At a block boundary with exclusive access to both chains. Consumes compatible
    // histories without allocation or destruction. Retire previous off the audio thread.
    void inherit_state(AudioEffectChain &previous) noexcept;
    std::size_t effect_count() const noexcept {
        return effects_.size();
    }
    bool process(AudioPcmBuffer &buffer);
    bool process(AudioRealtimeBuffer &buffer) noexcept;
    // Optional interleaved key signal, same format and length. nullptr = self detection.
    bool process(AudioRealtimeBuffer &buffer, const float *sidechain) noexcept;
    float latency_seconds() const noexcept;
};

bool mix_add(AudioPcmBuffer &destination, const AudioPcmBuffer &source, float gain = 1.0f);
bool convert_channels(const AudioPcmBuffer &source, AudioPcmBuffer &destination);
bool resample_linear(const AudioPcmBuffer &source, AudioPcmBuffer &destination,
                     std::uint32_t sampleRate);
void apply_gain(AudioPcmBuffer &buffer, float gain);
void hard_clip(AudioPcmBuffer &buffer, float limit = 1.0f);
} // namespace shinkou::audio
