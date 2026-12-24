#pragma once
#include "shinkou/animation/Animation.h"
#include <array>
#include <filesystem>

namespace shinkou::locomotion {
enum class Action : unsigned {
#define MOTION(id, file, label, next) id,
#include "Actions.inc"
#undef MOTION
    Count
};
struct ActionInfo {
    const char *file;
    const wchar_t *label;
    Action next;
};
inline constexpr std::array<ActionInfo, unsigned(Action::Count)> Actions{{
#define MOTION(id, file, label, next) {file, label, Action::next},
#include "Actions.inc"
#undef MOTION
}};
constexpr auto &info(Action action) {
    return Actions[unsigned(action)];
}
constexpr bool turning(Action a) {
    return a == Action::TurnBack || a == Action::SwitchOut || a == Action::FlyBack;
}

struct Motions {
    std::shared_ptr<const animation::Skeleton> rig;
    animation::BoneIndex root{animation::InvalidBone};
    std::array<animation::AnimationClip, Actions.size()> clips;
    const auto &operator[](Action state) const {
        return clips[unsigned(state)];
    }
};
Motions import_anbi(const std::filesystem::path &, std::shared_ptr<const animation::Skeleton>);

struct Keys {
    bool w{}, a{}, s{}, d{}, run{}, evade{}, pause{}, quit{};
    float cameraYaw{};
    bool attack{};                 // Hold for the four-hit chain.
    Action command{Action::Count}; // Single press, consumed once even on a long frame.
};

// Borrows an immutable motion set. Each actor has its own clock and root delta.
class Character {
    const Motions &motions_;
    animation::Animator player_;
    Action action_{Action::Idle};
    Keys previous_;
    Action buffered_{Action::Count};
    float yaw_{}, desiredYaw_{}, entryYaw_{}, cooldown_{}, idleTime_{};
    float carryDuration_{}, carryRemaining_{};
    math::Vec3 velocity_{}, carry_{};
    bool manualTurn_{};
    double clock_{};
    math::Vec3 position_{};
    bool paused_{}, quit_{};
    void enter(Action, float fade, float start = 0);
    void steer(bool moving, bool run, float heading);
    void decide(const Keys &, bool dodge, Action command, bool moving, float heading);
    void advance(const Keys &, bool dodge, Action command, float seconds);

  public:
    explicit Character(const Motions &);
    Character(Motions &&) = delete;
    void tick(Keys, float seconds);
    bool paused() const {
        return paused_;
    }
    bool quit() const {
        return quit_;
    }
    float clock() const {
        return static_cast<float>(clock_);
    }
    Action action() const {
        return action_;
    }
    const auto &player() const {
        return player_;
    }
    math::Transform transform() const {
        return {position_, math::FromAxisAngle({0, 1, 0}, yaw_)};
    }
};
} // namespace shinkou::locomotion
