#pragma once
#include "shinkou/animation/Animation.h"
#include <array>
#include <filesystem>

namespace shinkou::locomotion {
enum class Action : unsigned { Idle, Walk, Run, EvadeFront, EvadeBack, Count };
inline constexpr std::array<const char *, unsigned(Action::Count)> Names{
    "Idle", "Walk", "Run", "Evade_Front", "Evade_Back"};

struct Motions {
    std::shared_ptr<const animation::Skeleton> rig;
    animation::BoneIndex root{animation::InvalidBone};
    std::array<animation::AnimationClip, Names.size()> clips;
    const auto &operator[](Action state) const {
        return clips[unsigned(state)];
    }
};
Motions import_anbi(const std::filesystem::path &, std::shared_ptr<const animation::Skeleton>);

struct Keys {
    bool w{}, a{}, s{}, d{}, run{}, evade{}, pause{}, quit{};
};

// Borrows an immutable motion set. Each actor has its own clock and root delta.
class Character {
    const Motions &motions_;
    animation::Animator player_;
    Action action_{Action::Idle};
    Keys previous_;
    float yaw_{}, cooldown_{};
    double clock_{};
    math::Vec3 position_{};
    bool paused_{}, quit_{};
    void enter(Action, float fade);
    void advance(const Keys &, bool dodge, float seconds);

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
