#include "Locomotion.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace shinkou::locomotion {
using namespace animation;
namespace {
bool stride(Action a) {
    return a == Action::Walk || a == Action::Run;
}
bool evade(Action a) {
    return a == Action::EvadeFront || a == Action::EvadeBack;
}
} // namespace
Character::Character(const Motions &motions) : motions_(motions) {
    if (!motions.rig || !player_.set_skeleton(*motions.rig) || motions.root == InvalidBone ||
        !player_.set_root_motion(motions.root, {true, false, true, RootRotation::None}) ||
        !player_.set_clip(&motions[action_]))
        throw std::runtime_error("Invalid locomotion binding");
    player_.set_playback_mode(PlaybackMode::Loop);
}
void Character::enter(Action next, float fade) {
    if (next == action_)
        return;
    // Both stride loops start on the same foot. Preserve the phase through a speed change.
    const auto &clip = motions_[next];
    const auto start = stride(next) && stride(action_)
                           ? player_.time() / player_.clip()->duration() * clip.duration()
                           : 0.f;
    if (!player_.cross_fade(clip, fade, start))
        throw std::runtime_error("Cannot enter motion");
    player_.set_playback_mode(evade(next) ? PlaybackMode::Once : PlaybackMode::Loop);
    player_.set_speed(next == Action::Walk ? .70f : 1.f);
    action_ = next;
}
void Character::advance(const Keys &keys, bool dodge, float dt) {
    const int x = int(keys.d) - int(keys.a), z = int(keys.w) - int(keys.s);
    const bool moving = x || z;
    const auto desired = moving ? (keys.run ? Action::Run : Action::Walk) : Action::Idle;
    const float heading = moving ? std::atan2(float(-x), float(-z)) : yaw_;
    cooldown_ = std::max(0.f, cooldown_ - dt);
    if (evade(action_)) {
        // The remaining tail is a return to idle. Movement may cancel only that recovery.
        const float recovery = action_ == Action::EvadeFront ? .60f : .46f;
        if (!player_.playing() || (moving && player_.time() >= recovery))
            enter(desired, .13f);
    } else if (dodge && cooldown_ <= 0) {
        yaw_ = heading;
        enter(moving ? Action::EvadeFront : Action::EvadeBack, .055f);
        cooldown_ = .78f;
    } else {
        enter(desired, .12f);
    }
    if (!evade(action_) && moving) {
        const float turn = std::remainder(heading - yaw_, math::TwoPi);
        yaw_ = std::remainder(yaw_ + std::clamp(turn, -22.f * dt, 22.f * dt), math::TwoPi);
    }
    player_.update(dt);
    // Translation is authored in PMX units. The player removes the same channels
    // from the render pose, including through loop seams and interrupted fades.
    const auto offset = player_.root_motion().translation;
    // Steering is camera-relative even while the character turns to face the input.
    const auto travelHeading = stride(action_) ? heading : yaw_;
    position_ += math::Rotate(math::FromAxisAngle({0, 1, 0}, travelHeading), offset);
    clock_ += dt;
}
void Character::tick(Keys keys, float dt) {
    quit_ |= keys.quit;
    if (quit_ || !math::IsFinite(dt) || dt < 0)
        return;
    if (keys.pause && !previous_.pause)
        paused_ = !paused_;
    bool dodge = keys.evade && !previous_.evade;
    previous_ = keys;
    if (paused_)
        return;
    // Bound the cost of a stall and keep transitions stable at low frame rates.
    dt = std::min(dt, .1f);
    const auto steps = std::max(1, int(std::ceil(dt * 60.f)));
    for (int i = 0; i < steps; ++i)
        advance(keys, dodge && i == 0, dt / steps);
}
} // namespace shinkou::locomotion
