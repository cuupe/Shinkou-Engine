#pragma once

#include "shinkou/GameObject.h"
#include "shinkou/animation/Animation.h"

namespace shinkou::components {

// One independent local TRS track per binding slot. The native clip also
// supplies scalar curves and timed events, including event-only sequences.
// A published resource contains no World ids and can be shared across worlds.
class TimelineResource final {
    friend class TimelinePlayerComponent;
    std::shared_ptr<const animation::AnimationResource> animation_;
    std::vector<std::uint8_t> channels_;
    std::size_t encodedSize_{};

    TimelineResource() = default;

  public:
    TimelineResource(const TimelineResource &) = delete;
    TimelineResource &operator=(const TimelineResource &) = delete;
    // Reject invalid/unsorted keys, empty tracks and oversized scene arrays.
    static std::shared_ptr<const TimelineResource> publish(animation::AnimationClip clip);
    std::size_t track_count() const noexcept { return channels_.size(); }
    Seconds duration() const noexcept;
    // Editable copy. Changes require publishing a new immutable resource.
    animation::AnimationClip copy_clip() const;
};

class TimelinePlayerComponent final : public Component {
    struct Slot {
        ObjectRef target{};
        GameObject *cached{}; // borrowed only until the next composition change
    };
    std::shared_ptr<const TimelineResource> resource_;
    std::vector<Slot> slots_;
    std::uint64_t revision_{};
    animation::Animator player_;
    bool playing_{true};

    void apply() noexcept;
    PropertyValue encode() const;
    bool decode(const PropertyValue &);

  public:
    static constexpr bool allowMultiple = true;
    animation::PlaybackMode mode{animation::PlaybackMode::Once};
    float speed{1};

    std::string_view type_name() const noexcept override { return "TimelinePlayer"; }

    // The optional list is indexed by track. Zero leaves a slot unbound.
    // Multiple tracks may address one object if their channels are disjoint.
    // Bind resets the playhead, preserving this instance's play/pause setting.
    bool bind(std::shared_ptr<const TimelineResource> resource,
              const std::vector<ObjectRef> &targets = {});
    void unbind() noexcept;
    const auto &resource() const noexcept { return resource_; }
    bool set_target(std::size_t track, const GameObject &target) noexcept;
    bool clear_target(std::size_t track) noexcept;
    ObjectRef target(std::size_t track) const noexcept;

    bool playing() const noexcept { return playing_; }
    Seconds time() const noexcept { return player_.time(); }
    Seconds duration() const noexcept { return resource_ ? resource_->duration() : 0; }
    void play() noexcept;
    void pause() noexcept;
    void stop() noexcept;    // rewind to zero and pause
    bool restart() noexcept; // start at duration for negative speed
    bool seek(Seconds time) noexcept; // clamp and sample without firing events
    float sample_curve(std::size_t index, float fallback = 0) const noexcept;

    // Open at departure, closed at arrival. Forward loops also enter zero.
    // The native fixed 32-event window is replaced each step and cleared on seek.
    math::ConstArrayView<animation::AnimationEvent> events() const noexcept {
        return player_.events();
    }
    bool events_overflowed() const noexcept { return player_.events_overflowed(); }

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds) override;
    void on_disable() override;
};

void register_timeline_components(World &world);
} // namespace shinkou::components
