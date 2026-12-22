#include "shinkou/audio/AudioSystem.h"

#include <algorithm>
#include <cmath>

namespace shinkou::audio {
namespace {
std::uint32_t clamp_pool_size(std::uint32_t value) {
    return std::clamp(value, 1u, AudioHandleIndexMask);
}

AudioAssetInfo normalize_asset_info(AudioAssetInfo info, const AudioAssetDesc &desc) noexcept {
    info.streaming = desc.streaming;
    if (!info.durationKnown || !std::isfinite(info.durationSeconds) ||
        info.durationSeconds <= 0.0) {
        info.durationKnown = false;
        info.durationSeconds = 0.0;
    }
    return info;
}

float unit_volume(float value) {
    return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
}
} // namespace

AudioSystem::AudioSystem(std::unique_ptr<IAudioBackend> backend, AudioConfig config)
    : backend_(std::move(backend)), config_(std::move(config)) {
    config_.maxVoices = clamp_pool_size(config_.maxVoices);
    config_.maxAssets = clamp_pool_size(config_.maxAssets);
    config_.maxTracks = clamp_pool_size(config_.maxTracks);
    config_.mixFormat.channels = config_.outputChannels;
    config_.mixFormat.sampleFormat = AudioSampleFormat::Float32;
    switch (config_.outputChannels) {
    case 1: config_.mixFormat.layout = AudioChannelLayout::Mono; break;
    case 2: config_.mixFormat.layout = AudioChannelLayout::Stereo; break;
    case 4:
        if (config_.mixFormat.layout != AudioChannelLayout::AmbisonicBFormat)
            config_.mixFormat.layout = AudioChannelLayout::Quad;
        break;
    case 6: config_.mixFormat.layout = AudioChannelLayout::FivePointOne; break;
    case 8: config_.mixFormat.layout = AudioChannelLayout::SevenPointOne; break;
    default: config_.mixFormat.layout = AudioChannelLayout::Custom; break;
    }
    const auto assetCapacity = config_.maxAssets;
    assets_.resize(assetCapacity);
    freeAssets_.reserve(assetCapacity);
    for (std::uint32_t i = 0; i < assetCapacity; ++i)
        freeAssets_.push_back(assetCapacity - i - 1u);
    const auto voiceCapacity = config_.maxVoices;
    voiceMeta_.resize(voiceCapacity);
    voiceHandles_.assign(voiceCapacity, 0);
    voiceAssets_.assign(voiceCapacity, 0);
    finishedVoices_.resize(voiceCapacity);
    tracks_.resize(config_.maxTracks);
}

AudioSystem::~AudioSystem() {
    shutdown();
}
std::filesystem::path AudioSystem::resolve_path(const std::filesystem::path &path) const {
    return (path.is_absolute() || config_.assetRoot.empty() ? path : config_.assetRoot / path)
        .lexically_normal();
}
bool AudioSystem::initialize() {
    if (initialized_)
        return true;
    if (!backend_ || !backend_->initialize(config_)) {
        lastError_ = backend_ ? backend_->last_error() : "audio backend is missing";
        return false;
    }
    for (const auto &slot : assets_) {
        if (slot.active && slot.desc.preload && !backend_->preload(slot.desc)) {
            lastError_ = backend_->last_error();
            backend_->shutdown();
            return false;
        }
    }
    lastError_.clear();
    initialized_ = true;
    return true;
}
void AudioSystem::shutdown() {
    if (initialized_ && backend_) {
        for (const auto &asset : assets_)
            if (asset.active && asset.desc.preload)
                backend_->release_asset(asset.desc);
        backend_->shutdown();
    }
    for (auto &asset : assets_) {
        if (asset.active)
            asset.generation = asset.generation % AudioHandleGenerationMask + 1;
        asset.active = false;
        asset.id = 0;
        asset.desc = {};
        asset.info = {};
    }
    for (auto &index : assetIndex_)
        index.clear();
    freeAssets_.clear();
    for (std::uint32_t i = 0; i < assets_.size(); ++i)
        freeAssets_.push_back(static_cast<std::uint32_t>(assets_.size() - i - 1u));
    for (auto &handle : voiceHandles_)
        handle = 0;
    for (auto &asset : voiceAssets_)
        asset = 0;
    for (auto &track : tracks_) {
        track.snapshot = {};
        track.name.clear();
        track.active = false;
    }
    buses_ = {};
    dropped_ = stolen_ = voiceCount_ = 0;
    sequence_ = 0;
    assetCount_ = 0;
    trackCount_ = 0;
    initialized_ = false;
}
void AudioSystem::update(Seconds dt) {
    if (!initialized_ || !backend_)
        return;
    backend_->update(std::max(dt, 0.0f));
    forget_finished_voices();
}
void AudioSystem::forget_finished_voices() {
    const auto count = backend_->collect_finished(
        finishedVoices_.data(), static_cast<std::uint32_t>(finishedVoices_.size()));
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto index = audio_handle_index(finishedVoices_[i]);
        if (index < voiceHandles_.size() && voiceHandles_[index] &&
            voiceHandles_[index] == finishedVoices_[i]) {
            --voiceCount_;
            voiceHandles_[index] = 0;
            voiceAssets_[index] = 0;
        }
    }
}
AudioAssetId AudioSystem::load(const AudioAssetDesc &asset) {
    if (asset.pcm) {
        const auto &pcm = *asset.pcm;
        if (!backend_ || !backend_->supports_pcm_assets() || !asset.path.empty() ||
            asset.streaming || !pcm.valid() || pcm.samples.empty() ||
            pcm.format.sampleFormat != AudioSampleFormat::Float32 ||
            pcm.format.channels > MaxAudioChannels || pcm.format.sampleRate != config_.mixFormat.sampleRate ||
            !std::all_of(pcm.samples.begin(), pcm.samples.end(), [](float s) { return std::isfinite(s); })) {
            lastError_ = "memory audio requires a compatible backend and finite mix-rate float PCM";
            return 0;
        }
        if (freeAssets_.empty()) {
            lastError_ = "audio asset pool exhausted";
            return 0;
        }
        const auto index = freeAssets_.back();
        freeAssets_.pop_back();
        auto &slot = assets_[index];
        slot.desc = asset;
        slot.desc.preload = false;
        slot.info = {false, true, double(pcm.frame_count()) / pcm.format.sampleRate,
                     true, pcm.format.sampleRate, pcm.format.channels};
        slot.active = true;
        ++assetCount_;
        slot.id = make_audio_handle(index, slot.generation);
        return slot.id;
    }
    const auto resolved = resolve_path(asset.path);
    if (asset.path.empty() || resolved.empty()) {
        lastError_ = "audio asset path is empty";
        return 0;
    }
    auto &lookup = assetIndex_[asset.streaming];
    if (const auto it = lookup.find(resolved); it != lookup.end()) {
        const auto existing = it->second;
        auto &desc = assets_[audio_handle_index(existing)].desc;
        if (asset.preload && !desc.preload) {
            if (initialized_ && !backend_->preload(desc)) {
                lastError_ = backend_->last_error();
                return 0;
            }
            desc.preload = true;
        }
        return existing;
    }
    if (freeAssets_.empty()) {
        lastError_ = "audio asset pool exhausted";
        return 0;
    }
    const auto index = freeAssets_.back();
    freeAssets_.pop_back();
    auto &slot = assets_[index];
    slot.desc = asset;
    slot.desc.path = resolved;
    if (initialized_ && asset.preload && !backend_->preload(slot.desc)) {
        lastError_ = backend_->last_error();
        freeAssets_.push_back(index);
        return 0;
    }
    slot.info = backend_ ? normalize_asset_info(backend_->inspect_asset(slot.desc), slot.desc)
                         : AudioAssetInfo{slot.desc.streaming, false, 0.0, false};
    slot.active = true;
    ++assetCount_;
    slot.id = make_audio_handle(index, slot.generation);
    lookup.emplace(slot.desc.path, slot.id);
    return slot.id;
}
AudioAssetId AudioSystem::load(std::filesystem::path path, bool streaming) {
    return load({std::move(path), streaming});
}
AudioAssetId AudioSystem::load_pcm(AudioPcmBuffer pcm) {
    AudioAssetDesc desc;
    desc.pcm = std::make_shared<const AudioPcmBuffer>(std::move(pcm));
    return load(desc);
}
void AudioSystem::unload(AudioAssetId asset) {
    const auto index = audio_handle_index(asset);
    if (index >= assets_.size() || !assets_[index].active || assets_[index].id != asset)
        return;
    for (const auto handle : voiceHandles_) {
        if (handle == 0 || !backend_)
            continue;
        const auto voiceIndex = audio_handle_index(handle);
        if (voiceIndex < voiceAssets_.size() && voiceAssets_[voiceIndex] == asset)
            backend_->stop(handle, 0.0f);
    }
    if (initialized_ && assets_[index].desc.preload)
        backend_->release_asset(assets_[index].desc);
    if (!assets_[index].desc.pcm)
        assetIndex_[assets_[index].desc.streaming].erase(assets_[index].desc.path);
    assets_[index].active = false;
    assets_[index].id = 0;
    assets_[index].desc = {};
    assets_[index].info = {};
    assets_[index].generation = (assets_[index].generation + 1u) & AudioHandleGenerationMask;
    if (assets_[index].generation == 0)
        assets_[index].generation = 1;
    freeAssets_.push_back(index);
    --assetCount_;
}
bool AudioSystem::is_loaded(AudioAssetId asset) const noexcept {
    const auto index = audio_handle_index(asset);
    return index < assets_.size() && assets_[index].active && assets_[index].id == asset;
}
AudioAssetInfo AudioSystem::asset_info(AudioAssetId asset) const noexcept {
    const auto index = audio_handle_index(asset);
    return index < assets_.size() && assets_[index].active && assets_[index].id == asset
               ? assets_[index].info
               : AudioAssetInfo{};
}
AudioVoiceId AudioSystem::play(AudioAssetId asset, const AudioPlayParams &params) {
    if (!initialized_ || !backend_ || !is_loaded(asset)) {
        lastError_ = "audio asset is not loaded";
        return 0;
    }
    if (params.streaming && assets_[audio_handle_index(asset)].desc.pcm) {
        lastError_ = "an in-memory clip cannot be streamed";
        return 0;
    }
    const auto trackIndex = audio_handle_index(params.track);
    if (params.bus >= AudioBus::Count ||
        (params.track && (trackIndex >= tracks_.size() ||
                          tracks_[trackIndex].snapshot.track != params.track)) ||
        (params.loopEndFrame && params.loopEndFrame <= params.loopBeginFrame)) {
        lastError_ = "invalid audio route or loop interval";
        return 0;
    }
    // The common, unsaturated play path does not scan the voice pool.
    if (voiceCount_ == voiceHandles_.size() || params.maxInstances)
        forget_finished_voices();
    const bool limited = params.maxInstances &&
        std::count(voiceAssets_.begin(), voiceAssets_.end(), asset) >= params.maxInstances;
    if (limited || voiceCount_ == voiceHandles_.size()) {
        std::size_t victim = voiceHandles_.size();
        if (config_.voicePolicy == AudioVoicePolicy::StealLowestPriority) {
            for (std::size_t i = 0; i < voiceHandles_.size(); ++i) {
                const auto &meta = voiceMeta_[i];
                if (!voiceHandles_[i] || (limited && voiceAssets_[i] != asset) ||
                    meta.protect || meta.priority > params.priority)
                    continue;
                if (victim == voiceHandles_.size() || meta.priority < voiceMeta_[victim].priority ||
                    (meta.priority == voiceMeta_[victim].priority &&
                     meta.sequence < voiceMeta_[victim].sequence))
                    victim = i;
            }
        }
        if (victim == voiceHandles_.size()) {
            lastError_ = limited ? "audio instance limit reached" : "audio voice pool exhausted";
            ++dropped_;
            return 0;
        }
        backend_->stop(voiceHandles_[victim], 0);
        forget_finished_voices();
        ++stolen_;
    }
    const auto voice = backend_->play(assets_[audio_handle_index(asset)].desc, params);
    if (voice == 0) {
        ++dropped_;
        lastError_ = backend_->last_error();
        return 0;
    }
    const auto index = audio_handle_index(voice);
    if (index < voiceHandles_.size()) {
        if (!voiceHandles_[index])
            ++voiceCount_;
        voiceMeta_[index] = {params.bus, params.track, ++sequence_, params.priority, params.protectVoice};
        voiceHandles_[index] = voice;
        voiceAssets_[index] = asset;
    }
    return voice;
}
AudioVoiceId AudioSystem::play(std::filesystem::path path, const AudioPlayParams &params) {
    const auto asset = load(std::move(path), params.streaming);
    return asset == 0 ? 0 : play(asset, params);
}
void AudioSystem::stop(AudioVoiceId voice, Seconds fadeOutSeconds) {
    if (backend_)
        backend_->stop(voice, std::max(fadeOutSeconds, 0.0f));
}
void AudioSystem::pause(AudioVoiceId voice) {
    if (backend_)
        backend_->pause(voice);
}
void AudioSystem::resume(AudioVoiceId voice) {
    if (backend_)
        backend_->resume(voice);
}
void AudioSystem::seek(AudioVoiceId voice, double seconds) {
    if (!backend_ || !std::isfinite(seconds))
        return;
    backend_->seek(voice, std::max(0.0, seconds));
}
double AudioSystem::cursor_seconds(AudioVoiceId voice) const {
    if (!backend_)
        return 0.0;
    const auto cursor = backend_->cursor_seconds(voice);
    return std::isfinite(cursor) ? std::max(0.0, cursor) : 0.0;
}
bool AudioSystem::supports_cursor() const noexcept {
    return backend_ && backend_->supports_cursor();
}
void AudioSystem::set_loop(AudioVoiceId voice, bool enabled) {
    if (backend_)
        backend_->set_loop(voice, enabled);
}
void AudioSystem::stop_all(AudioBus bus, Seconds fadeOutSeconds) {
    if (backend_)
        backend_->stop_all(bus, std::max(fadeOutSeconds, 0.0f));
}
AudioVoiceState AudioSystem::state(AudioVoiceId voice) const {
    return backend_ ? backend_->state(voice) : AudioVoiceState::Invalid;
}
bool AudioSystem::is_playing(AudioVoiceId voice) const {
    return state(voice) == AudioVoiceState::Playing;
}
void AudioSystem::set_volume(AudioVoiceId voice, float volume) {
    if (backend_)
        backend_->set_volume(voice, volume);
}
void AudioSystem::set_pitch(AudioVoiceId voice, float pitch) {
    if (backend_)
        backend_->set_pitch(voice, pitch);
}
void AudioSystem::set_pan(AudioVoiceId voice, float pan) {
    if (backend_)
        backend_->set_pan(voice, pan);
}
void AudioSystem::set_spatial(AudioVoiceId voice, const AudioPlayParams &params) {
    if (backend_)
        backend_->set_spatial(voice, params);
}
void AudioSystem::set_listener(const AudioListener &listener) {
    if (backend_)
        backend_->set_listener(listener);
}
void AudioSystem::set_bus_volume(AudioBus bus, float volume) {
    if (initialized_ && bus < AudioBus::Count) {
        buses_[static_cast<std::size_t>(bus)].volume = unit_volume(volume);
        backend_->set_bus_volume(bus, unit_volume(volume));
    }
}
void AudioSystem::set_bus_muted(AudioBus bus, bool muted) {
    if (initialized_ && bus < AudioBus::Count) {
        buses_[static_cast<std::size_t>(bus)].muted = muted;
        backend_->set_bus_muted(bus, muted);
    }
}
void AudioSystem::set_bus_effects(AudioBus bus, std::vector<AudioEffectDesc> effects) {
    try_set_bus_effects(bus, std::move(effects));
}
AudioTrackId AudioSystem::create_track(AudioTrackDesc desc) {
    if (!initialized_ || desc.bus >= AudioBus::Count)
        return 0;
    desc.volume = unit_volume(desc.volume);
    const auto track = backend_->create_track(desc);
    if (track == 0) {
        lastError_ = backend_->last_error();
        return 0;
    }
    const auto index = audio_handle_index(track);
    if (index >= tracks_.size())
        return 0;
    tracks_[index].name = std::move(desc.name);
    tracks_[index].snapshot = {track, tracks_[index].name, desc.bus, desc.volume, desc.muted, 0};
    tracks_[index].active = true;
    ++trackCount_;
    return track;
}
void AudioSystem::destroy_track(AudioTrackId track) {
    if (!initialized_ || !track)
        return;
    backend_->destroy_track(track);
    if (supports_mixing() && backend_->mixer()->snapshot().find_track(track)) {
        lastError_ = backend_->last_error();
        return;
    }
    for (std::size_t i = 0; i < voiceHandles_.size(); ++i) {
        if (voiceHandles_[i] && voiceMeta_[i].track == track) {
            backend_->stop(voiceHandles_[i], 0);
            voiceHandles_[i] = voiceAssets_[i] = 0;
            --voiceCount_;
        }
    }
    const auto index = audio_handle_index(track);
    if (index < tracks_.size() && tracks_[index].active && tracks_[index].snapshot.track == track) {
        tracks_[index].snapshot = {};
        tracks_[index].name.clear();
        tracks_[index].active = false;
        --trackCount_;
    }
}
void AudioSystem::set_track_volume(AudioTrackId track, float volume) {
    if (backend_)
        backend_->set_track_volume(track, unit_volume(volume));
}
void AudioSystem::set_track_muted(AudioTrackId track, bool muted) {
    if (backend_)
        backend_->set_track_muted(track, muted);
}
void AudioSystem::set_track_effects(AudioTrackId track, std::vector<AudioEffectDesc> effects) {
    try_set_track_effects(track, std::move(effects));
}
AudioTrackSnapshot AudioSystem::track_snapshot(AudioTrackId track) const {
    return backend_ ? backend_->track_snapshot(track) : AudioTrackSnapshot{};
}
AudioBusSnapshot AudioSystem::bus_snapshot(AudioBus bus) const {
    if (!initialized_ || bus >= AudioBus::Count)
        return {};
    const auto i = static_cast<std::size_t>(bus);
    auto result = buses_[i];
    result.bus = bus;
    if (const auto *mixer = backend_->mixer()) {
        const auto &strip = mixer->snapshot().buses[i];
        result.volume = strip.volume;
        result.muted = strip.muted;
    }
    for (std::size_t j = 0; j < voiceHandles_.size(); ++j) {
        if (!voiceHandles_[j] || !is_playing(voiceHandles_[j]))
            continue;
        const auto &meta = voiceMeta_[j];
        const auto index = audio_handle_index(meta.track);
        const auto route = meta.track && index < tracks_.size() ? tracks_[index].snapshot.bus : meta.bus;
        if (bus == AudioBus::Master || bus == route)
            ++result.activeVoices;
    }
    return result;
}

bool AudioSystem::supports_mixing() const noexcept {
    return initialized_ && backend_ && backend_->mixer();
}
AudioMixSnapshot AudioSystem::mix_snapshot() const {
    return supports_mixing() ? backend_->mixer()->snapshot() : AudioMixSnapshot{};
}
bool AudioSystem::apply_mix(AudioMixSnapshot snapshot, std::uint32_t rampFrames) {
    if (!supports_mixing()) {
        lastError_ = "backend does not support mix snapshots";
        return false;
    }
    if (!backend_->apply_mix(std::move(snapshot), rampFrames)) {
        lastError_ = backend_->last_error();
        return false;
    }
    for (const auto &t : backend_->mixer()->snapshot().tracks) {
        const auto i = audio_handle_index(t.track);
        if (i < tracks_.size())
            tracks_[i].snapshot.bus = t.bus;
    }
    lastError_.clear();
    return true;
}
bool AudioSystem::try_set_bus_effects(AudioBus bus, std::vector<AudioEffectDesc> effects) {
    if (!initialized_ || bus >= AudioBus::Count)
        return false;
    if (!supports_mixing()) {
        backend_->set_bus_effects(bus, effects);
        return true;
    }
    auto mix = mix_snapshot();
    mix.buses[static_cast<std::size_t>(bus)].effects = std::move(effects);
    return apply_mix(std::move(mix), config_.mixerRampFrames);
}
bool AudioSystem::try_set_track_effects(AudioTrackId track, std::vector<AudioEffectDesc> effects) {
    if (!initialized_ || !track)
        return false;
    if (!supports_mixing()) {
        backend_->set_track_effects(track, effects);
        return true;
    }
    auto mix = mix_snapshot();
    auto *target = mix.find_track(track);
    if (!target) {
        lastError_ = "invalid effects track";
        return false;
    }
    target->strip.effects = std::move(effects);
    return apply_mix(std::move(mix), config_.mixerRampFrames);
}
bool AudioSystem::set_bus_solo(AudioBus bus, bool solo) {
    if (!supports_mixing() || bus == AudioBus::Master || bus >= AudioBus::Count)
        return false;
    auto mix = mix_snapshot();
    mix.buses[static_cast<std::size_t>(bus)].solo = solo;
    return apply_mix(std::move(mix), config_.mixerRampFrames);
}
bool AudioSystem::set_track_solo(AudioTrackId track, bool solo) {
    auto mix = mix_snapshot();
    auto *target = mix.find_track(track);
    if (!target)
        return false;
    target->strip.solo = solo;
    return apply_mix(std::move(mix), config_.mixerRampFrames);
}
AudioMeter AudioSystem::bus_meter(AudioBus bus) const noexcept {
    return supports_mixing() ? backend_->mixer()->meter({bus}) : AudioMeter{};
}
AudioMeter AudioSystem::track_meter(AudioTrackId track) const noexcept {
    return track && supports_mixing() ? backend_->mixer()->meter({AudioBus::Count, track}) : AudioMeter{};
}
AudioDiagnostics AudioSystem::diagnostics() const noexcept {
    AudioDiagnostics result = initialized_ && backend_ ? backend_->diagnostics() : AudioDiagnostics{};
    result.droppedVoices += dropped_;
    result.stolenVoices += stolen_;
    return result;
}
bool AudioSystem::render_offline(AudioRealtimeBuffer output) {
    if (!initialized_ || config_.startDevice || !output.valid() || !output.frames ||
        output.format.sampleRate != config_.mixFormat.sampleRate ||
        output.format.channels != config_.outputChannels ||
        output.format.sampleFormat != AudioSampleFormat::Float32) {
        lastError_ = "offline render requires a device-free engine and matching float PCM";
        return false;
    }
    if (!backend_->render_offline(output.samples, output.frames)) {
        lastError_ = "offline rendering failed or unsupported";
        return false;
    }
    return true;
}
} // namespace shinkou::audio
