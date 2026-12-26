#include "shinkou/audio/AudioSceneSystem.h"

#include "shinkou/GameObject.h"
#include "shinkou/World.h"
#include "shinkou/assets/AssetSystem.h"
#include "shinkou/components/AudioListenerComponent.h"
#include "shinkou/render/RenderScene.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace shinkou::audio {
namespace {

constexpr std::uint32_t kLastBus = static_cast<std::uint32_t>(AudioBus::Count) - 1u;
constexpr float kMinSpatialDistance = 0.01f;
constexpr float kMaxSpatialDistance = 100000.0f;
constexpr float kMaxRolloff = 10.0f;
constexpr double kMaxTransportSeconds = 7.0 * 24.0 * 60.0 * 60.0;

enum class AssetIdentityState : std::uint8_t { Valid, Pending, Invalid };

struct AssetIdentityCheck {
    AssetIdentityState state{AssetIdentityState::Valid};
    std::string error{};
};

float normalized_min_distance(float value) noexcept {
    return std::clamp(std::isfinite(value) ? value : 1.0f, kMinSpatialDistance,
                      kMaxSpatialDistance);
}

float normalized_max_distance(float minDistance, float value) noexcept {
    return std::clamp(std::isfinite(value) ? value : 100.0f, minDistance, kMaxSpatialDistance);
}

float normalized_rolloff(float value) noexcept {
    return std::clamp(std::isfinite(value) ? value : 1.0f, 0.0f, kMaxRolloff);
}

math::Vec3 finite_vec3(math::Vec3 value) noexcept {
    return {math::IsFinite(value.x) ? value.x : 0.0f, math::IsFinite(value.y) ? value.y : 0.0f,
            math::IsFinite(value.z) ? value.z : 0.0f};
}

// Compose rotation separately so non-uniform or negative scales in a camera
// rig cannot shear or mirror the listener's axes.
math::Quat world_rotation(const GameObject &object) noexcept {
    math::Quat rotation{};
    for (auto *node = &object; node; node = node->parent()) {
        if (const auto *transform = node->get_component<components::TransformComponent>())
            rotation = math::Normalize(transform->local.rotation) * rotation;
    }
    return math::Normalize(rotation);
}

bool valid_project_path(std::string_view value, std::filesystem::path &normalized) {
    if (value.empty())
        return false;
    normalized = std::filesystem::u8path(value).lexically_normal();
    if (normalized.empty() || normalized.is_absolute())
        return false;
    const auto text = normalized.generic_u8string();
    return normalized != "." && normalized != ".." && text.rfind("../", 0) != 0;
}

AudioPlayParams play_params(const components::AudioSourceComponent &source,
                            const GameObject &object) noexcept {
    AudioPlayParams params;
    params.bus = static_cast<AudioBus>(std::min(source.bus, kLastBus));
    params.loop = source.loop;
    params.spatialized = source.spatialized;
    params.streaming = source.streaming;
    params.volume = std::clamp(std::isfinite(source.volume) ? source.volume : 1.0f, 0.0f, 1.0f);
    params.pitch = std::clamp(std::isfinite(source.pitch) ? source.pitch : 1.0f, 0.01f, 8.0f);
    params.minDistance = normalized_min_distance(source.minDistance);
    params.maxDistance = normalized_max_distance(params.minDistance, source.maxDistance);
    params.rolloff = normalized_rolloff(source.rolloff);
    if (const auto *transform = object.get_component<components::TransformComponent>())
        params.position = finite_vec3(math::TransformPoint(transform->world_matrix(), {}));
    return params;
}

AssetIdentityCheck validate_asset_identity(const components::AudioSourceComponent &source,
                                           const std::string &normalizedPath,
                                           const assets::AssetSystem *assetSystem) {
    if (source.assetId == 0)
        return {};
    if (!assetSystem || !assetSystem->initialized())
        return {AssetIdentityState::Pending, "AudioSource AssetSystem manifest is unavailable"};
    if (!assetSystem->manifest_ready())
        return {AssetIdentityState::Pending, "AudioSource AssetSystem manifest is still scanning"};

    assets::AssetManifestEntry entry;
    if (!assetSystem->find_manifest(source.assetId, entry)) {
        return {assetSystem->manifest_ready() ? AssetIdentityState::Invalid
                                              : AssetIdentityState::Pending,
                "AudioSource AssetId is not present in the current manifest"};
    }
    if (entry.key.type != "audio")
        return {AssetIdentityState::Invalid,
                "AudioSource AssetId does not identify an audio resource"};

    const auto sourcePath = assetSystem->resolve_source(normalizedPath);
    if (sourcePath.empty())
        return {AssetIdentityState::Invalid,
                "AudioSource clip path cannot be resolved by AssetSystem"};
    std::error_code error;
    if (!std::filesystem::is_regular_file(sourcePath, error) || error)
        return {AssetIdentityState::Invalid, "AudioSource clip file is missing"};

    auto manifestPath = entry.sourcePath;
    if (manifestPath.is_relative())
        manifestPath = assetSystem->resolve_source(entry.key.uri);
    if (manifestPath.empty())
        return {AssetIdentityState::Invalid, "AudioSource manifest source path cannot be resolved"};
    error.clear();
    if (!std::filesystem::is_regular_file(manifestPath, error) || error)
        return {AssetIdentityState::Invalid, "AudioSource manifest entry points to a missing file"};

    const auto canonical = [](const std::filesystem::path &path) {
        std::error_code canonicalError;
        const auto result = std::filesystem::weakly_canonical(path, canonicalError);
        return canonicalError ? path.lexically_normal() : result;
    };
    if (canonical(sourcePath) != canonical(manifestPath))
        return {AssetIdentityState::Invalid, "AudioSource path does not match its AssetId"};
    return {};
}

} // namespace

AudioAssetId AudioSceneSystem::acquire_clip(AudioSystem &audio, const std::string &path,
                                            bool streaming) {
    // The system already interns (path, streaming). Reference its handle so a
    // streamed music bed and a decoded effect can share the same source file.
    const auto asset = audio.load(std::filesystem::u8path(path), streaming);
    if (asset == 0)
        return 0;
    ++clips_[asset];
    return asset;
}

void AudioSceneSystem::release_clip(AudioSystem &audio, AudioAssetId asset) {
    const auto found = clips_.find(asset);
    if (found == clips_.end())
        return;
    if (--found->second)
        return;
    clips_.erase(found);
    audio.unload(asset);
}

void AudioSceneSystem::stop_source(AudioSystem &audio, SourceBinding &binding) {
    if (binding.voice != 0)
        audio.stop(binding.voice);
    binding.voice = 0;
    binding.info = {};
    if (binding.asset != 0)
        release_clip(audio, binding.asset);
    binding.asset = 0;
    binding.pending = false;
}

void AudioSceneSystem::sync_listener(World &world, AudioSystem &audio) {
    AudioListener listener{};
    const components::AudioListenerComponent *selected = nullptr;
    world.each_component<components::AudioListenerComponent>(
        [&](const components::AudioListenerComponent &candidate) {
            if (!candidate.is_active_and_enabled() ||
                !candidate.game_object().get_component<components::TransformComponent>())
                return;
            if (!selected || candidate.priority > selected->priority ||
                (candidate.priority == selected->priority && candidate.id() < selected->id()))
                selected = &candidate;
        });
    if (selected) {
        const auto &object = selected->game_object();
        const auto *transform = object.get_component<components::TransformComponent>();
        const auto *target = world.find_object(selected->orientationTarget.id);
        if (!target || !target->active_in_hierarchy() || target->destroy_requested() ||
            !target->get_component<components::TransformComponent>())
            target = &object;
        const auto rotation = world_rotation(*target);
        listener.position = finite_vec3(math::TransformPoint(transform->world_matrix(), {}));
        listener.forward = math::Rotate(rotation, {0.0f, 0.0f, 1.0f});
        listener.up = math::Rotate(rotation, {0.0f, 1.0f, 0.0f});
        diagnostics_.listenerObject = object.id();
        diagnostics_.listenerBound = true;
        audio.set_listener(listener);
        return;
    }

    // Preserve the camera fallback for worlds with no active listener.
    bool bound = false;
    world.ecs().each<render::CameraComponent, render::TransformComponent>(
        [&](Entity entity, const render::CameraComponent &camera,
            const render::TransformComponent &transform) {
            if (bound || !camera.active || !transform.visible)
                return;
            const auto rotation = math::Normalize(transform.local.rotation);
            listener.position = finite_vec3(transform.local.position);
            listener.forward = math::Normalize(math::Rotate(rotation, {0.0f, 0.0f, 1.0f}));
            listener.up = math::Normalize(math::Rotate(rotation, {0.0f, 1.0f, 0.0f}));
            if (math::LengthSquared(listener.forward) <= math::Epsilon)
                listener.forward = {0.0f, 0.0f, 1.0f};
            if (math::LengthSquared(listener.up) <= math::Epsilon)
                listener.up = {0.0f, 1.0f, 0.0f};
            if (const auto *object = world.find_object(entity))
                diagnostics_.listenerObject = object->id();
            bound = true;
        });
    audio.set_listener(listener);
    diagnostics_.listenerBound = bound;
}

bool AudioSceneSystem::start_source(GameObject &object, components::AudioSourceComponent &source,
                                    SourceBinding &binding, AudioSystem &audio,
                                    const assets::AssetSystem *assetSystem) {
    binding.configuredPath = source.clipPath;
    binding.streaming = source.streaming;
    binding.assetId = source.assetId;
    binding.manifestRevision = assetSystem ? assetSystem->manifest_revision() : 0;
    std::filesystem::path normalized;
    if (!valid_project_path(source.clipPath, normalized)) {
        diagnostics_.lastError = "AudioSource clip path must be a project-relative file";
        ++diagnostics_.failedSources;
        binding.started = true;
        return false;
    }
    const auto path = normalized.generic_u8string();
    binding.bus = std::min(source.bus, kLastBus);
    binding.loop = source.loop;
    binding.spatialized = source.spatialized;
    binding.volume = source.volume;
    binding.pitch = source.pitch;
    binding.pending = false;
    const auto identity = validate_asset_identity(source, path, assetSystem);
    if (identity.state != AssetIdentityState::Valid) {
        diagnostics_.lastError = identity.error;
        if (identity.state == AssetIdentityState::Pending) {
            binding.pending = true;
            return false;
        }
        ++diagnostics_.failedSources;
        binding.started = true;
        return false;
    }
    binding.asset = acquire_clip(audio, path, source.streaming);
    if (binding.asset == 0) {
        diagnostics_.lastError = audio.last_error().empty() ? "AudioSource clip could not be loaded"
                                                            : audio.last_error();
        ++diagnostics_.failedSources;
        binding.started = true;
        return false;
    }
    binding.info = audio.asset_info(binding.asset);
    const auto voice = audio.play(binding.asset, play_params(source, object));
    if (voice == 0) {
        diagnostics_.lastError = audio.last_error().empty()
                                     ? "AudioSource voice could not be created"
                                     : audio.last_error();
        release_clip(audio, binding.asset);
        binding.asset = 0;
        binding.info = {};
        ++diagnostics_.failedSources;
        binding.started = true;
        return false;
    }
    binding.voice = voice;
    binding.started = true;
    return true;
}

AudioSourceId AudioSceneSystem::primary_source(ObjectId object) const noexcept {
    const auto found = primarySources_.find(object);
    return found == primarySources_.end() ? AudioSourceId{} : found->second;
}

void AudioSceneSystem::refresh_sources(World &world, AudioSystem &audio) {
    if (worldId_ != world.instance_id()) {
        // Component ids are local to a World. A reused scene bridge must not
        // carry voices or play-on-start state into a new World.
        shutdown(audio);
        worldId_ = world.instance_id();
    }
    if (compositionRevision_ == world.composition_revision())
        return;
    compositionRevision_ = world.composition_revision();

    // Retire deleted voices before allocating replacements at the voice cap.
    for (auto it = sources_.begin(); it != sources_.end();) {
        if (world.find_component(it->first)) {
            ++it;
            continue;
        }
        stop_source(audio, it->second);
        it = sources_.erase(it);
    }
    for (auto it = primarySources_.begin(); it != primarySources_.end();) {
        if (world.find_component(it->second.component))
            ++it;
        else
            it = primarySources_.erase(it);
    }
    // The World type index uses swap removal. Read attachment order from
    // the owner to keep object-based controls stable across unrelated edits.
    world.each_component<components::AudioSourceComponent>(
        [&](const components::AudioSourceComponent &source) {
            const auto &object = source.game_object();
            if (object.get_component<components::AudioSourceComponent>() == &source)
                primarySources_.insert_or_assign(object.id(), AudioSourceId{source.id()});
        });
}

void AudioSceneSystem::sync(World &world, AudioSystem &audio,
                            const assets::AssetSystem *assetSystem) {
    diagnostics_ = {};
    if (!audio.initialized()) {
        shutdown(audio);
        diagnostics_.lastError = "AudioSystem is not connected";
        return;
    }

    refresh_sources(world, audio);
    sync_listener(world, audio);

    using Source = components::AudioSourceComponent;
    world.each_component<Source>([&](Source &source) {
        auto &object = source.game_object();
        ++diagnostics_.activeSources;
        auto &binding = sources_[source.id()];
        // Normalizing a path allocates. Do that only when starting a voice.
        const bool pathChanged =
            binding.configuredPath != source.clipPath || binding.streaming != source.streaming;
        const bool identityChanged = binding.assetId != source.assetId;
        const auto manifestRevision = assetSystem ? assetSystem->manifest_revision() : 0;
        const bool manifestChanged = source.assetId != 0 && !binding.pending &&
                                     binding.manifestRevision != manifestRevision;
        const bool routeChanged = binding.bus != std::min(source.bus, kLastBus);
        if (pathChanged || identityChanged || manifestChanged ||
            (routeChanged && binding.voice != 0)) {
            if (manifestChanged) {
                ++diagnostics_.invalidatedSources;
                diagnostics_.lastError =
                    "AudioSource binding invalidated by AssetSystem manifest revision";
            }
            stop_source(audio, binding);
            binding.configuredPath = source.clipPath;
            binding.streaming = source.streaming;
            binding.assetId = source.assetId;
            binding.manifestRevision = manifestRevision;
            binding.started = false;
            binding.pending = false;
        }
        if (!source.is_active_and_enabled() || source.clipPath.empty()) {
            if (binding.voice != 0 || binding.asset != 0)
                stop_source(audio, binding);
            binding.started = false;
            binding.pending = false;
            return;
        }
        if (binding.voice != 0) {
            const auto state = audio.state(binding.voice);
            if (state == AudioVoiceState::Invalid || state == AudioVoiceState::Stopped ||
                state == AudioVoiceState::Finished) {
                stop_source(audio, binding);
                // A finished or externally stopped voice is not replayed by
                // playOnStart until the source is explicitly reactivated or
                // its configuration/path changes.
                binding.started = true;
            }
        }
        if (source.playOnStart && !binding.started) {
            start_source(object, source, binding, audio, assetSystem);
            if (binding.pending)
                ++diagnostics_.pendingSources;
        }
        if (binding.voice != 0) {
            const auto params = play_params(source, object);
            if (binding.volume != params.volume)
                audio.set_volume(binding.voice, params.volume);
            if (binding.pitch != params.pitch)
                audio.set_pitch(binding.voice, params.pitch);
            if (binding.loop != params.loop)
                audio.set_loop(binding.voice, params.loop);
            if (binding.spatialized || params.spatialized)
                audio.set_spatial(binding.voice, params);
            binding.volume = params.volume;
            binding.pitch = params.pitch;
            binding.loop = params.loop;
            binding.spatialized = params.spatialized;
        }
        if (binding.voice != 0 && audio.state(binding.voice) == AudioVoiceState::Playing)
            ++diagnostics_.playingSources;
    });

    diagnostics_.loadedClips = clips_.size();
}

bool AudioSceneSystem::play(World &world, ObjectId objectId, AudioSystem &audio,
                            const assets::AssetSystem *assetSystem) {
    if (!audio.initialized())
        return false;
    refresh_sources(world, audio);
    return play(world, primary_source(objectId), audio, assetSystem);
}

bool AudioSceneSystem::play(World &world, AudioSourceId sourceId, AudioSystem &audio,
                            const assets::AssetSystem *assetSystem) {
    if (!audio.initialized())
        return false;
    refresh_sources(world, audio);
    auto *source = dynamic_cast<components::AudioSourceComponent *>(
        world.find_component(sourceId.component));
    if (!source || !source->is_active_and_enabled())
        return false;
    auto &binding = sources_[sourceId.component];
    if (binding.voice != 0 || binding.asset != 0)
        stop_source(audio, binding);
    binding.started = false;
    binding.pending = false;
    return start_source(source->game_object(), *source, binding, audio, assetSystem);
}

bool AudioSceneSystem::pause(AudioSourceId sourceId, AudioSystem &audio) {
    const auto found = sources_.find(sourceId.component);
    if (found == sources_.end() || found->second.voice == 0 ||
        audio.state(found->second.voice) != AudioVoiceState::Playing)
        return false;
    audio.pause(found->second.voice);
    return audio.state(found->second.voice) == AudioVoiceState::Paused;
}

bool AudioSceneSystem::resume(AudioSourceId sourceId, AudioSystem &audio) {
    const auto found = sources_.find(sourceId.component);
    if (found == sources_.end() || found->second.voice == 0 ||
        audio.state(found->second.voice) != AudioVoiceState::Paused)
        return false;
    audio.resume(found->second.voice);
    return audio.state(found->second.voice) == AudioVoiceState::Playing;
}

void AudioSceneSystem::stop(AudioSourceId sourceId, AudioSystem &audio) {
    const auto found = sources_.find(sourceId.component);
    if (found == sources_.end())
        return;
    stop_source(audio, found->second);
    found->second.started = true;
}

std::string AudioSceneSystem::transport_state(AudioSourceId sourceId, const AudioSystem &audio) const {
    if (!audio.initialized())
        return "Unavailable";
    const auto found = sources_.find(sourceId.component);
    if (found == sources_.end())
        return "Stopped";
    const auto &binding = found->second;
    if (binding.pending)
        return "Pending";
    if (binding.voice == 0)
        return "Stopped";
    switch (audio.state(binding.voice)) {
    case AudioVoiceState::Playing:
        return "Playing";
    case AudioVoiceState::Paused:
        return "Paused";
    case AudioVoiceState::Finished:
        return "Finished";
    case AudioVoiceState::Stopped:
        return "Stopped";
    case AudioVoiceState::Invalid:
        return "Unavailable";
    }
    return "Unavailable";
}

bool AudioSceneSystem::supports_cursor(AudioSourceId sourceId, const AudioSystem &audio) const {
    const auto found = sources_.find(sourceId.component);
    if (!audio.initialized() || !audio.supports_cursor() || found == sources_.end() ||
        found->second.voice == 0 || !found->second.info.seekable)
        return false;
    const auto state = audio.state(found->second.voice);
    return state == AudioVoiceState::Playing || state == AudioVoiceState::Paused;
}

double AudioSceneSystem::cursor_seconds(AudioSourceId sourceId, const AudioSystem &audio) const {
    if (!supports_cursor(sourceId, audio))
        return 0.0;
    const auto &binding = sources_.at(sourceId.component);
    const auto limit =
        binding.info.durationKnown ? binding.info.durationSeconds : kMaxTransportSeconds;
    return std::clamp(audio.cursor_seconds(binding.voice), 0.0, limit);
}

bool AudioSceneSystem::has_duration(AudioSourceId sourceId) const {
    const auto found = sources_.find(sourceId.component);
    return found != sources_.end() && found->second.info.durationKnown;
}

double AudioSceneSystem::duration_seconds(AudioSourceId sourceId) const {
    const auto found = sources_.find(sourceId.component);
    return found == sources_.end() || !found->second.info.durationKnown
               ? 0.0
               : found->second.info.durationSeconds;
}

bool AudioSceneSystem::seek(AudioSourceId sourceId, double seconds, AudioSystem &audio) {
    if (!std::isfinite(seconds) || seconds < 0.0 || !supports_cursor(sourceId, audio))
        return false;
    const auto found = sources_.find(sourceId.component);
    if (found == sources_.end() || found->second.voice == 0)
        return false;
    const auto limit = found->second.info.durationKnown ? found->second.info.durationSeconds
                                                        : kMaxTransportSeconds;
    audio.seek(found->second.voice, std::clamp(seconds, 0.0, limit));
    return true;
}

void AudioSceneSystem::shutdown(AudioSystem &audio) {
    for (auto &[id, binding] : sources_) {
        (void)id;
        stop_source(audio, binding);
    }
    sources_.clear();
    primarySources_.clear();
    worldId_ = 0;
    compositionRevision_ = 0;
    for (const auto &entry : clips_)
        audio.unload(entry.first);
    clips_.clear();
    diagnostics_ = {};
}

} // namespace shinkou::audio
