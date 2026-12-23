#pragma once

#include "shinkou/animation/AnimationController.h"

#include <cmath>
#include <limits>

inline bool animation_controller_tests() {
    using namespace shinkou;
    using namespace shinkou::animation;
    const auto close = [](float a, float b) { return std::abs(a - b) < 0.0001f; };
    const float nan = std::numeric_limits<float>::quiet_NaN();
    Skeleton skeleton;
    skeleton.parents = {InvalidBone};
    skeleton.inverseBindMatrices = {math::Mat4::Identity()};
    AnimationClip idle(1), jump(1), hit(1), walk(1);
    for (auto *clip : {&idle, &jump, &hit, &walk})
        clip->set_duration(1);
    jump.track(0).positions = {{0, {8, 0, 0}}};
    hit.track(0).positions = {{0, {16, 0, 0}}};
    walk.track(0).positions = {{0, {}}, {1, {8, 0, 0}}};
    walk.events = {{0.875f, 7}};

    AnimationStateMachine machine;
    machine.parameters = {{"speed"}, {"grounded", ParameterType::Bool},
                          {"jump", ParameterType::Trigger}, {"hurt", ParameterType::Trigger}};
    machine.states = {{"Idle", &idle}, {"Jump", &jump}, {"Hit", &hit, PlaybackMode::Once, -2}};
    const auto speed = machine.find_parameter("speed");
    const auto grounded = machine.find_parameter("grounded");
    const auto request = machine.find_parameter("jump");
    const auto hurt = machine.find_parameter("hurt");
    machine.transitions = {
        {AnyState, 2, {{hurt, ConditionOp::Triggered}}, 0, 5},
        {0, 2, {{request, ConditionOp::Triggered}, {grounded}}, 0, 4},
        {0, 1, {{request, ConditionOp::Triggered}, {grounded}, {speed, ConditionOp::Greater, 1}},
         1, 5},
        {2, 0, {}, 0, 0, 0.0f}};
    AnimationController controller;
    controller.update(0.1f);
    if (controller.state() != InvalidAnimationIndex || controller.trigger(0) ||
        machine.find_parameter("bad") != InvalidAnimationIndex || machine.find_state("Hit") != 2 ||
        !controller.bind(skeleton, machine) || controller.set_bool(speed, true) ||
        controller.set_float(speed, nan) || controller.trigger(grounded) ||
        controller.reset_trigger(4) || !controller.trigger(request))
        return false;
    controller.update(0.25f);
    if (controller.state() != 0 || !controller.set_float(speed, 2) ||
        !controller.set_bool(grounded, true) || !controller.trigger(hurt))
        return false;
    // A failed condition left jump pending. Its local edge wins the tie over AnyState.
    controller.advance(0.25f);
    if (controller.state() != 1 || !controller.animator().transitioning() ||
        !close(controller.animator().pose().local[0].position.x, 0))
        return false;
    controller.evaluate();
    if (!close(controller.animator().pose().local[0].position.x, 2))
        return false;
    controller.update(0.75f);
    if (controller.state() != 1 || controller.animator().transitioning())
        return false;
    // Only the winning trigger was consumed. Reverse Once starts at the end.
    controller.update(0.125f);
    if (controller.state() != 2 || !close(controller.animator().time(), 0.75f))
        return false;
    controller.update(0.375f);
    controller.update(0);
    if (controller.state() != 0 || !controller.trigger(hurt) || !controller.reset_trigger(hurt))
        return false;
    controller.update(0);
    if (controller.state() != 0)
        return false;

    const auto interrupt = [&](Interruption policy, int priority, bool allowed) {
        auto graph = machine;
        graph.transitions = {{0, 1, {}, 1, 5, {}, policy},
                             {AnyState, 2, {{hurt, ConditionOp::Triggered}}, 1, priority}};
        AnimationController instance;
        if (!instance.bind(skeleton, graph))
            return false;
        instance.advance(0.25f);
        instance.trigger(hurt);
        instance.update(0.5f);
        // An interruption must freeze the composed pose even after deferred evaluation.
        return instance.state() == (allowed ? 2u : 1u) &&
               close(instance.animator().pose().local[0].position.x, allowed ? 9.0f : 6.0f);
    };
    if (!interrupt(Interruption::Never, 10, false) ||
        !interrupt(Interruption::HigherPriority, 5, false) ||
        !interrupt(Interruption::HigherPriority, 6, true) ||
        !interrupt(Interruption::Always, -1, true))
        return false;

    AnimationStateMachine exits;
    exits.states = {{"Walk", &walk, PlaybackMode::Loop, 1, 0.75f}, {"Idle", &idle}};
    exits.transitions = {{0, 1, {}, 0, 0, 0.875f}};
    AnimationController looping;
    if (!looping.bind(skeleton, exits) || !looping.set_root_motion(0))
        return false;
    looping.update(4.5f);
    if (looping.state() != 1 || looping.animator().events().size() != 5 ||
        looping.animator().events()[0].id != 7 ||
        !close(looping.animator().root_motion().translation.x, 36))
        return false;
    looping.update(0.1f);
    if (!looping.animator().events().empty() ||
        !close(looping.animator().root_motion().translation.x, 0))
        return false;
    const auto crosses = [&](PlaybackMode mode, float start, float speedValue, float marker,
                             float before, float step) {
        auto graph = exits;
        graph.states[0] = {"Walk", &walk, mode, speedValue, start};
        graph.transitions[0].exitTime = marker;
        AnimationController instance;
        if (!instance.bind(skeleton, graph))
            return false;
        instance.update(before);
        if (instance.state() != 0)
            return false;
        instance.update(step);
        return instance.state() == 1;
    };
    if (!crosses(PlaybackMode::Loop, 0.25f, -1, 0.125f, 0, 0.5f) ||
        !crosses(PlaybackMode::Loop, 0, 1, 1, 0.75f, 0.25f) ||
        !crosses(PlaybackMode::PingPong, 0.75f, 1, 0.5f, 0.625f, 0.125f) ||
        !crosses(PlaybackMode::PingPong, 0.25f, -1, 0.5f, 0.625f, 0.125f))
        return false;

    // Invalid rebinds leave the original playback and its parameter slots usable.
    const auto rejected = [&](auto change) {
        auto graph = machine;
        change(graph);
        return !controller.bind(skeleton, graph) && controller.animator().clip() == &idle;
    };
    return rejected([](auto &g) { g.entry = 9; }) &&
           rejected([](auto &g) { g.parameters[0].name = "hurt"; }) &&
           rejected([](auto &g) { g.states[0].clip = nullptr; }) &&
           rejected([&](auto &g) { g.states[0].speed = nan; }) &&
           rejected([](auto &g) { g.transitions[0].to = 9; }) &&
           rejected([](auto &g) { g.transitions[0].fadeSeconds = -1; }) &&
           rejected([](auto &g) { g.transitions[0].exitTime = 1.1f; }) &&
           rejected([](auto &g) { g.transitions[0].conditions[0].parameter = 99; }) &&
           rejected([](auto &g) { g.transitions[0].conditions[0].op = ConditionOp::Less; });
}
