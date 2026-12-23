#include "AnimationInternal.h"

#include <algorithm>
#include <cmath>

namespace shinkou::animation {
namespace {

// Returns the signed number of complete loop boundaries crossed. Reduce before adding so
// large integral multiples of the duration do not erase a small existing fractional time.
double step(double &time, bool &forward, PlaybackMode mode, double duration, double delta) noexcept {
    if (duration <= 0 || delta == 0)
        return 0;
    if (mode == PlaybackMode::Once) {
        time = std::clamp(time + delta, 0.0, duration);
        return 0;
    }
    if (mode == PlaybackMode::Loop) {
        const double next = time + delta;
        if (next >= 0 && next < duration) {
            time = next;
            return 0;
        }
        const double remainder = std::fmod(delta, duration);
        time += remainder;
        double loops = std::round((delta - remainder) / duration);
        if (time < 0) {
            time += duration;
            --loops;
        } else if (time >= duration) {
            time -= duration;
            ++loops;
        }
        return loops;
    }
    const double period = duration * 2;
    double phase = (forward ? time : period - time) + std::fmod(delta, period);
    if (phase < 0)
        phase += period;
    if (phase >= period)
        phase -= period;
    forward = phase < duration;
    time = forward ? phase : period - phase;
    return 0;
}

RootMotion compose(RootMotion a, RootMotion b) noexcept {
    return {a.translation + math::Rotate(a.rotation, b.translation),
            math::Normalize(a.rotation * b.rotation)};
}

RootMotion inverse(RootMotion v) noexcept {
    const auto rotation = math::Conjugate(v.rotation);
    return {math::Rotate(rotation, -v.translation), rotation};
}

RootMotion root_delta(const Skeleton &skeleton, const AnimationClip &clip, BoneIndex root,
                      double from, double to, double loops, RootMotionChannels channels) noexcept {
    if ((from == to && loops == 0) || root >= clip.track_count() || root >= skeleton.bone_count() ||
        (!skeleton.bindPose.empty() && root >= skeleton.bindPose.size()))
        return {};
    const auto sample = [&](double time) {
        SampleCursor cursor;
        const auto t = detail::sample_bone(skeleton, clip, root, static_cast<float>(time), cursor);
        const auto bind = skeleton.bindPose.empty() ? math::Transform{} : skeleton.bindPose[root];
        auto q = math::Normalize(t.rotation);
        if (channels.rotation == RootRotation::Yaw)
            q = detail::yaw_component(q * math::Conjugate(math::Normalize(bind.rotation)));
        else if (channels.rotation == RootRotation::None)
            q = {};
        return RootMotion{{channels.x ? t.position.x : 0.f, channels.y ? t.position.y : 0.f,
                           channels.z ? t.position.z : 0.f},
                          q};
    };
    RootMotion result = inverse(sample(from));
    if (loops != 0) {
        auto cycle = compose(sample(clip.duration()), inverse(sample(0)));
        if (loops < 0)
            cycle = inverse(cycle);
        // Exponentiate in O(log n) even across a large hitch, including turns between cycles.
        for (double n = std::abs(loops); n >= 1; n = std::floor(n * 0.5)) {
            if (std::fmod(n, 2.0) != 0)
                result = compose(result, cycle);
            if (n >= 2)
                cycle = compose(cycle, cycle);
        }
    }
    result = compose(result, sample(to));
    const auto t = result.translation;
    return math::IsFinite(t.x) && math::IsFinite(t.y) && math::IsFinite(t.z) ? result : RootMotion{};
}

} // namespace

void Animator::clear_step() noexcept {
    firedCount_ = 0;
    overflow_ = false;
    motion_ = {};
}

void Animator::cancel_fade() noexcept {
    outgoing_ = nullptr;
    fadeElapsed_ = fadeDuration_ = 0;
}

bool Animator::set_skeleton(const Skeleton &skeleton) noexcept {
    if (!skeleton.valid())
        return false;
    cancel_fade();
    clear_step();
    // Rebinding also invalidates the compiled joint indices if a rig was edited in place.
    layers_.reset();
    layerStates_.clear();
    unlayered_.clear();
    skeleton_ = &skeleton;
    pose_.reset_to_bind_pose(skeleton);
    cursors_.assign(skeleton.bone_count(), SampleCursor{});
    root_ = InvalidBone;
    if (clip_ && !clip_->valid_for(skeleton)) {
        clip_ = nullptr;
        time_ = 0;
    }
    dirty_ = false;
    evaluate();
    return true;
}

bool Animator::set_clip(const AnimationClip *clip) noexcept {
    if (clip && (!skeleton_ || !clip->valid_for(*skeleton_)))
        return false;
    clip_ = clip;
    if (!clip_ && skeleton_)
        pose_.reset_to_bind_pose(*skeleton_);
    seek(0);
    return true;
}

bool Animator::cross_fade(const AnimationClip &clip, float seconds, float startTime) {
    if (!skeleton_ || !math::IsFinite(seconds) || seconds < 0 || !math::IsFinite(startTime) ||
        !clip.valid_for(*skeleton_))
        return false;
    cross_fade_validated(clip, seconds, startTime);
    return true;
}

void Animator::cross_fade_validated(const AnimationClip &clip, float seconds, float startTime) {
    if (seconds == 0) {
        clip_ = &clip;
        seek(startTime);
    } else {
        // Freeze the base transition on interruption. The new frame applies the layers once.
        if (!clip_ || transitioning()) {
            if (dirty_)
                evaluate();
            fadeSource_ = layers_ && clip_ ? unlayered_ : pose_.local;
            outgoing_ = nullptr;
        } else {
            outgoing_ = clip_;
            outgoingTime_ = time_;
            outgoingCursors_ = cursors_;
            outgoingForward_ = forward_;
            outgoingSpeed_ = math::IsFinite(speed_) ? speed_ : 0;
            outgoingMode_ = mode_;
        }
        clip_ = &clip;
        time_ = std::clamp(startTime, 0.0f, clip.duration());
        forward_ = true;
        fadeDuration_ = seconds;
        fadeElapsed_ = 0;
        clear_step();
    }
    playing_ = true;
}

bool Animator::set_root_motion(BoneIndex root, bool removeFromPose) noexcept {
    return set_root_motion(root, RootMotionChannels{}, removeFromPose);
}

bool Animator::set_root_motion(BoneIndex root, RootMotionChannels channels,
                               bool removeFromPose) noexcept {
    if (channels.rotation > RootRotation::None)
        return false;
    if (root != InvalidBone && (!skeleton_ || root >= skeleton_->bone_count() ||
                                skeleton_->parents[root] != InvalidBone))
        return false;
    rootChannels_ = channels;
    root_ = root;
    removeRoot_ = removeFromPose;
    motion_ = {};
    evaluate();
    return true;
}

void Animator::stop() noexcept {
    playing_ = false;
    seek(0);
}

void Animator::seek(float time) noexcept {
    cancel_fade();
    clear_step();
    time_ = clip_ && !std::isnan(time) ? std::clamp(time, 0.0f, clip_->duration()) : 0;
    forward_ = true;
    dirty_ = false;
    evaluate();
}

// Open at departure and closed at arrival. A forward loop also enters time zero, a reverse
// loop enters duration when moving below zero. Ping-pong turns do not re-enter the endpoint.
void Animator::collect_events(double from, bool forward, double delta) noexcept {
    const auto &keys = clip_->events;
    const double duration = clip_->duration();
    if (keys.empty() || duration <= 0 || delta == 0)
        return;
    auto emit = [&](const AnimationEvent &event) {
        if (firedCount_ == fired_.size()) {
            overflow_ = true;
            return false;
        }
        fired_[firedCount_++] = event;
        return true;
    };
    bool increasing = (delta > 0) == (mode_ != PlaybackMode::PingPong || forward);
    double remaining = std::abs(delta);
    // With a non-empty valid table, at least one event fires every two complete segments.
    for (std::size_t segment = 0; remaining > 0; ++segment) {
        if (segment > 2 * fired_.size() + 3) {
            overflow_ = true;
            return;
        }
        const double distance = increasing ? duration - from : from;
        const double to = remaining >= distance ? (increasing ? duration : 0)
                                                 : from + (increasing ? remaining : -remaining);
        if (increasing) {
            auto it = std::upper_bound(keys.begin(), keys.end(), from,
                [](double t, const AnimationEvent &e) { return t < e.time; });
            for (; it != keys.end() && it->time <= to; ++it)
                if (!emit(*it))
                    return;
        } else {
            auto it = std::lower_bound(keys.begin(), keys.end(), from,
                [](const AnimationEvent &e, double t) { return e.time < t; });
            while (it != keys.begin() && (it - 1)->time >= to)
                if (!emit(*--it))
                    return;
        }
        if (remaining < distance || mode_ == PlaybackMode::Once)
            return;
        remaining -= distance;
        if (mode_ == PlaybackMode::PingPong) {
            from = to;
            increasing = !increasing;
        } else if (increasing) {
            from = 0;
            for (auto it = keys.begin(); it != keys.end() && it->time == 0; ++it)
                if (!emit(*it))
                    return;
        } else {
            if (!remaining)
                return;
            from = duration;
            for (auto it = keys.rbegin(); it != keys.rend() && it->time == duration; ++it)
                if (!emit(*it))
                    return;
        }
    }
}

void Animator::advance(float deltaSeconds) noexcept {
    clear_step();
    if (!playing_ || !clip_ || !skeleton_ || !math::IsFinite(deltaSeconds) ||
        !math::IsFinite(speed_) || deltaSeconds == 0)
        return;
    const double delta = static_cast<double>(deltaSeconds) * speed_;
    const double duration = clip_->duration();
    const auto from = time_;
    const bool wasForward = forward_;
    collect_events(from, forward_, delta);
    const auto loops = step(time_, forward_, mode_, duration, delta);
    if (root_ != InvalidBone && !transitioning())
        motion_ = root_delta(*skeleton_, *clip_, root_, from, time_, loops, rootChannels_);
    dirty_ = dirty_ || from != time_;
    if (transitioning()) {
        const double elapsed = std::abs(static_cast<double>(deltaSeconds));
        const double active = std::min(elapsed, fadeDuration_ - fadeElapsed_);
        const double signedActive = std::copysign(active, deltaSeconds);
        const auto before = outgoingTime_;
        const auto wraps = outgoing_ ? step(outgoingTime_, outgoingForward_, outgoingMode_,
            outgoing_->duration(), signedActive * outgoingSpeed_) : 0;
        if (root_ != InvalidBone) {
            const auto previous = outgoing_ ? root_delta(*skeleton_, *outgoing_, root_, before,
                                                         outgoingTime_, wraps, rootChannels_)
                                            : RootMotion{};
            // Split exactly at fade completion. The outgoing clip has no influence
            // on the tail, which must be composed in the blended root's frame.
            double boundary = time_, activeLoops = loops;
            if (active < elapsed) {
                boundary = from;
                bool direction = wasForward;
                activeLoops = step(boundary, direction, mode_, duration, signedActive * speed_);
            }
            const auto incoming =
                root_delta(*skeleton_, *clip_, root_, from, boundary, activeLoops, rootChannels_);
            const auto weight = static_cast<float>((fadeElapsed_ + active * 0.5) / fadeDuration_);
            motion_ = {math::Lerp(previous.translation, incoming.translation, weight),
                       math::Slerp(previous.rotation, incoming.rotation, weight)};
            if (active < elapsed)
                motion_ = compose(motion_, root_delta(*skeleton_, *clip_, root_, boundary, time_,
                                                      loops - activeLoops, rootChannels_));
        }
        fadeElapsed_ += elapsed;
        if (fadeElapsed_ >= fadeDuration_)
            cancel_fade();
        dirty_ = true;
    }
    if (mode_ == PlaybackMode::Once && !transitioning() &&
        ((delta > 0 && time_ >= duration) || (delta < 0 && time_ <= 0)))
        playing_ = false;
}

void Animator::update(float deltaSeconds) noexcept {
    advance(deltaSeconds);
    if (dirty_)
        evaluate();
}

void AnimationSystem::Entry::tick(float deltaSeconds) noexcept {
    if (interval && !countdown) {
        animator->update(deltaSeconds);
        countdown = interval - 1;
    } else {
        animator->advance(deltaSeconds);
        if (countdown)
            --countdown;
    }
}

void AnimationSystem::add(Animator &animator) {
    const auto inserted = slots_.emplace(&animator, animators_.size());
    if (!inserted.second)
        return;
    try {
        animators_.push_back({&animator});
    } catch (...) {
        slots_.erase(inserted.first);
        throw;
    }
}

void AnimationSystem::remove(Animator &animator) noexcept {
    const auto it = slots_.find(&animator);
    if (it == slots_.end())
        return;
    const auto index = it->second;
    if (index + 1 != animators_.size()) {
        animators_[index] = animators_.back();
        slots_.find(animators_[index].animator)->second = index;
    }
    animators_.pop_back();
    slots_.erase(it);
}

bool AnimationSystem::set_interval(Animator &animator, std::uint32_t interval,
                                   std::uint32_t phase) noexcept {
    const auto it = slots_.find(&animator);
    if (it == slots_.end())
        return false;
    auto &entry = animators_[it->second];
    entry.interval = interval;
    entry.countdown = interval ? phase % interval : 0;
    return true;
}

void AnimationSystem::update(float deltaSeconds) noexcept {
    for (auto &entry : animators_)
        entry.tick(deltaSeconds);
}

} // namespace shinkou::animation
