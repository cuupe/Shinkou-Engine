#pragma once

#include "shinkou/World.h"
#include "shinkou/audio/AudioMixer.h"

namespace shinkou::audio {
class AudioSystem;
}

namespace shinkou::components {

// Spherical region at the transform's world origin. Radii are world units,
// independent of the scale of the owner and its ancestors.
class AudioReverbZoneComponent final : public Component {
  public:
    static constexpr std::int32_t minPriority = -32, maxPriority = 31;
    std::int32_t priority{};
    std::uint32_t mask{~0u};
    float innerRadius{3}, outerRadius{8};
    float wet{.35f}, delaySeconds{.25f}, feedback{.55f}, damping{.25f};

    std::string_view type_name() const noexcept override { return "AudioReverbZone"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

struct ReverbSample {
    float wet{}, delaySeconds{.25f}, feedback{.35f}, damping{.25f};
};

// Read on the game thread after world transforms have been updated. Only
// active zones with a common mask bit participate. Equal priorities blend by
// influence, higher layers smoothly cover lower layers. Empty space is dry.
ReverbSample sample_reverb(const World &, math::Vec3 listener, std::uint32_t mask = ~0u) noexcept;

// Keep one per listener and mix destination. No audio handles or allocations.
class ReverbZoneRuntime {
    ReverbSample current_{};
    std::uint64_t worldId_{};

  public:
    float halfLifeSeconds{.08f}; // zero selects the instantaneous sample
    ReverbSample update(const World &, math::Vec3 listener, Seconds dt,
                        std::uint32_t mask = ~0u) noexcept;
    ReverbSample current() const noexcept { return current_; }
    void reset() noexcept { current_ = {}; worldId_ = 0; }
};

// Reserve an existing, uniquely named Reverb insert. A nonzero track takes
// precedence over the bus. Reordering or replacing the insert invalidates the
// binding until the caller updates it. No other effect or routing is changed.
struct ReverbSlot {
    audio::AudioMixTarget target{};
    std::size_t index{audio::MaxAudioInserts};
    std::string name;
};
enum class ReverbApplyResult { Applied, Unchanged, InvalidSlot, InvalidSample, PublishFailed };

// Snapshot edits are allocation-free and can be batched with other edits.
// The mixer and audio-system overloads publish on the control thread only,
// using the existing snapshot API which can allocate. Never call in a callback.
ReverbApplyResult apply_reverb(audio::AudioMixSnapshot &, const ReverbSlot &,
                              ReverbSample) noexcept;
ReverbApplyResult apply_reverb(audio::AudioMixer &, const ReverbSlot &, ReverbSample,
                              std::uint32_t rampFrames = 128);
ReverbApplyResult apply_reverb(audio::AudioSystem &, const ReverbSlot &, ReverbSample,
                              std::uint32_t rampFrames = 128);

void register_reverb_components(World &);

} // namespace shinkou::components
