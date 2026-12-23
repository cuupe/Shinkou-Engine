#pragma once

#include "shinkou/animation/AnimationRig.h"

#include <limits>

inline bool animation_rig_tests() {
    using namespace shinkou;
    using namespace shinkou::animation;
    const auto close = [](math::Vec3 a, math::Vec3 b, float tolerance = 0.0001f) {
        return math::Length(a - b) <= tolerance;
    };
    const auto point = [](const Pose &pose, std::size_t index) {
        return math::TransformPoint(pose.model[index], {});
    };
    const float nan = std::numeric_limits<float>::quiet_NaN();
    Skeleton chain;
    chain.parents = {InvalidBone, 0, 1};
    chain.bindPose.resize(3);
    chain.bindPose[1].position = chain.bindPose[2].position = {1, 0, 0};
    chain.inverseBindMatrices.assign(3, math::Mat4::Identity());
    chain.names = {"shoulder", "elbow", "hand"};
    Pose pose;
    pose.reset_to_bind_pose(chain);

    // The selected pole places the elbow above the shoulder. Re-solve the same
    // chain at full extension and then at the fully folded singularity.
    if (!solve_two_bone_ik(chain, pose, 0, 1, 2, {1, 1, 0}, {0, 2, 0}) ||
        !close(point(pose, 1), {0, 1, 0}) || !close(point(pose, 2), {1, 1, 0}) ||
        !solve_two_bone_ik(chain, pose, 0, 1, 2, {-8, 0, 0}, {-1, 0, 0}) ||
        !close(point(pose, 2), {-2, 0, 0}) ||
        !solve_two_bone_ik(chain, pose, 0, 1, 2, {}, {0, 0, 1}) ||
        !close(point(pose, 1), {0, 0, 1}) || !close(point(pose, 2), {}))
        return false;
    pose.reset_to_bind_pose(chain);
    pose.local[2].position = {2, 0, 0};
    if (!update_model_matrices(chain, pose) ||
        !solve_two_bone_ik(chain, pose, 0, 1, 2, {0.5f, 0, 0}, {}) ||
        !close(point(pose, 2), {1, 0, 0}) || !close(point(pose, 1), {-1, 0, 0}))
        return false;

    pose.reset_to_bind_pose(chain);
    if (solve_two_bone_ik(chain, pose, 0, 2, 1, {}, {}) ||
        solve_two_bone_ik(chain, pose, 0, 1, InvalidBone, {}, {}) ||
        solve_two_bone_ik(chain, pose, 0, 1, 2, {nan, 0, 0}, {}) ||
        !solve_two_bone_ik(chain, pose, 0, 1, 2, {0, 1, 0}, {}, 0) ||
        !close(point(pose, 2), {2, 0, 0}))
        return false;
    pose.local[1].position = {};
    if (!update_model_matrices(chain, pose) || solve_two_bone_ik(chain, pose, 0, 1, 2, {}, {}))
        return false;
    pose.local[1].position = pose.local[2].position = {1e-7f, 0, 0};
    if (!update_model_matrices(chain, pose) ||
        !solve_two_bone_ik(chain, pose, 0, 1, 2, {1e-7f, 1e-7f, 0}, {}) ||
        !close(point(pose, 2), {1e-7f, 1e-7f, 0}, 1e-11f))
        return false;

    pose.reset_to_bind_pose(chain);
    if (aim_at(chain, pose, 0, {}, {1, 0, 0}) || aim_at(chain, pose, 0, {1, 0, 0}, {}) ||
        aim_at(chain, pose, 0, {1, 0, 0}, {0, 1, 0}, nan) ||
        !aim_at(chain, pose, 0, {1, 0, 0}, {-1, 0, 0}) ||
        !close(point(pose, 2), {-2, 0, 0}) ||
        !aim_at(chain, pose, 0, {1, 0, 0}, {0, 1, 0}, 0.5f) ||
        !close(point(pose, 2), {-1.414214f, 1.414214f, 0}))
        return false;

    // Parent space includes nonuniform scale, reflection, rotation and translation.
    Skeleton nested = chain;
    nested.parents.push_back(2);
    nested.bindPose.push_back(chain.bindPose[2]);
    nested.inverseBindMatrices.push_back(math::Mat4::Identity());
    nested.names.clear();
    nested.bindPose[0] = {{3, 1, -2}, math::FromAxisAngle({0, 1, 0}, 0.4f), {-2, 3, 1}};
    pose.reset_to_bind_pose(nested);
    const auto goal = math::TransformPoint(pose.model[0], {2, 1, 0});
    const auto pole = math::TransformPoint(pose.model[0], {1, 1, 0});
    if (!solve_two_bone_ik(nested, pose, 1, 2, 3, goal, pole) || !close(point(pose, 3), goal) ||
        !close(point(pose, 2), pole) || !aim_at(nested, pose, 1, {1, 0, 0}, goal) ||
        !close(math::Normalize(point(pose, 2) - point(pose, 1)),
               math::Normalize(goal - point(pose, 1))))
        return false;
    pose.local[1].scale = {1, 2, 1};
    if (!update_model_matrices(nested, pose) ||
        solve_two_bone_ik(nested, pose, 1, 2, 3, goal, pole))
        return false;
    pose.local[0].scale.x = 0;
    if (!update_model_matrices(nested, pose) || aim_at(nested, pose, 1, {1, 0, 0}, goal))
        return false;

    // Source shoulder turns +X into +Y. The target elbow has a distinct rest axis.
    Skeleton source = chain, target = chain;
    const auto quarterTurn = math::FromAxisAngle({0, 0, 1}, math::HalfPi);
    source.bindPose[0].rotation = quarterTurn;
    target.bindPose[1] = {{2, 0, 0}, quarterTurn, {1, 2, 1}};
    target.names[2] = "unmapped";
    Pose output;
    output.resize(3);
    pose.reset_to_bind_pose(source);
    RetargetMap map;
    if (map.apply(pose, target, output) || !map.bind_by_name(source, target, 2) ||
        !map.apply(pose, target, output) || !close(point(output, 2), {2, 1, 0}))
        return false;
    pose.local[1].rotation = math::FromAxisAngle({1, 0, 0}, math::HalfPi);
    pose.local[1].position.x += 1;
    pose.local[2].position.x += 4;
    const BoneIndex bad[] = {0, 1, 3};
    source.names[1] = source.names[0];
    if (map.bind_by_name(source, target) || map.bind(source, target, {bad, 3}) ||
        map.bind(source, target, {nullptr, 3}) || map.apply(pose, target, pose) ||
        !map.apply(pose, target, output) || !close(point(output, 1), {2, 2, 0}) ||
        !close(output.local[1].scale, {1, 2, 1}) ||
        !close(math::Rotate(output.local[1].rotation, {0, 0, 1}), {1, 0, 0}) ||
        !close(output.local[2].position, {1, 0, 0}))
        return false;
    const BoneIndex indices[] = {InvalidBone, 1, 2};
    if (!map.bind(source, target, {indices, 3}, 0) || !map.apply(pose, target, output) ||
        !close(output.local[1].position, {2, 0, 0}) ||
        !close(output.local[2].position, {1, 0, 0}))
        return false;
    pose.local[1].rotation.x = nan;
    return !map.apply(pose, target, output);
}
