#pragma once

#include "shinkou/animation/AnimationBlendSpace.h"

#include <cmath>
#include <limits>

inline bool animation_blend_space_tests() {
    using namespace shinkou;
    using namespace shinkou::animation;
    Skeleton skeleton;
    skeleton.parents = {InvalidBone, 0};
    skeleton.bindPose.resize(2);
    skeleton.bindPose[1].position = {1, 0, 0};
    skeleton.inverseBindMatrices.assign(2, math::Mat4::Identity());
    Pose pose;
    pose.resize(2);
    BlendSpace space;
    BlendSpaceCursors cursors(2);
    const auto at = [&](float x, float y) {
        return math::Length(pose.local[0].position - math::Vec3{x, y, 0}) < 0.0001f;
    };
    const float nan = std::numeric_limits<float>::quiet_NaN();
    AnimationClip idle(2), walk(2), strafe(2);
    walk.set_duration(2);
    walk.track(0).positions = {{0, {}}, {1, {2, 0, 0}}, {2, {4, 0, 0}}};
    walk.track(0).rotations = {{0, {0, 0, 0, -1}}};
    strafe.set_duration(4);
    strafe.track(0).positions = {{0, {}}, {4, {0, 8, 0}}};
    strafe.track(0).rotations = {{0, {0, 0, 1, 0}}};
    if (space.sample({}, 0, pose, cursors) || space.bind_1d(skeleton, {}) ||
        space.bind_1d(skeleton, {{{0, 0}, &idle}, {{0, 1}, &walk}}) ||
        space.bind_1d(skeleton, {{{nan, 0}, &walk}}) ||
        !space.bind_1d(skeleton, {{{2, 0}, &walk}, {{0, 0}, &idle}}))
        return false;
    if (!space.sample({3, 0}, 2, pose, cursors) || !at(4, 0) ||
        !space.sample({1, 0}, 0.5f, pose, cursors) || !at(1, 0) ||
        std::abs(pose.model[1].m[12] - 2) > 0.0001f ||
        !space.sample({-1, 0}, 0.5f, pose, cursors) || !at(0, 0) ||
        space.sample({nan, 0}, 0, pose, cursors) || space.sample({}, nan, pose, cursors))
        return false;

    const std::vector<BlendPoint> points = {
        {{0, 0}, &idle}, {{1, 0}, &walk}, {{0, 1}, &strafe}, {{1, 1}, &walk}};
    if (space.bind_2d(skeleton, points, {{0, 1, 4}}) ||
        space.bind_2d(skeleton, points, {{0, 1, 1}}) ||
        !space.bind_2d(skeleton, points, {{2, 1, 0}, {1, 3, 2}}))
        return false;
    // Independent durations give x=2 for walk and y=4 for strafe at half phase.
    if (space.weights({0.25f, 0.25f}).count != 3 || space.weights({0.5f, 0.5f}).count != 2 ||
        space.weights({1, 0}).count != 1 || space.weights({10, 0.5f}).count != 1 ||
        !space.sample({0.25f, 0.25f}, 0.5f, pose, cursors) || !at(0.5f, 1) ||
        std::abs(std::abs(pose.local[0].rotation.w) - 3.0f / std::sqrt(10.0f)) > 0.0001f ||
        !space.sample({0.75f, 0.75f}, 0.25f, pose, cursors) || !at(0.75f, 0.5f) ||
        !space.sample({-5, 0.25f}, 0.5f, pose, cursors) || !at(0, 1))
        return false;

    // Nearest point on the diagonal edge in very small and very large coordinate spaces.
    for (float size : {1e-25f, 1e25f}) {
        if (!space.bind_2d(skeleton, {{{0, 0}, &idle}, {{size, 0}, &walk}, {{0, size}, &strafe}},
                           {{0, 1, 2}}) ||
            !space.sample({size, size}, 0.5f, pose, cursors) || !at(1, 2))
            return false;
    }
    cursors.clear();
    return !space.sample({}, 0, pose, cursors);
}
