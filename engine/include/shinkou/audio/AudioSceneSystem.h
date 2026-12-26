#pragma once

#include "shinkou/Types.h"
#include "shinkou/audio/AudioSystem.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace shinkou {
class World;
class GameObject;
namespace assets {
class AssetSystem;
}
namespace components {
class AudioSourceComponent;
}

namespace audio {

// ObjectId and ComponentId share an underlying integer type. Wrap the latter
// so a component-specific transport call cannot select an unrelated object.
struct AudioSourceId {
    ComponentId component{};
};

struct AudioSceneDiagnostics {
    std::size_t activeSources{0};
    std::size_t playingSources{0};
    std::size_t pendingSources{0};
    std::size_t invalidatedSources{0};
    std::size_t loadedClips{0};
    std::size_t failedSources{0};
    ObjectId listenerObject{0};
    bool listenerBound{false};
    std::string lastError{};
};

// Bridges serialized AudioSourceComponent intent to session-owned audio
// handles. World data never owns AudioAssetId/AudioVoiceId or backend state.
class AudioSceneSystem final {
    struct SourceBinding {
        std::string configuredPath{};
        std::uint32_t bus{2};
        bool streaming{false};
        bool loop{false};
        bool spatialized{false};
        float volume{1.0f};
        float pitch{1.0f};
        std::uint64_t assetId{0};
        AudioAssetId asset{0};
        AudioAssetInfo info{};
        AudioVoiceId voice{0};
        bool started{false};
        bool pending{false};
        std::uint64_t manifestRevision{0};
    };

    std::unordered_map<AudioAssetId, std::size_t> clips_;
    std::unordered_map<ComponentId, SourceBinding> sources_;
    std::unordered_map<ObjectId, AudioSourceId> primarySources_;
    std::uint64_t worldId_{0};
    std::uint64_t compositionRevision_{0};
    AudioSceneDiagnostics diagnostics_{};

    void refresh_sources(World &world, AudioSystem &audio);
    AudioSourceId primary_source(ObjectId object) const noexcept;
    AudioAssetId acquire_clip(AudioSystem &audio, const std::string &path, bool streaming);
    void release_clip(AudioSystem &audio, AudioAssetId asset);
    void stop_source(AudioSystem &audio, SourceBinding &binding);
    void sync_listener(World &world, AudioSystem &audio);
    bool start_source(GameObject &object, components::AudioSourceComponent &source,
                      SourceBinding &binding, AudioSystem &audio,
                      const assets::AssetSystem *assetSystem);

  public:
    AudioSceneSystem() = default;
    AudioSceneSystem(const AudioSceneSystem &) = delete;
    AudioSceneSystem &operator=(const AudioSceneSystem &) = delete;

    void sync(World &world, AudioSystem &audio, const assets::AssetSystem *assetSystem = nullptr);
    bool play(World &world, AudioSourceId source, AudioSystem &audio,
              const assets::AssetSystem *assetSystem = nullptr);
    bool pause(AudioSourceId source, AudioSystem &audio);
    bool resume(AudioSourceId source, AudioSystem &audio);
    void stop(AudioSourceId source, AudioSystem &audio);
    void shutdown(AudioSystem &audio);

    // Presentation-facing transport state. Runtime voice/asset handles stay
    // private to this bridge; the editor only receives a bounded semantic
    // state string for the selected source.
    std::string transport_state(AudioSourceId source, const AudioSystem &audio) const;
    bool supports_cursor(AudioSourceId source, const AudioSystem &audio) const;
    double cursor_seconds(AudioSourceId source, const AudioSystem &audio) const;
    bool has_duration(AudioSourceId source) const;
    double duration_seconds(AudioSourceId source) const;
    bool seek(AudioSourceId source, double seconds, AudioSystem &audio);

    // Object-based controls target the first attached source, even if disabled.
    // The mapping is refreshed on sync or play after a composition change.
    bool play(World &world, ObjectId object, AudioSystem &audio,
              const assets::AssetSystem *assetSystem = nullptr);
    bool pause(ObjectId object, AudioSystem &audio) {
        return pause(primary_source(object), audio);
    }
    bool resume(ObjectId object, AudioSystem &audio) {
        return resume(primary_source(object), audio);
    }
    void stop(ObjectId object, AudioSystem &audio) {
        stop(primary_source(object), audio);
    }
    std::string transport_state(ObjectId object, const AudioSystem &audio) const {
        return transport_state(primary_source(object), audio);
    }
    bool supports_cursor(ObjectId object, const AudioSystem &audio) const {
        return supports_cursor(primary_source(object), audio);
    }
    double cursor_seconds(ObjectId object, const AudioSystem &audio) const {
        return cursor_seconds(primary_source(object), audio);
    }
    bool has_duration(ObjectId object) const {
        return has_duration(primary_source(object));
    }
    double duration_seconds(ObjectId object) const {
        return duration_seconds(primary_source(object));
    }
    bool seek(ObjectId object, double seconds, AudioSystem &audio) {
        return seek(primary_source(object), seconds, audio);
    }

    const AudioSceneDiagnostics &diagnostics() const noexcept {
        return diagnostics_;
    }
    std::size_t source_count() const noexcept {
        return sources_.size();
    }
    std::size_t clip_count() const noexcept {
        return clips_.size();
    }
};

} // namespace audio
} // namespace shinkou
