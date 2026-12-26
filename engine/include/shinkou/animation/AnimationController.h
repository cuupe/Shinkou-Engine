#pragma once

#include "shinkou/animation/Animation.h"

#include <optional>

namespace shinkou::animation {

constexpr std::size_t InvalidAnimationIndex = (std::numeric_limits<std::size_t>::max)();
constexpr std::size_t AnyState = InvalidAnimationIndex;

enum class ParameterType : std::uint8_t { Float, Bool, Trigger };
enum class ConditionOp : std::uint8_t {
    Greater, GreaterEqual, Less, LessEqual, Equal, NotEqual, IsTrue, IsFalse, Triggered
};
enum class Interruption : std::uint8_t { Never, HigherPriority, Always };

struct AnimationParameter {
    std::string name;
    ParameterType type{ParameterType::Float};
    float initial{}; // Bool accepts 0 or 1. Triggers always start clear.
};

struct AnimationState {
    std::string name;
    const AnimationClip *clip{};
    PlaybackMode mode{PlaybackMode::Loop};
    float speed{1};
    std::optional<float> startTime{}; // Normalized. Defaults to 1 for reverse play, 0 otherwise.
};

struct TransitionCondition {
    std::size_t parameter{};
    ConditionOp op{ConditionOp::IsTrue};
    float threshold{};
};

struct AnimationTransition {
    std::size_t from{AnyState}, to{};
    std::vector<TransitionCondition> conditions; // All must match. Empty means unconditional.
    float fadeSeconds{};
    int priority{};
    // Normalized clip marker. Once remains eligible past it. Loop and PingPong
    // require a crossing, including wraps, reflections and multi-cycle steps.
    std::optional<float> exitTime{};
    Interruption interruption{Interruption::HigherPriority}; // Policy during this edge's fade.
};

// Configuration can be shared across instances. Resolve names once, then use
// vector indices for conditions and parameter writes. Missing names return InvalidAnimationIndex.
struct AnimationStateMachine {
    std::vector<AnimationParameter> parameters;
    std::vector<AnimationState> states;
    std::vector<AnimationTransition> transitions;
    std::size_t entry{};

    std::size_t find_parameter(std::string_view name) const noexcept;
    std::size_t find_state(std::string_view name) const noexcept;
};

class AnimationController {
    const AnimationStateMachine *machine_{};
    Animator animator_;
    std::vector<float> values_;
    // Consecutive ranges of transition indices per state, followed by the AnyState range.
    std::vector<std::size_t> offsets_, order_;
    std::size_t state_{InvalidAnimationIndex};
    const AnimationTransition *active_{};

    bool write(std::size_t index, ParameterType type, float value) noexcept;
    bool reaches(float marker, double delta) const noexcept;
    const AnimationTransition *select(float deltaSeconds) const noexcept;
    void enter(std::size_t state, const AnimationTransition *edge) noexcept;

  public:
    // Machine, skeleton and clips are borrowed and must remain immutable and alive.
    // Bind validates and prepares all storage. Failure preserves the previous binding.
    bool bind(const Skeleton &skeleton, const AnimationStateMachine &machine);
    bool bind(const Skeleton &, AnimationStateMachine &&) = delete;
    bool bind(Skeleton &&, const AnimationStateMachine &) = delete;

    bool set_layers(std::shared_ptr<const AnimationLayers> layers) {
        return animator_.set_layers(std::move(layers));
    }
    bool set_layer_weight(std::size_t layer, float weight) noexcept {
        return animator_.set_layer_weight(layer, weight);
    }
    bool set_layer_parameter(std::size_t layer, math::Vec2 value) noexcept {
        return animator_.set_layer_parameter(layer, value);
    }
    bool set_float(std::size_t index, float value) noexcept;
    bool set_bool(std::size_t index, bool value) noexcept;
    bool trigger(std::size_t index) noexcept;
    bool reset_trigger(std::size_t index) noexcept;
    bool set_root_motion(BoneIndex root, bool removeFromPose = true) noexcept {
        return animator_.set_root_motion(root, removeFromPose);
    }
    std::size_t state() const noexcept { return state_; }
    const Animator &animator() const noexcept { return animator_; }
    // Post-sampling modifiers may edit this controller's pose without taking
    // ownership of its player or changing playback and transition state.
    Pose &output_pose() noexcept { return animator_.pose(); }

    // One edge per step. Larger priority wins, then specific source over AnyState,
    // then declaration order. Only the winner consumes its triggers. An active
    // fade's interruption policy is tested at frame start. Ungated edges enter
    // before advancing. Exit markers switch at frame end, preserving source events
    // and root motion from the complete frame. A cut evaluates its new pose immediately.
    void advance(float deltaSeconds) noexcept;
    void clear_step() noexcept { animator_.clear_step(); }
    void evaluate() noexcept { animator_.evaluate(); }
    void update(float deltaSeconds) noexcept;
};

} // namespace shinkou::animation
