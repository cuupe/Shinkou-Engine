#pragma once

#include "shinkou/animation/AnimationEcs.h"

#include <cmath>
#include <limits>

inline bool animation_ecs_tests() {
    using namespace shinkou;
    using namespace shinkou::animation;
    const auto close = [](float a, float b) { return std::abs(a - b) < 0.0001f; };

    Skeleton skeleton;
    skeleton.parents = {InvalidBone, 0};
    skeleton.bindPose.resize(2);
    skeleton.bindPose[1].position = {1, 0, 0};
    skeleton.inverseBindMatrices.assign(2, math::Mat4::Identity());
    AnimationClip clip(2);
    clip.set_duration(1);
    clip.track(0).positions = {{0, {}}, {1, {4, 0, 0}}};
    clip.events.push_back({0.5f, 42, 0});
    Animator reference(skeleton);
    if (!reference.set_clip(&clip))
        return false;
    AnimationClip idle(2);
    idle.set_duration(1);
    AnimationStateMachine machine;
    machine.parameters = {{"go", ParameterType::Trigger}};
    machine.states = {{"idle", &idle}, {"move", &clip}};
    machine.transitions = {{0, 1, {{0, ConditionOp::Triggered}}}};

    jobs::JobSystem jobs(1);
    World world;
    world.set_job_system(&jobs);
    auto &system = world.add_ecs_system<AnimationEcsSystem>(true, 1);
    world.update(0); // empty batch
    auto &actor = world.create_object("actor", ObjectStorage::Ecs);
    auto &local = actor.create_child("local");
    auto &socket = actor.create_child("socket", ObjectStorage::Ecs);
    const Entity owner = actor.ecs_entity();
    const Entity extra = world.ecs().create();
    system.reserve(3);
    if (!system.bind(extra, reference) || !system.bind(owner, reference) ||
        system.bind(owner, reference) || system.bind_bone(owner, InvalidBone, local) ||
        !system.bind_bone(owner, 1, local) || !system.bind_bone(owner, 1, socket, BoneSpace::Model))
        return false;

    // Force component migration before the first parallel pass.
    struct LOD { int level{}; };
    actor.add_ecs_component<LOD>();
    world.update(0.25f);
    reference.update(0.25f);
    if (!system.find(owner) || !system.find(extra) ||
        !close(system.find(owner)->time(), reference.time()) ||
        !close(system.find(extra)->pose().model[1].m[12], reference.pose().model[1].m[12]) ||
        !close(local.transform_component()->local.position.x, 1) ||
        !close(socket.get_ecs_component<ecs::LocalToWorld>()->matrix.m[12], 2))
        return false;

    // Recycled handles and dense player swap-back must never alias a new owner.
    world.ecs().destroy(extra);
    const Entity recycled = world.ecs().create();
    if (system.find(extra) || system.find(recycled) || system.bind(extra, reference))
        return false;
    actor.remove_ecs_component<LOD>();
    actor.get_ecs_component<AnimationPlayback>()->interval = 0;
    world.update(0.25f);
    if (!system.find(owner) || !close(system.find(owner)->time(), 0.5f) ||
        system.find(owner)->events().size() != 1 ||
        !close(socket.transform_component()->local.position.x, 2))
        return false;
    actor.get_ecs_component<AnimationPlayback>()->enabled = false;
    world.update(0.25f);
    if (!system.find(owner)->events().empty() || !close(system.find(owner)->time(), 0.5f))
        return false;
    auto &policy = world.ecs().get<AnimationPlayback>(owner);
    policy.enabled = true;
    policy.interval = 2;
    policy.phase = 1;
    world.update(0.125f); // frame 3, first visible frame after clock-only evaluation
    if (!close(socket.transform_component()->local.position.x, 3.5f))
        return false;

    local.destroy();
    actor.set_active(false);
    world.update(0.125f);
    if (!close(system.find(owner)->time(), 0.625f))
        return false;
    actor.set_active(true);
    actor.transform_component()->set_rotation(math::FromAxisAngle({0, 0, 1}, math::HalfPi));
    actor.transform_component()->set_scale({2, 2, 2});
    if (!system.find(owner)->set_root_motion(0))
        return false;
    actor.get_ecs_component<AnimationPlayback>()->applyRootMotion = true;
    world.update(0.25f);
    if (!close(actor.transform_component()->local.position.y, 2) ||
        !close(socket.transform_component()->local.position.x, 1) ||
        !close(socket.get_ecs_component<ecs::LocalToWorld>()->matrix.m[13], 4))
        return false;
    world.update(std::numeric_limits<float>::quiet_NaN());
    if (!close(actor.transform_component()->local.position.y, 2) ||
        !system.unbind_bone(owner, socket) || system.unbind_bone(owner, socket))
        return false;

    actor.remove_ecs_component<AnimationPlayback>();
    if (system.find(owner) || !system.bind(owner, reference))
        return false;
    world.update(0); // same handle rebound before the old slot retires
    if (!system.find(owner) || !close(system.find(owner)->time(), reference.time()) ||
        !system.unbind(owner) || system.unbind(owner))
        return false;
    world.clear_ecs_systems();
    world.set_job_system(nullptr);
    auto &batched = world.add_ecs_system<AnimationEcsSystem>();
    auto &attachment = world.create_object("attachment");
    if (!batched.bind(owner, reference) || !batched.bind(recycled, reference) ||
        !batched.bind_bone(owner, 1, socket, BoneSpace::Model) ||
        !batched.bind_bone(recycled, 1, attachment))
        return false;
    world.ecs().destroy_deferred(recycled);
    world.update(0.25f);
    if (batched.find(recycled) || !close(attachment.transform_component()->local.position.x, 0) ||
        !close(socket.transform_component()->local.position.x, 3) ||
        !close(socket.get_ecs_component<ecs::LocalToWorld>()->matrix.m[13], 4))
        return false;
    world.refresh_transforms();
    if (!close(socket.get_ecs_component<ecs::LocalToWorld>()->matrix.m[13], 8) ||
        batched.read(owner) != batched.find(owner) || batched.find_controller(owner) ||
        !batched.unbind(owner))
        return false;

    // Suspend across the swap-back of a retired player. The trigger must be
    // consumed only on resume, with the same root motion and socket paths.
    AnimationController controller;
    if (!controller.bind(skeleton, machine) || !controller.set_root_motion(0) ||
        !batched.bind(owner, std::move(controller)) || batched.find(owner) ||
        !batched.find_controller(owner) || !batched.find_controller(owner)->trigger(0) ||
        !batched.bind_bone(owner, 1, socket, BoneSpace::Model))
        return false;
    actor.get_ecs_component<AnimationPlayback>()->enabled = false;
    world.update(0.25f);
    if (!batched.find_controller(owner) || batched.find_controller(owner)->state() != 0)
        return false;
    actor.get_ecs_component<AnimationPlayback>()->enabled = true;
    actor.get_ecs_component<AnimationPlayback>()->applyRootMotion = true;
    world.update(0.25f);
    const auto *sample = batched.read(owner);
    return sample && batched.find_controller(owner)->state() == 1 &&
           close(sample->time(), 0.25f) && close(sample->root_motion().translation.x, 1) &&
           close(sample->pose().local[0].position.x, 0) &&
           close(actor.transform_component()->local.position.y, 4) &&
           close(socket.transform_component()->local.position.x, 1);
}
