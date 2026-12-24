#include "Locomotion.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace shinkou::locomotion {
using namespace animation;
namespace {
using A = Action;
constexpr float strideEntry = 40.f / 60; // Both starts reach the first loop contact here.
bool stride(A a) {
    return a == A::Walk || a == A::Run;
}
bool starting(A a) {
    return a == A::WalkStart || a == A::RunStart;
}
bool evade(A a) {
    return a == A::EvadeFront || a == A::EvadeBack;
}
bool locomotion(A a) {
    return starting(a) || stride(a) || a == A::RunEnd || a == A::Idle || a == A::Afk;
}
bool recovery(A a) {
    switch (a) {
    case A::End1:
    case A::End2:
    case A::End3:
    case A::End4:
    case A::Perfect4End:
    case A::Branch4End:
    case A::Branch4PEnd:
    case A::SwitchEnd:
    case A::ExEnd:
    case A::ReflectEnd:
        return true;
    default:
        return false;
    }
}
float wrap(float angle) {
    return std::remainder(angle, math::TwoPi);
}
} // namespace

Character::Character(const Motions &motions) : motions_(motions) {
    if (!motions.rig || !player_.set_skeleton(*motions.rig) || motions.root == InvalidBone ||
        !player_.set_root_motion(motions.root, {true, false, true, RootRotation::Yaw}) ||
        !player_.set_clip(&motions[action_]))
        throw std::runtime_error("Invalid locomotion binding");
    player_.set_playback_mode(PlaybackMode::Loop);
}

void Character::enter(Action next, float fade, float start) {
    // An interrupted cross-fade freezes the outgoing pose. Preserve its measured
    // velocity with the same fading weight instead of dropping a frame of travel.
    carryRemaining_ = carryDuration_ = player_.transitioning() ? fade : 0;
    carry_ = velocity_;
    if (!player_.cross_fade(motions_[next], fade, start))
        throw std::runtime_error("Cannot enter motion");
    player_.set_playback_mode(next == A::Idle || stride(next) ? PlaybackMode::Loop
                                                              : PlaybackMode::Once);
    player_.set_speed(next == A::Walk || next == A::WalkStart ? .70f : 1.f);
    action_ = next;
    entryYaw_ = yaw_;
    buffered_ = A::Count;
    idleTime_ = 0;
}

void Character::steer(bool moving, bool run, float heading) {
    const auto t = player_.time();
    if (!moving) {
        if (starting(action_) && t < .15f) {
            // A tap commits the heading, but should not launch a full stopping stride.
            enter(A::Idle, .16f);
        } else if (stride(action_) || starting(action_)) {
            enter(A::RunEnd, action_ == A::Walk ? .18f : .22f);
        } else if (action_ != A::Idle && !player_.playing()) {
            enter(A::Idle, .16f);
        } else if (action_ == A::Idle && idleTime_ >= 12) {
            enter(A::Afk, .3f);
        }
        return;
    }
    desiredYaw_ = heading;
    const auto loop = run ? A::Run : A::Walk;
    const auto start = run ? A::RunStart : A::WalkStart;
    if (stride(action_) && std::abs(wrap(heading - yaw_)) > 2.8f) {
        manualTurn_ = false;
        enter(A::TurnBack, .10f);
    } else if (starting(action_)) {
        if (t >= strideEntry) {
            enter(loop, .065f, t - strideEntry);
        } else if (action_ != start) {
            enter(start, .12f, t);
        }
    } else if (stride(action_)) {
        if (action_ != loop)
            enter(loop, .15f, t / player_.clip()->duration() * motions_[loop].duration());
    } else if (action_ == A::RunEnd && t < .25f) {
        enter(loop, .15f);
    } else {
        enter(start, .075f);
    }
}

void Character::decide(const Keys &keys, bool dodge, Action cmd, bool moving, float heading) {
    const float t = player_.time();
    if (cmd == A::Idle) {
        desiredYaw_ = yaw_;
        enter(A::Idle, .2f);
        return;
    }
    if (action_ == A::Die)
        return;
    if (dodge && cooldown_ <= 0 && !evade(action_)) {
        if (moving)
            yaw_ = heading;
        desiredYaw_ = yaw_;
        enter(moving ? A::EvadeFront : A::EvadeBack, .055f);
        cooldown_ = .78f;
        return;
    }

    // Collect a click before the contact frame. Without a follow-up the authored
    // recovery at the end of this attack plays instead.
    if (action_ == A::Attack1 || action_ == A::Attack2 || action_ == A::Attack3) {
        if (action_ == A::Attack3 && (cmd == A::Branch1 || cmd == A::Branch1P)) {
            buffered_ = cmd == A::Branch1 ? A::Branch4 : A::Branch4P;
            cmd = A::Count;
        } else if (cmd == A::Attack1 || (keys.attack && t >= .10f && buffered_ == A::Count)) {
            buffered_ = action_ == A::Attack1   ? A::Attack2
                        : action_ == A::Attack2 ? A::Attack3
                        : keys.run              ? A::Perfect4
                                                : A::Attack4;
            if (cmd == A::Attack1)
                cmd = A::Count;
        }
        const float contact = action_ == A::Attack1     ? 20
                              : action_ == A::Attack2   ? 18
                              : buffered_ == A::Attack4 ? 47
                                                        : 45;
        if (cmd == A::Count && buffered_ != A::Count && t >= contact / 60.f) {
            enter(buffered_, .085f);
            return;
        }
    }
    if (cmd != A::Count) {
        if (cmd == A::Attack1 && (action_ == A::Run || action_ == A::RunStart))
            cmd = A::Rush;
        manualTurn_ = cmd == A::TurnBack;
        desiredYaw_ = moving && !turning(cmd) ? heading : yaw_;
        enter(cmd, .10f);
        return;
    }
    if (locomotion(action_)) {
        steer(moving, keys.run, heading);
        return;
    }
    if (action_ == A::TurnBack) {
        // The take turns in its first 20 frames, then runs back. A released key
        // can cancel the run-out, never the actual pivot.
        if (!manualTurn_ && moving)
            desiredYaw_ = heading;
        if (!manualTurn_ && t >= .35f && (!moving || std::abs(wrap(desiredYaw_ - yaw_)) > .35f)) {
            enter(moving ? (keys.run ? A::RunStart : A::WalkStart) : A::RunEnd, .16f);
        } else if (moving && t >= 55.f / 60) {
            // Frame 55 matches the lead foot of Run. Blend while both roots
            // are travelling; holding the last frame would introduce a stop.
            desiredYaw_ = heading;
            enter(keys.run ? A::Run : A::Walk, .12f, t - 55.f / 60);
        } else if (!player_.playing()) {
            enter(A::RunEnd, .16f);
        }
        return;
    }
    const bool cancel = recovery(action_) || action_ == A::Quest ||
                        (action_ == A::EvadeFront && t >= .60f) ||
                        (action_ == A::EvadeBack && t >= .46f);
    if (moving && cancel) {
        desiredYaw_ = heading;
        enter(keys.run ? A::Run : A::Walk, .15f);
    } else if (!player_.playing()) {
        const auto next = info(action_).next;
        if (next == A::Idle && moving) {
            desiredYaw_ = heading;
            enter(keys.run ? A::RunStart : A::WalkStart, .12f);
        } else {
            enter(next, next == A::Idle ? .16f : .065f);
        }
    }
}

void Character::advance(const Keys &keys, bool dodge, Action cmd, float dt) {
    const int x = int(keys.d) - int(keys.a), z = int(keys.w) - int(keys.s);
    const bool moving = x || z;
    const float heading =
        moving ? wrap(std::atan2(float(-x), float(-z)) + keys.cameraYaw) : desiredYaw_;
    cooldown_ = std::max(0.f, cooldown_ - dt);
    decide(keys, dodge, cmd, moving, heading);
    const float before = yaw_;
    player_.update(dt);
    if (turning(action_)) {
        // Root deltas are relative to the preceding facing. The absolute
        // rotation keeps the full half-turn even through an entry fade.
        const auto q =
            player_.clip()->sample_local(*motions_.rig, motions_.root, player_.time()).rotation;
        yaw_ = wrap(entryYaw_ + 2.f * std::atan2(q.y, q.w));
        if (action_ != A::TurnBack || manualTurn_)
            desiredYaw_ = yaw_;
    } else {
        // The target persists after release, including a down/up pair in one frame.
        const float turn = wrap(desiredYaw_ - yaw_);
        const float step = std::min(22.f * dt, std::abs(turn) * (1 - std::exp(-36.f * dt)));
        yaw_ = std::abs(turn) < .001f ? desiredYaw_ : wrap(yaw_ + std::copysign(step, turn));
    }
    const float direction = turning(action_) ? before
                            : stride(action_) || starting(action_) || action_ == A::RunEnd
                                ? desiredYaw_
                                : yaw_;
    auto delta =
        math::Rotate(math::FromAxisAngle({0, 1, 0}, direction), player_.root_motion().translation);
    if (carryRemaining_ > 0) {
        const float active = std::min(dt, carryRemaining_);
        delta += carry_ * (active * (carryRemaining_ - active * .5f) / carryDuration_);
        carryRemaining_ -= active;
    }
    if (dt > 0)
        velocity_ = delta / dt;
    position_ += delta;
    if (action_ == A::Idle)
        idleTime_ += dt;
    clock_ += dt;
}
void Character::tick(Keys keys, float dt) {
    quit_ |= keys.quit;
    if (quit_ || !math::IsFinite(dt) || dt < 0 || !math::IsFinite(keys.cameraYaw))
        return;
    if (keys.pause && !previous_.pause)
        paused_ = !paused_;
    const bool dodge = keys.evade && !previous_.evade;
    auto command = keys.command;
    if (command == A::Count && keys.attack && !previous_.attack)
        command = A::Attack1;
    previous_ = keys;
    if (paused_)
        return;
    dt = std::min(dt, .1f);
    const auto steps = std::max(1, int(std::ceil(dt * 60.f)));
    for (int i = 0; i < steps; ++i)
        advance(keys, dodge && i == 0, i ? A::Count : command, dt / steps);
}
} // namespace shinkou::locomotion
