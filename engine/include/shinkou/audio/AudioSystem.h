#pragma once

#include "shinkou/Math.h"
#include "shinkou/Types.h"
#include "shinkou/audio/AudioMixer.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace shinkou::audio {

enum class AudioVoiceState : std::uint8_t { Invalid, Playing, Paused, Stopped, Finished };

enum class AudioVoicePolicy : std::uint8_t { Reject, StealLowestPriority };
enum class AudioAttenuation : std::uint8_t { Inverse, Linear, Exponential, None };

struct AudioConfig {
    std::filesystem::path assetRoot{};
    std::uint32_t maxVoices{128};
    bool startDevice{true};
    AudioFormat mixFormat{};
    std::uint32_t audioThreadBufferFrames{512};
    std::uint32_t outputChannels{2};
    std::uint32_t maxAssets{4096};
    std::uint32_t maxTracks{64};
    AudioVoicePolicy voicePolicy{AudioVoicePolicy::Reject};
    std::uint32_t mixerRampFrames{128};
    bool enableMeters{true};
};

struct AudioAssetDesc {
    std::filesystem::path path{};
    bool streaming{false};
    bool preload{false};
    AudioFormat preferredFormat{};
    // Optional immutable in-memory source. Mutually exclusive with files and streaming.
    std::shared_ptr<const AudioPcmBuffer> pcm{};
};

// Runtime capability snapshot for one loaded audio resource. Metadata is
// deliberately separate from AudioAssetDesc: the descriptor expresses the
// caller's loading intent, while this value records what the active backend
// can actually prove about the resource.
struct AudioAssetInfo {
    bool streaming{false};
    bool durationKnown{false};
    double durationSeconds{0.0};
    bool seekable{false};
    std::uint32_t sampleRate{};
    std::uint32_t channels{};
};

struct AudioPlayParams {
    AudioBus bus{AudioBus::Sfx};
    AudioTrackId track{0};
    bool loop{false};
    bool startPaused{false};
    bool spatialized{false};
    bool streaming{false};
    float volume{1.0f};
    float pitch{1.0f};
    float pan{0.0f};
    float fadeInSeconds{0.0f};
    math::Vec3 position{};
    math::Vec3 velocity{};
    float minDistance{1.0f};
    float maxDistance{100.0f};
    float rolloff{1.0f};
    std::uint8_t priority{128}; // Higher wins. Oldest is evicted first on a tie.
    std::uint32_t maxInstances{}; // Zero means no per-asset limit.
    bool protectVoice{};
    bool virtualizeBeyondMaxDistance{}; // Keep timeline, suspend mixing when out of range.
    AudioAttenuation attenuation{AudioAttenuation::Inverse};
    float dopplerFactor{1.0f};
    math::Vec3 direction{0, 0, 1};
    float innerConeRadians{math::TwoPi}, outerConeRadians{math::TwoPi}, outerConeGain{};
    std::uint64_t startFrame{}; // Absolute mixer time. Zero starts immediately.
    std::uint64_t loopBeginFrame{}, loopEndFrame{}; // Decoded mix-rate PCM, exclusive end, zero = full file.
};

struct AudioBusSnapshot {
    AudioBus bus{AudioBus::Master};
    float volume{1.0f};
    bool muted{false};
    std::uint32_t activeVoices{0};
};

struct AudioTrackDesc {
    std::string name{};
    AudioBus bus{AudioBus::Sfx};
    float volume{1.0f};
    bool muted{false};
};

struct AudioTrackSnapshot {
    AudioTrackId track{0};
    std::string_view name{};
    AudioBus bus{AudioBus::Sfx};
    float volume{1.0f};
    bool muted{false};
    std::uint32_t activeVoices{0};
};

struct AudioDiagnostics {
    std::uint32_t activeVoices{0};
    std::uint32_t droppedVoices{0};
    std::uint64_t decodedFrames{0};
    std::uint64_t mixedFrames{0};
    std::uint64_t underruns{0};
    float mixCpuMilliseconds{0.0f};
    float maxMixCpuMilliseconds{};
    std::uint64_t overBudgetBlocks{}, rejectedGraphs{};
    std::uint32_t stolenVoices{}, virtualVoices{};
};

struct AudioListener {
    math::Vec3 position{};
    math::Vec3 forward{0.0f, 0.0f, 1.0f};
    math::Vec3 up{0.0f, 1.0f, 0.0f};
    math::Vec3 velocity{};
};

class IAudioBackend {
  public:
    virtual ~IAudioBackend() = default;
    virtual bool initialize(const AudioConfig &config) = 0;
    virtual void shutdown() = 0;
    virtual void update(Seconds dt) = 0;
    // Backends may inspect a resource before a voice is created. Returning
    // unknown metadata is valid and is preferable to fabricating duration or
    // seek support for a decoder that cannot prove it.
    virtual AudioAssetInfo inspect_asset(const AudioAssetDesc &asset) const {
        AudioAssetInfo info;
        info.streaming = asset.streaming;
        return info;
    }
    virtual bool preload(const AudioAssetDesc &) { return true; }
    virtual bool supports_pcm_assets() const noexcept { return false; }
    virtual void release_asset(const AudioAssetDesc &) {}
    virtual const AudioMixer *mixer() const noexcept { return nullptr; }
    virtual bool apply_mix(AudioMixSnapshot, std::uint32_t) { return false; }
    virtual bool render_offline(float *, std::uint32_t) { return false; }
    virtual AudioVoiceId play(const AudioAssetDesc &asset, const AudioPlayParams &params) = 0;
    virtual void stop(AudioVoiceId voice, Seconds fadeOutSeconds) = 0;
    virtual void pause(AudioVoiceId voice) = 0;
    virtual void resume(AudioVoiceId voice) = 0;
    // Optional transport seam. Backends that do not expose a decoder cursor
    // may keep the default no-op/zero behavior; editor transport must report
    // that limitation rather than inventing a hardware position.
    virtual void seek(AudioVoiceId, double) {
    }
    virtual double cursor_seconds(AudioVoiceId) const {
        return 0.0;
    }
    virtual bool supports_cursor() const noexcept {
        return false;
    }
    // Looping is a live transport property for editor previews. Backends that
    // cannot mutate an active voice may keep the default no-op behavior; the
    // UI still owns the requested state and will apply it to the next voice.
    virtual void set_loop(AudioVoiceId, bool) {
    }
    virtual void set_volume(AudioVoiceId voice, float volume) = 0;
    virtual void set_pitch(AudioVoiceId voice, float pitch) = 0;
    virtual void set_pan(AudioVoiceId voice, float pan) = 0;
    virtual void set_spatial(AudioVoiceId voice, const AudioPlayParams &params) = 0;
    virtual void set_listener(const AudioListener &listener) = 0;
    virtual void set_bus_volume(AudioBus bus, float volume) = 0;
    virtual void set_bus_muted(AudioBus bus, bool muted) = 0;
    // Effects are optional for backends. The miniaudio backend wires these
    // chains into its realtime node graph; lightweight/null backends may
    // ignore them while retaining the same control surface.
    virtual void set_bus_effects(AudioBus, const std::vector<AudioEffectDesc> &) {
    }
    virtual AudioTrackId create_track(const AudioTrackDesc &desc) = 0;
    virtual void destroy_track(AudioTrackId track) = 0;
    virtual void set_track_volume(AudioTrackId track, float volume) = 0;
    virtual void set_track_muted(AudioTrackId track, bool muted) = 0;
    virtual void set_track_effects(AudioTrackId, const std::vector<AudioEffectDesc> &) {
    }
    virtual AudioTrackSnapshot track_snapshot(AudioTrackId track) const = 0;
    virtual AudioVoiceState state(AudioVoiceId voice) const = 0;
    virtual std::uint32_t collect_finished(AudioVoiceId *output, std::uint32_t capacity) = 0;
    virtual void stop_all(AudioBus bus, Seconds fadeOutSeconds) = 0;
    virtual std::string last_error() const = 0;
    virtual AudioDiagnostics diagnostics() const = 0;
};

class AudioSystem final {
    struct AssetSlot {
        AudioAssetId id{0};
        AudioAssetDesc desc{};
        AudioAssetInfo info{};
        std::uint32_t generation{1};
        bool active{false};
    };
    std::unique_ptr<IAudioBackend> backend_;
    AudioConfig config_{};
    std::vector<AssetSlot> assets_;
    std::array<std::unordered_map<std::filesystem::path, AudioAssetId>, 2> assetIndex_;
    std::vector<std::uint32_t> freeAssets_;
    std::vector<AudioVoiceId> voiceHandles_;
    std::vector<AudioAssetId> voiceAssets_;
    struct VoiceMeta {
        AudioBus bus{};
        AudioTrackId track{};
        std::uint64_t sequence{};
        std::uint8_t priority{};
        bool protect{};
    };
    std::vector<VoiceMeta> voiceMeta_;
    std::uint64_t sequence_{};
    std::uint32_t dropped_{}, stolen_{}, voiceCount_{};
    std::array<AudioBusSnapshot, AudioBusCount> buses_{};
    struct TrackSlot {
        AudioTrackSnapshot snapshot{};
        std::string name{};
        bool active{false};
    };
    std::vector<TrackSlot> tracks_;
    std::vector<AudioVoiceId> finishedVoices_;
    std::uint32_t assetCount_{0};
    std::uint32_t trackCount_{0};
    bool initialized_{false};
    std::string lastError_;

    std::filesystem::path resolve_path(const std::filesystem::path &path) const;
    void forget_finished_voices();

  public:
    explicit AudioSystem(std::unique_ptr<IAudioBackend> backend, AudioConfig config = {});
    ~AudioSystem();
    AudioSystem(const AudioSystem &) = delete;
    AudioSystem &operator=(const AudioSystem &) = delete;
    AudioSystem(AudioSystem &&) noexcept = default;
    AudioSystem &operator=(AudioSystem &&) noexcept = default;

    bool initialize();
    void shutdown();
    void update(Seconds dt);

    AudioAssetId load(const AudioAssetDesc &asset);
    AudioAssetId load(std::filesystem::path path, bool streaming = false);
    AudioAssetId load_pcm(AudioPcmBuffer pcm);
    void unload(AudioAssetId asset);
    bool is_loaded(AudioAssetId asset) const noexcept;
    AudioAssetInfo asset_info(AudioAssetId asset) const noexcept;
    std::size_t asset_count() const noexcept {
        return assetCount_;
    }

    AudioVoiceId play(AudioAssetId asset, const AudioPlayParams &params = {});
    AudioVoiceId play(std::filesystem::path path, const AudioPlayParams &params = {});
    void stop(AudioVoiceId voice, Seconds fadeOutSeconds = 0.0f);
    void pause(AudioVoiceId voice);
    void resume(AudioVoiceId voice);
    void seek(AudioVoiceId voice, double seconds);
    double cursor_seconds(AudioVoiceId voice) const;
    bool supports_cursor() const noexcept;
    void set_loop(AudioVoiceId voice, bool enabled);
    void stop_all(AudioBus bus = AudioBus::Master, Seconds fadeOutSeconds = 0.0f);
    AudioVoiceState state(AudioVoiceId voice) const;
    bool is_playing(AudioVoiceId voice) const;
    void set_volume(AudioVoiceId voice, float volume);
    void set_pitch(AudioVoiceId voice, float pitch);
    void set_pan(AudioVoiceId voice, float pan);
    void set_spatial(AudioVoiceId voice, const AudioPlayParams &params);

    void set_listener(const AudioListener &listener);
    void set_bus_volume(AudioBus bus, float volume);
    void set_bus_muted(AudioBus bus, bool muted);
    void set_bus_effects(AudioBus bus, std::vector<AudioEffectDesc> effects);
    bool try_set_bus_effects(AudioBus bus, std::vector<AudioEffectDesc> effects);
    bool set_bus_solo(AudioBus bus, bool solo);
    bool set_track_solo(AudioTrackId track, bool solo);
    bool try_set_track_effects(AudioTrackId track, std::vector<AudioEffectDesc> effects);

    // Capture and edit on the control thread. Apply requires the same set of live track IDs.
    bool supports_mixing() const noexcept;
    AudioMixSnapshot mix_snapshot() const;
    bool apply_mix(AudioMixSnapshot snapshot, std::uint32_t rampFrames = 128);
    AudioMeter bus_meter(AudioBus bus) const noexcept;
    AudioMeter track_meter(AudioTrackId track) const noexcept;
    // Only available on a device-free miniaudio engine (startDevice=false).
    bool render_offline(AudioRealtimeBuffer output);
    AudioTrackId create_track(AudioTrackDesc desc = {});
    void destroy_track(AudioTrackId track);
    void set_track_volume(AudioTrackId track, float volume);
    void set_track_muted(AudioTrackId track, bool muted);
    void set_track_effects(AudioTrackId track, std::vector<AudioEffectDesc> effects);
    AudioTrackSnapshot track_snapshot(AudioTrackId track) const;
    AudioBusSnapshot bus_snapshot(AudioBus bus) const;
    AudioDiagnostics diagnostics() const noexcept;

    bool initialized() const noexcept {
        return initialized_;
    }
    const std::string &last_error() const noexcept {
        return lastError_;
    }
    const AudioConfig &config() const noexcept {
        return config_;
    }
};

std::unique_ptr<IAudioBackend> create_audio_backend();
std::unique_ptr<IAudioBackend> create_null_audio_backend();
} // namespace shinkou::audio
