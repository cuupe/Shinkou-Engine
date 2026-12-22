#include "shinkou/audio/AudioSystem.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <stdexcept>

#if defined(SHINKOU_WITH_MINIAUDIO)
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>
#endif

namespace shinkou::audio {
namespace {
void advance(std::uint32_t &generation) noexcept {
    generation = generation % AudioHandleGenerationMask + 1;
}

float finite(float value, float fallback = 0) noexcept {
    return std::isfinite(value) ? value : fallback;
}
float volume(float v) noexcept {
    return std::clamp(finite(v), 0.0f, 1.0f);
}

#if defined(SHINKOU_WITH_MINIAUDIO)
// Shinkou looks towards +Z, miniaudio's default listener towards -Z.
math::Vec3 device_vector(math::Vec3 v) noexcept {
    return {finite(v.x), finite(v.y), -finite(v.z)};
}
math::Vec3 direction(math::Vec3 v, math::Vec3 fallback) noexcept {
    const auto n = math::Normalize(device_vector(v));
    return math::LengthSquared(n) > 0 ? n : fallback;
}

struct MixNode {
    ma_node_base base{};
    AudioMixer *mixer{};
    std::uint32_t count{}, channels{};
    std::atomic<std::uint64_t> underruns{0};
};

void mix_process(ma_node *base, const float **inputs, ma_uint32 *inputFrames, float **outputs,
                 ma_uint32 *frames) noexcept {
    auto &node = *reinterpret_cast<MixNode *>(base);
    if (!outputs || !outputs[0]) {
        *frames = *inputFrames = 0;
        return;
    }
    // Continuous processing supplies zero-padded inputs even when all sources end.
    if ((inputs && *inputFrames < *frames) ||
        !node.mixer->process(inputs, node.count, outputs[0], *frames)) {
        std::fill_n(outputs[0], std::size_t(*frames) * node.channels, 0.0f);
        node.underruns.fetch_add(1, std::memory_order_relaxed);
    }
    *inputFrames = std::min(*inputFrames, *frames);
}
// This miniaudio version retains cachedFrameCountIn on the null-input path
// for a multi-input node. Always consume the padded block so that the next
// pull reads newly attached voices after an idle period.
const ma_node_vtable mixVtable{mix_process, nullptr, MA_NODE_BUS_COUNT_UNKNOWN, 1,
    MA_NODE_FLAG_CONTINUOUS_PROCESSING};
#endif

// The silent backend shares control logic, handle lifetime and validation with
// the device backend. It never invents a decoder position or a device clock.
class PlaybackBackend final : public IAudioBackend {
    struct Voice {
        std::uint32_t generation{1};
        AudioVoiceState state{AudioVoiceState::Invalid};
        AudioPlayParams params{};
#if defined(SHINKOU_WITH_MINIAUDIO)
        ma_sound sound{};
        ma_resource_manager_data_source source{};
        ma_audio_buffer_ref memory{};
        std::shared_ptr<const AudioPcmBuffer> pcm;
        bool fading{}, virtualized{};
        double virtualCursor{}, duration{};
        ma_uint64 virtualFrame{};
#endif
    };
    struct Track {
        std::uint32_t generation{1};
        std::string name;
    };
    std::vector<Voice> voices_;
    std::vector<Track> tracks_;
    std::vector<std::uint32_t> freeVoices_, freeTracks_;
    std::unique_ptr<AudioMixer> mixer_;
    AudioConfig config_;
    AudioListener listener_;
    std::string error_;
    bool silent_;
#if defined(SHINKOU_WITH_MINIAUDIO)
    ma_engine engine_{};
    MixNode node_{};
    bool engineReady_{}, nodeReady_{};

    bool open_engine() {
        const auto count = config_.maxTracks + AudioBusCount;
        if (count > MA_MAX_NODE_BUS_COUNT)
            return fail("miniaudio supports at most 248 simultaneous track inputs");
        auto config = ma_engine_config_init();
        config.noDevice = config_.startDevice ? MA_FALSE : MA_TRUE;
        config.noAutoStart = MA_TRUE; // Publish the complete graph before starting the device.
        config.channels = config_.outputChannels;
        config.sampleRate = config_.mixFormat.sampleRate;
        config.periodSizeInFrames = config_.audioThreadBufferFrames;
        config.defaultVolumeSmoothTimeInPCMFrames = config_.mixerRampFrames;
        const auto result = ma_engine_init(&config, &engine_);
        if (result != MA_SUCCESS)
            return fail(std::string("audio engine initialization failed: ") + ma_result_description(result));
        engineReady_ = true;
        node_.count = static_cast<std::uint32_t>(count);
        node_.channels = config.channels;
        node_.mixer = mixer_.get();
        node_.underruns.store(0);
        std::array<ma_uint32, MA_MAX_NODE_BUS_COUNT> channels{};
        channels.fill(config.channels);
        auto nodeConfig = ma_node_config_init();
        nodeConfig.vtable = &mixVtable;
        nodeConfig.inputBusCount = node_.count;
        nodeConfig.pInputChannels = channels.data();
        nodeConfig.pOutputChannels = &node_.channels;
        if (ma_node_init(ma_engine_get_node_graph(&engine_), &nodeConfig, nullptr, &node_.base) != MA_SUCCESS)
            return fail("audio mixer node initialization failed");
        nodeReady_ = true;
        if (ma_node_attach_output_bus(&node_.base, 0, ma_engine_get_endpoint(&engine_), 0) != MA_SUCCESS)
            return fail("master output connection failed");
        if (config_.startDevice && ma_engine_start(&engine_) != MA_SUCCESS)
            return fail("audio playback device failed to start");
        return true;
    }

    static void release_source(Voice &v) {
        if (v.pcm) {
            ma_audio_buffer_ref_uninit(&v.memory);
            v.pcm.reset();
        } else {
            ma_resource_manager_data_source_uninit(&v.source);
        }
    }

    bool init_source(Voice &v, const AudioAssetDesc &asset) {
        const auto &p = v.params;
        if (asset.pcm) {
            // Every voice has its own playback cursor. Keep the samples alive
            // until the audio node is detached, even if the asset was unloaded.
            const auto &pcm = *asset.pcm;
            if (!pcm.valid() || pcm.samples.empty() || pcm.format.channels > MaxAudioChannels ||
                pcm.format.sampleRate != config_.mixFormat.sampleRate ||
                p.loopEndFrame > pcm.frame_count() ||
                ma_audio_buffer_ref_init(ma_format_f32, pcm.format.channels, pcm.samples.data(),
                                         pcm.frame_count(), &v.memory) != MA_SUCCESS)
                return fail("invalid in-memory audio source or loop range");
            v.pcm = asset.pcm;
            v.memory.sampleRate = pcm.format.sampleRate;
            if (p.loopEndFrame && ma_data_source_set_loop_point_in_pcm_frames(
                    &v.memory, p.loopBeginFrame, p.loopEndFrame) != MA_SUCCESS) {
                release_source(v);
                return fail("invalid memory audio loop points");
            }
            return true;
        }
        // Keep the source in the voice pool. Let the resource manager see
        // loop points before filling stream pages, without truncating the intro.
        auto source = ma_resource_manager_data_source_config_init();
#ifdef _WIN32
        source.pFilePathW = asset.path.c_str();
#else
        source.pFilePath = asset.path.c_str();
#endif
        source.flags = MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_WAIT_INIT |
            ((asset.streaming || p.streaming) ? MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_STREAM
                                             : MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_DECODE);
        source.isLooping = p.loop;
        if (p.loopEndFrame) {
            source.loopPointBegInPCMFrames = p.loopBeginFrame;
            source.loopPointEndInPCMFrames = p.loopEndFrame;
        }
        const auto loaded = ma_resource_manager_data_source_init_ex(
            ma_engine_get_resource_manager(&engine_), &source, &v.source);
        if (loaded != MA_SUCCESS)
            return fail(std::string("audio load failed: ") + ma_result_description(loaded));
        ma_uint64 length{};
        if (p.loopEndFrame &&
            ma_data_source_get_length_in_pcm_frames(&v.source, &length) == MA_SUCCESS &&
            length && p.loopEndFrame > length) {
            ma_resource_manager_data_source_uninit(&v.source);
            return fail("audio loop interval exceeds decoded length");
        }
        return true;
    }

    bool init_sound(Voice &v, const AudioAssetDesc &asset) {
        if (!init_source(v, asset))
            return false;
        const auto &p = v.params;
        auto sc = ma_sound_config_init_2(&engine_);
        sc.pDataSource = v.pcm ? static_cast<ma_data_source *>(&v.memory)
                               : static_cast<ma_data_source *>(&v.source);
        sc.pInitialAttachment = &node_.base;
        sc.initialAttachmentInputBusIndex = p.track
            ? static_cast<ma_uint32>(AudioBusCount + audio_handle_index(p.track))
            : static_cast<ma_uint32>(p.bus);
        sc.isLooping = p.loop;
        auto &sound = v.sound;
        const auto result = ma_sound_init_ex(&engine_, &sc, &sound);
        if (result != MA_SUCCESS) {
            release_source(v);
            return fail(std::string("audio voice setup failed: ") + ma_result_description(result));
        }
        v.fading = v.virtualized = false;
        v.duration = 0;
        ma_sound_set_volume(&sound, volume(p.volume));
        ma_sound_set_pitch(&sound, p.pitch);
        ma_sound_set_pan(&sound, std::clamp(finite(p.pan), -1.0f, 1.0f));
        spatial(sound, p);
        if (p.startFrame)
            ma_sound_set_start_time_in_pcm_frames(&sound, p.startFrame);
        if (p.fadeInSeconds > 0)
            ma_sound_set_fade_in_pcm_frames(&sound, 0, 1, fade_frames(p.fadeInSeconds));
        if (!p.startPaused && ma_sound_start(&sound) != MA_SUCCESS) {
            ma_sound_uninit(&sound);
            release_source(v);
            return fail("audio voice start failed");
        }
        return true;
    }
    ma_uint64 fade_frames(float seconds) const noexcept {
        return static_cast<ma_uint64>(std::clamp(finite(seconds), 0.0f, 86400.0f) *
                                      double(config_.mixFormat.sampleRate));
    }

    static void spatial(ma_sound &sound, const AudioPlayParams &p) noexcept {
        ma_sound_set_spatialization_enabled(&sound, p.spatialized);
        if (!p.spatialized)
            return;
        const auto pos = device_vector(p.position);
        const auto velocity = device_vector(p.velocity);
        const auto dir = direction(p.direction, {0, 0, -1});
        const float minimum = std::clamp(finite(p.minDistance, 1), 0.001f, 1.0e6f);
        const float maximum = std::clamp(finite(p.maxDistance, 100),
            minimum + std::max(0.001f, minimum * 1e-6f), 1.0e7f);
        ma_sound_set_position(&sound, pos.x, pos.y, pos.z);
        ma_sound_set_velocity(&sound, velocity.x, velocity.y, velocity.z);
        ma_sound_set_direction(&sound, dir.x, dir.y, dir.z);
        ma_sound_set_min_distance(&sound, minimum);
        ma_sound_set_max_distance(&sound, maximum);
        ma_sound_set_rolloff(&sound, std::clamp(finite(p.rolloff, 1), 0.0f, 100.0f));
        ma_sound_set_doppler_factor(&sound, std::clamp(finite(p.dopplerFactor, 1), 0.0f, 8.0f));
        const float inner = std::clamp(finite(p.innerConeRadians, math::TwoPi), 0.0f, math::TwoPi);
        ma_sound_set_cone(&sound, inner, std::clamp(finite(p.outerConeRadians, math::TwoPi),
                          inner, math::TwoPi), volume(p.outerConeGain));
        const auto model = p.attenuation == AudioAttenuation::None ? ma_attenuation_model_none :
            p.attenuation == AudioAttenuation::Linear ? ma_attenuation_model_linear :
            p.attenuation == AudioAttenuation::Exponential ? ma_attenuation_model_exponential :
            ma_attenuation_model_inverse;
        ma_sound_set_attenuation_model(&sound, model);
    }

    static void seek_sound(Voice &v, double seconds) {
        ma_uint32 rate{};
        if (ma_sound_get_data_format(&v.sound, nullptr, nullptr, &rate, nullptr, 0) == MA_SUCCESS && rate)
            ma_sound_seek_to_pcm_frame(&v.sound, static_cast<ma_uint64>(std::min(seconds, 1e9) * rate));
    }
    void update_distance(Voice &v, ma_uint64 now) {
        const auto &p = v.params;
        if (v.state != AudioVoiceState::Playing || v.fading || now < p.startFrame)
            return;
        const float distance = math::LengthSquared(p.position - listener_.position);
        const bool distant = p.spatialized && p.virtualizeBeyondMaxDistance &&
            p.maxDistance > 0 && distance > p.maxDistance * p.maxDistance;
        if (v.virtualized) {
            v.virtualCursor += double(now - v.virtualFrame) * p.pitch / config_.mixFormat.sampleRate;
            v.virtualFrame = now;
            if (v.virtualCursor >= v.duration) {
                if (!p.loop) {
                    v.state = AudioVoiceState::Finished;
                    return;
                }
                v.virtualCursor = std::fmod(v.virtualCursor, v.duration);
            }
            if (!distant) {
                seek_sound(v, v.virtualCursor);
                ma_sound_start(&v.sound);
                v.virtualized = false;
            }
        } else if (distant && !p.loopEndFrame && !ma_sound_at_end(&v.sound)) {
            float duration{}, cursor{};
            if (ma_sound_get_length_in_seconds(&v.sound, &duration) != MA_SUCCESS ||
                !std::isfinite(duration) || duration <= 0 ||
                ma_sound_get_cursor_in_seconds(&v.sound, &cursor) != MA_SUCCESS)
                return;
            ma_sound_stop(&v.sound);
            v.virtualized = true;
            v.duration = duration;
            v.virtualCursor = finite(cursor);
            v.virtualFrame = now;
        }
    }
#endif
    bool fail(std::string error) {
        error_ = std::move(error);
        return false;
    }
    const Voice *voice(AudioVoiceId id) const {
        const auto i = audio_handle_index(id);
        return i < voices_.size() && voices_[i].generation == audio_handle_generation(id) &&
            voices_[i].state != AudioVoiceState::Invalid ? &voices_[i] : nullptr;
    }
    Voice *voice(AudioVoiceId id) {
        return const_cast<Voice *>(std::as_const(*this).voice(id));
    }
    void release(std::uint32_t i) {
        auto &v = voices_[i];
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_) {
            ma_sound_uninit(&v.sound);
            release_source(v);
        }
#endif
        v.state = AudioVoiceState::Invalid;
        advance(v.generation);
        freeVoices_.push_back(i);
    }
    bool commit(AudioMixSnapshot mix, std::uint32_t ramp) {
        if (!mixer_->publish(std::move(mix), ramp))
            return fail(mixer_->last_error());
        return true;
    }
    template<class Edit> void edit(AudioBus bus, AudioTrackId track, Edit modify) {
        if (!mixer_ || bus >= AudioBus::Count)
            return;
        auto mix = mixer_->snapshot();
        auto *t = track ? mix.find_track(track) : nullptr;
        if (track && !t)
            return;
        modify(t ? t->strip : mix.buses[static_cast<std::size_t>(bus)]);
        commit(std::move(mix), config_.mixerRampFrames);
    }

  public:
    explicit PlaybackBackend(bool silent) : silent_(silent) {}
    ~PlaybackBackend() override { shutdown(); }

    bool initialize(const AudioConfig &config) override {
        if (mixer_)
            return true;
        config_ = config;
        error_.clear();
        config_.maxTracks = std::clamp(config.maxTracks, 1u, AudioHandleIndexMask);
        config_.maxVoices = std::clamp(config.maxVoices, 1u, AudioHandleIndexMask);
        auto format = config.mixFormat;
        format.channels = config.outputChannels;
        format.sampleFormat = AudioSampleFormat::Float32;
        try {
            mixer_ = std::make_unique<AudioMixer>(format, config_.maxTracks,
                config.audioThreadBufferFrames, config.enableMeters);
            voices_.resize(config_.maxVoices);
            tracks_.resize(config_.maxTracks);
            freeVoices_.reserve(voices_.size());
            freeTracks_.reserve(tracks_.size());
        } catch (const std::exception &e) {
            mixer_.reset();
            return fail(e.what());
        }
        for (auto i = config_.maxVoices; i; --i)
            freeVoices_.push_back(i - 1);
        for (auto i = config_.maxTracks; i; --i)
            freeTracks_.push_back(i - 1);
        listener_ = {};
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_ && !open_engine()) {
            shutdown();
            return false;
        }
#endif
        return true;
    }
    void shutdown() override {
        if (!mixer_)
            return;
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (engineReady_ && config_.startDevice)
            ma_engine_stop(&engine_);
#endif
        for (std::uint32_t i = 0; i < voices_.size(); ++i)
            if (voices_[i].state != AudioVoiceState::Invalid)
                release(i);
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (nodeReady_)
            ma_node_uninit(&node_.base, nullptr);
        if (engineReady_)
            ma_engine_uninit(&engine_);
        engineReady_ = nodeReady_ = false;
#endif
        for (auto &t : tracks_) {
            advance(t.generation);
            t.name.clear();
        }
        freeTracks_.clear();
        freeVoices_.clear();
        mixer_.reset();
    }
    void update(Seconds) override {
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (engineReady_) {
            const auto frame = ma_engine_get_time_in_pcm_frames(&engine_);
            for (auto &v : voices_)
                if (v.params.virtualizeBeyondMaxDistance || v.virtualized)
                    update_distance(v, frame);
        }
#endif
    }
    AudioAssetInfo inspect_asset(const AudioAssetDesc &asset) const override {
        AudioAssetInfo info;
        info.streaming = asset.streaming;
#if defined(SHINKOU_WITH_MINIAUDIO)
        ma_decoder decoder{};
        if (silent_)
            return info;
#ifdef _WIN32
        const auto result = ma_decoder_init_file_w(asset.path.c_str(), nullptr, &decoder);
#else
        const auto result = ma_decoder_init_file(asset.path.c_str(), nullptr, &decoder);
#endif
        if (result != MA_SUCCESS)
            return info;
        ma_uint64 frames{};
        ma_decoder_get_data_format(&decoder, nullptr, &info.channels, &info.sampleRate, nullptr, 0);
        if (info.sampleRate && ma_decoder_get_length_in_pcm_frames(&decoder, &frames) == MA_SUCCESS && frames) {
            info.durationSeconds = double(frames) / info.sampleRate;
            info.durationKnown = true;
        }
        info.seekable = true;
        ma_decoder_uninit(&decoder);
#endif
        return info;
    }
    bool supports_pcm_assets() const noexcept override { return true; }
    bool preload(const AudioAssetDesc &asset) override {
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_ && !asset.streaming) {
            auto *manager = ma_engine_get_resource_manager(&engine_);
#ifdef _WIN32
            auto result = ma_resource_manager_register_file_w(manager, asset.path.c_str(),
#else
            auto result = ma_resource_manager_register_file(manager, asset.path.c_str(),
#endif
                MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_DECODE);
            if (result != MA_SUCCESS)
                return fail("failed to preload decoded audio");
        }
#else
        (void)asset;
#endif
        return true;
    }
    void release_asset(const AudioAssetDesc &asset) override {
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (engineReady_ && asset.preload && !asset.streaming) {
            auto *manager = ma_engine_get_resource_manager(&engine_);
#ifdef _WIN32
            ma_resource_manager_unregister_file_w(manager, asset.path.c_str());
#else
            ma_resource_manager_unregister_file(manager, asset.path.c_str());
#endif
        }
#else
        (void)asset;
#endif
    }

    AudioVoiceId play(const AudioAssetDesc &asset, const AudioPlayParams &p) override {
        if (!mixer_ || freeVoices_.empty() || p.bus >= AudioBus::Count ||
            (p.track && !mixer_->snapshot().find_track(p.track)) ||
            (p.loopEndFrame && p.loopEndFrame <= p.loopBeginFrame)) {
            fail("invalid voice route, loop region or exhausted voice pool");
            return 0;
        }
        const auto i = freeVoices_.back();
        auto &v = voices_[i];
        v.params = p;
        v.params.pitch = std::clamp(finite(p.pitch, 1), 0.01f, 8.0f);
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_ && !init_sound(v, asset))
            return 0;
#else
        (void)asset;
#endif
        freeVoices_.pop_back();
        v.state = p.startPaused ? AudioVoiceState::Paused : AudioVoiceState::Playing;
        return make_audio_handle(i, v.generation);
    }
    void stop(AudioVoiceId id, Seconds fade) override {
        auto *v = voice(id);
        if (!v)
            return;
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_) {
            const auto frames = fade_frames(fade);
            if (frames && !v->virtualized && ma_sound_is_playing(&v->sound) &&
                ma_sound_stop_with_fade_in_pcm_frames(&v->sound, frames) == MA_SUCCESS) {
                v->fading = true;
                return;
            }
            ma_sound_stop(&v->sound);
        }
#else
        (void)fade;
#endif
        v->state = AudioVoiceState::Stopped;
    }
    void pause(AudioVoiceId id) override {
        auto *v = voice(id);
        if (!v || state(id) != AudioVoiceState::Playing)
            return;
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_) {
            if (v->fading) {
                stop(id, 0);
                return;
            }
            ma_sound_stop(&v->sound);
        }
#endif
        v->state = AudioVoiceState::Paused;
    }
    void resume(AudioVoiceId id) override {
        auto *v = voice(id);
        if (!v || v->state != AudioVoiceState::Paused)
            return;
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_) {
            if (v->virtualized)
                v->virtualFrame = ma_engine_get_time_in_pcm_frames(&engine_);
            else if (ma_sound_start(&v->sound) != MA_SUCCESS)
                return;
        }
#endif
        v->state = AudioVoiceState::Playing;
    }
    bool supports_cursor() const noexcept override { return !silent_; }
    void seek(AudioVoiceId id, double seconds) override {
#if defined(SHINKOU_WITH_MINIAUDIO)
        auto *v = voice(id);
        if (!silent_ && v && std::isfinite(seconds) && seconds >= 0) {
            if (v->virtualized) {
                v->virtualCursor = seconds;
                v->virtualFrame = ma_engine_get_time_in_pcm_frames(&engine_);
            } else
                seek_sound(*v, seconds);
        }
#else
        (void)id;
        (void)seconds;
#endif
    }
    double cursor_seconds(AudioVoiceId id) const override {
#if defined(SHINKOU_WITH_MINIAUDIO)
        const auto *v = voice(id);
        if (!silent_ && v) {
            if (v->virtualized)
                return v->virtualCursor;
            float cursor{};
            if (ma_sound_get_cursor_in_seconds(const_cast<ma_sound *>(&v->sound), &cursor) == MA_SUCCESS)
                return finite(cursor);
        }
#else
        (void)id;
#endif
        return 0;
    }
    void set_loop(AudioVoiceId id, bool value) override {
        if (auto *v = voice(id)) {
            v->params.loop = value;
#if defined(SHINKOU_WITH_MINIAUDIO)
            if (!silent_)
                ma_sound_set_looping(&v->sound, value);
#endif
        }
    }
    void set_volume(AudioVoiceId id, float value) override {
        if (auto *v = voice(id)) {
            v->params.volume = volume(value);
#if defined(SHINKOU_WITH_MINIAUDIO)
            if (!silent_)
                ma_sound_set_volume(&v->sound, v->params.volume);
#endif
        }
    }
    void set_pitch(AudioVoiceId id, float value) override {
        if (auto *v = voice(id)) {
            v->params.pitch = std::clamp(finite(value, 1), 0.01f, 8.0f);
#if defined(SHINKOU_WITH_MINIAUDIO)
            if (!silent_)
                ma_sound_set_pitch(&v->sound, v->params.pitch);
#endif
        }
    }
    void set_pan(AudioVoiceId id, float value) override {
        if (auto *v = voice(id)) {
            v->params.pan = std::clamp(finite(value), -1.0f, 1.0f);
#if defined(SHINKOU_WITH_MINIAUDIO)
            if (!silent_)
                ma_sound_set_pan(&v->sound, v->params.pan);
#endif
        }
    }
    void set_spatial(AudioVoiceId id, const AudioPlayParams &p) override {
        if (auto *v = voice(id)) {
            v->params.position = p.position;
            v->params.spatialized = p.spatialized;
            v->params.maxDistance = p.maxDistance;
            v->params.virtualizeBeyondMaxDistance = p.virtualizeBeyondMaxDistance;
#if defined(SHINKOU_WITH_MINIAUDIO)
            if (!silent_)
                spatial(v->sound, p);
#endif
        }
    }
    void set_listener(const AudioListener &listener) override {
        listener_ = listener;
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!engineReady_)
            return;
        const auto pos = device_vector(listener.position);
        const auto f = direction(listener.forward, {0, 0, -1});
        auto up = direction(listener.up, {0, 1, 0});
        if (std::abs(math::Dot(up, f)) > 0.9999f)
            up = std::abs(f.y) < 0.9f ? math::Vec3{0, 1, 0} : math::Vec3{1, 0, 0};
        const auto velocity = device_vector(listener.velocity);
        ma_engine_listener_set_position(&engine_, 0, pos.x, pos.y, pos.z);
        ma_engine_listener_set_direction(&engine_, 0, f.x, f.y, f.z);
        ma_engine_listener_set_world_up(&engine_, 0, up.x, up.y, up.z);
        ma_engine_listener_set_velocity(&engine_, 0, velocity.x, velocity.y, velocity.z);
#endif
    }
    const AudioMixer *mixer() const noexcept override { return mixer_.get(); }

    bool apply_mix(AudioMixSnapshot mix, std::uint32_t ramp) override {
        if (!mixer_ || mix.tracks.size() != mixer_->snapshot().tracks.size())
            return fail("mix track set has changed");
        for (const auto &track : mix.tracks)
            if (!mixer_->snapshot().find_track(track.track))
                return fail("stale mix track");
        return commit(std::move(mix), ramp);
    }
    bool render_offline(float *out, std::uint32_t frames) override {
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!engineReady_ || config_.startDevice || !out)
            return false;
        ma_uint64 read{};
        if (ma_engine_read_pcm_frames(&engine_, out, frames, &read) != MA_SUCCESS || read != frames)
            return fail("short read in offline audio rendering");
        return true;
#else
        (void)out;
        (void)frames;
        return false;
#endif
    }
    void set_bus_volume(AudioBus bus, float value) override {
        edit(bus, 0, [value](auto &s) { s.volume = volume(value); });
    }
    void set_bus_muted(AudioBus bus, bool value) override {
        edit(bus, 0, [value](auto &s) { s.muted = value; });
    }
    void set_bus_effects(AudioBus bus, const std::vector<AudioEffectDesc> &effects) override {
        edit(bus, 0, [&](auto &s) { s.effects = effects; });
    }

    AudioTrackId create_track(const AudioTrackDesc &desc) override {
        if (!mixer_ || freeTracks_.empty() || desc.bus >= AudioBus::Count) {
            fail("invalid track bus or exhausted track pool");
            return 0;
        }
        const auto i = freeTracks_.back();
        auto &track = tracks_[i];
        const auto id = make_audio_handle(i, track.generation);
        auto mix = mixer_->snapshot();
        mix.tracks.push_back({id, desc.bus, {volume(desc.volume), desc.muted}});
        if (!commit(std::move(mix), config_.mixerRampFrames))
            return 0;
        track.name = desc.name;
        freeTracks_.pop_back();
        return id;
    }
    void destroy_track(AudioTrackId id) override {
        if (!mixer_ || !mixer_->snapshot().find_track(id))
            return;
        auto mix = mixer_->snapshot();
        auto detach = [id](AudioMixStrip &strip) {
            if (strip.sidechain.track == id)
                strip.sidechain = {AudioBus::Count, 0};
            auto &sends = strip.sends;
            sends.erase(std::remove_if(sends.begin(), sends.end(),
                        [id](const auto &s) { return s.target.track == id; }), sends.end());
        };
        for (auto &bus : mix.buses)
            detach(bus);
        for (auto &track : mix.tracks)
            detach(track.strip);
        mix.tracks.erase(std::remove_if(mix.tracks.begin(), mix.tracks.end(),
                         [id](const auto &t) { return t.track == id; }), mix.tracks.end());
        for (std::uint32_t i = 0; i < voices_.size(); ++i)
            if (voices_[i].state != AudioVoiceState::Invalid && voices_[i].params.track == id)
                release(i);
        if (!commit(std::move(mix), config_.mixerRampFrames))
            return;
        const auto index = audio_handle_index(id);
        tracks_[index].name.clear();
        advance(tracks_[index].generation);
        freeTracks_.push_back(index);
    }
    void set_track_volume(AudioTrackId id, float value) override {
        if (id)
            edit(AudioBus::Master, id, [value](auto &s) { s.volume = volume(value); });
    }
    void set_track_muted(AudioTrackId id, bool value) override {
        if (id)
            edit(AudioBus::Master, id, [value](auto &s) { s.muted = value; });
    }
    void set_track_effects(AudioTrackId id, const std::vector<AudioEffectDesc> &effects) override {
        if (id)
            edit(AudioBus::Master, id, [&](auto &s) { s.effects = effects; });
    }
    AudioTrackSnapshot track_snapshot(AudioTrackId id) const override {
        auto *track = mixer_ ? mixer_->snapshot().find_track(id) : nullptr;
        if (!track)
            return {};
        AudioTrackSnapshot result{id, tracks_[audio_handle_index(id)].name, track->bus,
                                  track->strip.volume, track->strip.muted, 0};
        for (std::uint32_t i = 0; i < voices_.size(); ++i)
            if (voices_[i].params.track == id &&
                state(make_audio_handle(i, voices_[i].generation)) == AudioVoiceState::Playing)
                ++result.activeVoices;
        return result;
    }
    AudioVoiceState state(AudioVoiceId id) const override {
        const auto *v = voice(id);
        if (!v)
            return AudioVoiceState::Invalid;
#if defined(SHINKOU_WITH_MINIAUDIO)
        if (!silent_ && v->state == AudioVoiceState::Playing && !v->virtualized) {
            if (ma_sound_at_end(&v->sound))
                return AudioVoiceState::Finished;
            if (v->fading && !ma_sound_is_playing(&v->sound))
                return AudioVoiceState::Stopped;
        }
#endif
        return v->state;
    }
    std::uint32_t collect_finished(AudioVoiceId *output, std::uint32_t capacity) override {
        std::uint32_t count = 0;
        for (std::uint32_t i = 0; i < voices_.size() && count < capacity; ++i) {
            const auto id = make_audio_handle(i, voices_[i].generation);
            const auto s = state(id);
            if (s == AudioVoiceState::Finished || s == AudioVoiceState::Stopped) {
                release(i);
                if (output)
                    output[count] = id;
                ++count;
            }
        }
        return count;
    }
    void stop_all(AudioBus bus, Seconds fade) override {
        if (!mixer_)
            return;
        for (std::uint32_t i = 0; i < voices_.size(); ++i) {
            const auto &v = voices_[i];
            if (v.state == AudioVoiceState::Invalid)
                continue;
            auto *track = v.params.track ? mixer_->snapshot().find_track(v.params.track) : nullptr;
            if (bus == AudioBus::Master || bus == (track ? track->bus : v.params.bus))
                stop(make_audio_handle(i, v.generation), fade);
        }
    }
    std::string last_error() const override { return error_; }
    AudioDiagnostics diagnostics() const override {
        AudioDiagnostics d;
        for (const auto &v : voices_) {
            if (v.state == AudioVoiceState::Invalid)
                continue;
            ++d.activeVoices;
#if defined(SHINKOU_WITH_MINIAUDIO)
            d.virtualVoices += v.virtualized;
#endif
        }
#if defined(SHINKOU_WITH_MINIAUDIO)
        d.underruns = node_.underruns.load(std::memory_order_relaxed);
#endif
        if (mixer_) {
            const auto stats = mixer_->stats();
            d.mixedFrames = stats.frames;
            d.mixCpuMilliseconds = stats.cpuMilliseconds;
            d.maxMixCpuMilliseconds = stats.maxCpuMilliseconds;
            d.overBudgetBlocks = stats.overBudgetBlocks;
            d.rejectedGraphs = stats.rejectedGraphs;
        }
        return d;
    }
};
} // namespace

std::unique_ptr<IAudioBackend> create_null_audio_backend() {
    return std::make_unique<PlaybackBackend>(true);
}
std::unique_ptr<IAudioBackend> create_audio_backend() {
#if defined(SHINKOU_WITH_MINIAUDIO)
    return std::make_unique<PlaybackBackend>(false);
#else
    return create_null_audio_backend();
#endif
}
} // namespace shinkou::audio
