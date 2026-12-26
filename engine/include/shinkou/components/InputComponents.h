#pragma once

#include "shinkou/GameObject.h"
#include "shinkou/input/InputSystem.h"

namespace shinkou::components {

struct ActionSample {
    float value{};
    input::ActionState state{input::ActionState::Up};
    bool bound{};

    bool pressed() const noexcept { return state == input::ActionState::Pressed; }
    bool released() const noexcept { return state == input::ActionState::Released; }
    bool down() const noexcept { return pressed() || state == input::ActionState::Held; }
};

// Action names are local to this player. The prefix selects a set of actions
// already bound by the host, e.g. "P1." + "Jump". Controls stay in InputSystem.
class PlayerInputComponent final : public Component {
    struct Slot {
        std::string name;
        std::string key;
        ActionSample sample;
    };
    std::string prefix_;
    std::vector<Slot> slots_;
    ActionSample read(std::string_view name, std::size_t &hint) const noexcept;
    void clear_samples() noexcept;
    void sample(const input::InputSystem &) noexcept;
    friend class InputReceiverComponent;
    friend void sample_game_input(World &, const input::InputSystem &, bool) noexcept;

  public:
    PlayerInputComponent();
    std::string_view type_name() const noexcept override { return "PlayerInput"; }
    bool configure(std::string prefix, const std::vector<std::string> &names);
    const std::string &prefix() const noexcept { return prefix_; }
    std::size_t action_count() const noexcept { return slots_.size(); }
    ActionSample action(std::string_view name) const noexcept;
    ActionSample action_at(std::size_t index) const noexcept;

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_disable() override { clear_samples(); }
};

// Multiple receivers can observe a single action. An empty source searches
// self, then ancestors. A missing explicit reference never falls back to a
// different player while the scene is running.
class InputReceiverComponent final : public Component {
    std::size_t xHint_{}, yHint_{};
    ActionSample x_{}, y_{};
    math::Vec2 axes_{};
    void clear_samples() noexcept;
    void sample() noexcept;
    friend void sample_game_input(World &, const input::InputSystem &, bool) noexcept;

  public:
    static constexpr bool allowMultiple = true;
    ObjectRef source{};
    std::string action{"Jump"};
    std::string verticalAction{};
    float deadZone{}, sensitivity{1};
    bool clampMagnitude{true};

    std::string_view type_name() const noexcept override { return "InputReceiver"; }
    ActionSample primary() const noexcept { return x_; }
    ActionSample secondary() const noexcept { return y_; }
    math::Vec2 axes() const noexcept { return axes_; }
    bool pressed() const noexcept { return x_.pressed(); }
    bool down() const noexcept { return x_.down(); }
    bool released() const noexcept { return x_.released(); }

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_disable() override { clear_samples(); }
};

// Engine::tick calls this after polling and before gameplay. Standalone worlds
// should call it once per poll. No device access or user callbacks during routing.
void sample_game_input(World &, const input::InputSystem &, bool enabled = true) noexcept;
void register_input_components(World &);
} // namespace shinkou::components
