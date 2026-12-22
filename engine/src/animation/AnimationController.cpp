#include "shinkou/animation/AnimationController.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_set>

namespace shinkou::animation {
namespace {

template <class T>
std::size_t find_named(const std::vector<T> &items, std::string_view name) noexcept {
    for (std::size_t i = 0; i < items.size(); ++i)
        if (items[i].name == name)
            return i;
    return InvalidAnimationIndex;
}

bool normalized(std::optional<float> value) noexcept {
    return !value || (*value >= 0 && *value <= 1);
}

bool valid_condition(const AnimationStateMachine &machine, const TransitionCondition &c) noexcept {
    if (c.parameter >= machine.parameters.size() || !math::IsFinite(c.threshold))
        return false;
    const auto type = machine.parameters[c.parameter].type;
    switch (c.op) {
    case ConditionOp::Greater:
    case ConditionOp::GreaterEqual:
    case ConditionOp::Less:
    case ConditionOp::LessEqual:
    case ConditionOp::Equal:
    case ConditionOp::NotEqual:
        return type == ParameterType::Float;
    case ConditionOp::IsTrue:
    case ConditionOp::IsFalse:
        return type == ParameterType::Bool;
    case ConditionOp::Triggered:
        return type == ParameterType::Trigger;
    }
    return false;
}

bool valid_machine(const Skeleton &skeleton, const AnimationStateMachine &machine) {
    if (machine.entry >= machine.states.size())
        return false;
    std::unordered_set<std::string_view> names;
    for (const auto &p : machine.parameters) {
        if (p.name.empty() || !names.insert(p.name).second || !math::IsFinite(p.initial))
            return false;
        if (p.type != ParameterType::Float && !(p.type == ParameterType::Trigger && p.initial == 0) &&
            !(p.type == ParameterType::Bool && (p.initial == 0 || p.initial == 1)))
            return false;
    }
    names.clear();
    std::unordered_set<const AnimationClip *> checked;
    for (const auto &s : machine.states) {
        if (!s.clip || s.name.empty() || !names.insert(s.name).second || !math::IsFinite(s.speed) ||
            !normalized(s.startTime) ||
            (s.mode != PlaybackMode::Once && s.mode != PlaybackMode::Loop &&
             s.mode != PlaybackMode::PingPong))
            return false;
        if (checked.insert(s.clip).second && !s.clip->valid_for(skeleton))
            return false;
    }
    for (const auto &edge : machine.transitions) {
        if ((edge.from != AnyState && edge.from >= machine.states.size()) ||
            edge.to >= machine.states.size() || edge.from == edge.to ||
            !math::IsFinite(edge.fadeSeconds) || edge.fadeSeconds < 0 || !normalized(edge.exitTime) ||
            (edge.interruption != Interruption::Never &&
             edge.interruption != Interruption::HigherPriority &&
             edge.interruption != Interruption::Always))
            return false;
        for (const auto &c : edge.conditions)
            if (!valid_condition(machine, c))
                return false;
    }
    return true;
}

bool matches(float value, const TransitionCondition &c) noexcept {
    switch (c.op) {
    case ConditionOp::Greater: return value > c.threshold;
    case ConditionOp::GreaterEqual: return value >= c.threshold;
    case ConditionOp::Less: return value < c.threshold;
    case ConditionOp::LessEqual: return value <= c.threshold;
    case ConditionOp::Equal: return value == c.threshold;
    case ConditionOp::NotEqual: return value != c.threshold;
    case ConditionOp::IsTrue:
    case ConditionOp::Triggered: return value != 0;
    case ConditionOp::IsFalse: return value == 0;
    }
    return false;
}

} // namespace

std::size_t AnimationStateMachine::find_parameter(std::string_view name) const noexcept {
    return find_named(parameters, name);
}

std::size_t AnimationStateMachine::find_state(std::string_view name) const noexcept {
    return find_named(states, name);
}

bool AnimationController::bind(const Skeleton &skeleton, const AnimationStateMachine &machine) {
    if (!valid_machine(skeleton, machine))
        return false;
    AnimationController next;
    if (!next.animator_.set_skeleton(skeleton))
        return false;
    next.machine_ = &machine;
    next.animator_.outgoingCursors_.resize(skeleton.bone_count());
    next.animator_.fadeSource_.resize(skeleton.bone_count());
    next.values_.reserve(machine.parameters.size());
    for (const auto &parameter : machine.parameters)
        next.values_.push_back(parameter.initial);

    // Sort indices, keeping shared asset data and declared tie order intact.
    next.order_.resize(machine.transitions.size());
    std::iota(next.order_.begin(), next.order_.end(), std::size_t{0});
    std::stable_sort(next.order_.begin(), next.order_.end(), [&](std::size_t a, std::size_t b) {
        const auto &left = machine.transitions[a];
        const auto &right = machine.transitions[b];
        return left.from == right.from ? left.priority > right.priority : left.from < right.from;
    });
    next.offsets_.resize(machine.states.size() + 2);
    for (const auto &edge : machine.transitions)
        ++next.offsets_[(edge.from == AnyState ? machine.states.size() : edge.from) + 1];
    std::partial_sum(next.offsets_.begin(), next.offsets_.end(), next.offsets_.begin());
    next.enter(machine.entry, nullptr);
    *this = std::move(next);
    return true;
}

bool AnimationController::write(std::size_t index, ParameterType type, float value) noexcept {
    if (index >= values_.size() || machine_->parameters[index].type != type)
        return false;
    values_[index] = value;
    return true;
}

bool AnimationController::set_float(std::size_t index, float value) noexcept {
    return math::IsFinite(value) && write(index, ParameterType::Float, value);
}

bool AnimationController::set_bool(std::size_t index, bool value) noexcept {
    return write(index, ParameterType::Bool, value ? 1.0f : 0.0f);
}

bool AnimationController::trigger(std::size_t index) noexcept {
    return write(index, ParameterType::Trigger, 1);
}

bool AnimationController::reset_trigger(std::size_t index) noexcept {
    return write(index, ParameterType::Trigger, 0);
}

bool AnimationController::reaches(float marker, double delta) const noexcept {
    const double duration = animator_.clip_->duration();
    const double target = marker * duration;
    const double from = animator_.time_;
    if (animator_.mode_ == PlaybackMode::Once) {
        const bool reverse = delta < 0 || (delta == 0 && animator_.speed_ < 0);
        return reverse ? from + delta <= target : from + delta >= target;
    }
    if (delta == 0 || duration == 0)
        return false;
    // Check the next occurrence in unfolded time, excluding departure and including
    // arrival. No loop counters or iteration over every elapsed cycle are required.
    const bool pingPong = animator_.mode_ == PlaybackMode::PingPong;
    const double period = pingPong ? 2 * duration : duration;
    const double phase = pingPong && !animator_.forward_ ? period - from : from;
    const auto crosses = [&](double point) {
        double distance = delta > 0 ? point - phase : phase - point;
        if (distance <= 0)
            distance += period;
        return std::abs(delta) >= distance;
    };
    return crosses(target) || (pingPong && target > 0 && target < duration &&
                               crosses(period - target));
}

const AnimationTransition *AnimationController::select(float deltaSeconds) const noexcept {
    const double delta = animator_.playing_ ? static_cast<double>(deltaSeconds) * animator_.speed_ : 0;
    const AnimationTransition *best = nullptr;
    const auto consider = [&](std::size_t source) {
        for (auto i = offsets_[source]; i < offsets_[source + 1]; ++i) {
            const auto &edge = machine_->transitions[order_[i]];
            if (best && edge.priority <= best->priority)
                break;
            if (active_ && active_->interruption == Interruption::HigherPriority &&
                edge.priority <= active_->priority)
                break;
            if (edge.to == state_ || (edge.exitTime && !reaches(*edge.exitTime, delta)))
                continue;
            if (std::all_of(edge.conditions.begin(), edge.conditions.end(), [&](const auto &c) {
                    return matches(values_[c.parameter], c);
                })) {
                best = &edge;
                break;
            }
        }
    };
    if (!active_ || active_->interruption != Interruption::Never) {
        consider(state_);
        consider(machine_->states.size());
    }
    return best;
}

void AnimationController::enter(std::size_t state, const AnimationTransition *edge) noexcept {
    const auto &next = machine_->states[state];
    const float start = next.startTime.value_or(next.speed < 0 ? 1.0f : 0.0f);
    // Let the animator capture the outgoing mode and speed before changing them.
    animator_.cross_fade_validated(*next.clip, edge ? edge->fadeSeconds : 0,
                                   start * next.clip->duration());
    animator_.set_playback_mode(next.mode);
    animator_.set_speed(next.speed);
    state_ = state;
    active_ = animator_.transitioning() ? edge : nullptr;
    if (edge)
        for (const auto &condition : edge->conditions)
            if (condition.op == ConditionOp::Triggered)
                values_[condition.parameter] = 0;
}

void AnimationController::advance(float deltaSeconds) noexcept {
    if (offsets_.empty() || !math::IsFinite(deltaSeconds)) {
        animator_.clear_step();
        return;
    }
    const auto *edge = select(deltaSeconds);
    if (edge && !edge->exitTime)
        enter(edge->to, edge);
    animator_.advance(deltaSeconds);
    if (!animator_.transitioning())
        active_ = nullptr;
    if (edge && edge->exitTime) {
        // A clip change resets the window counters without modifying the fixed event array.
        const auto motion = animator_.motion_;
        const auto count = animator_.firedCount_;
        const auto overflow = animator_.overflow_;
        enter(edge->to, edge);
        animator_.motion_ = motion;
        animator_.firedCount_ = count;
        animator_.overflow_ = overflow;
    }
}

void AnimationController::update(float deltaSeconds) noexcept {
    advance(deltaSeconds);
    if (animator_.dirty_)
        evaluate();
}

} // namespace shinkou::animation
