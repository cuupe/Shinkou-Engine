#pragma once

#include "shinkou/animation/Skinning.h"

#include <cmath>
#include <iostream>
#include <limits>

namespace animation_tests {
using namespace shinkou;
using namespace shinkou::animation;

#define ANIMATION_CHECK(expr) do { if (!(expr)) { \
    std::cerr << "Animation test failed at " << __LINE__ << " " #expr "\n"; return false; \
} } while (false)

inline bool close(float a, float b) { return std::abs(a - b) < 1e-4f; }

struct ReverseJobs {
    template <class Fn> void parallel_for(std::size_t count, std::size_t, Fn fn) {
        while (count)
            fn(--count);
    }
};

inline bool run() {
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    Skeleton rig;
    rig.parents = {InvalidBone, 0, 1};
    rig.bindPose.resize(3);
    rig.bindPose[1].position.x = 2;
    rig.bindPose[2].position.y = 1;
    rig.inverseBindMatrices.assign(3, math::Mat4::Identity());
    Animator player(rig);
    ANIMATION_CHECK(close(player.pose().model[2].m[12], 2));
    AnimationClip walk(3), idle(3);
    walk.set_duration(1);
    walk.track(0).positions = {{0, {}}, {1, {8, 0, 0}}};
    walk.track(1).scales = {{0, {2, 3, 4}}};
    walk.events = {{0, 10}, {0.25f, 11}, {0.75f, 12}, {1, 13}};
    walk.curves.push_back({"blink", {{0, 0}, {1, 1}}, Interpolation::CubicSpline,
                           {{0, 2}, {0, 0}}});
    ANIMATION_CHECK(close(walk.sample_curve(0, 0.5f), 0.75f) && walk.sample_curve(9, 0, 3) == 3);
    ANIMATION_CHECK(player.set_clip(&walk));
    player.seek(0.5f);
    ANIMATION_CHECK(close(player.pose().model[2].m[13], 3));
    ANIMATION_CHECK(player.set_clip(&idle) && close(player.pose().model[2].m[13], 1));
    ANIMATION_CHECK(player.set_clip(nullptr) && close(player.pose().local[0].position.x, 0));
    AnimationClip bad = walk;
    bad.track(0).positions[1].time = 0;
    ANIMATION_CHECK(!player.set_clip(&bad) && !player.clip());
    bad = walk;
    bad.track(0).rotations.push_back({0, {0, 0, 0, 0}});
    ANIMATION_CHECK(!bad.valid_for(rig));
    bad = walk;
    bad.track(0).positions[1].value.x = nan;
    ANIMATION_CHECK(!bad.valid_for(rig));
    bad = walk;
    bad.events[0].time = 0.9f;
    ANIMATION_CHECK(!bad.valid_for(rig));
    bad = walk;
    bad.curves[0].tangents.pop_back();
    ANIMATION_CHECK(!bad.valid_for(rig));
    auto wrong = rig;
    wrong.parents[1] = 2;
    ANIMATION_CHECK(!player.set_skeleton(wrong) && player.skeleton() == &rig);

    AnimationClip keys(3);
    keys.set_duration(1);
    for (int i = 0; i <= 256; ++i)
        keys.track(0).positions.push_back({i / 256.f, {float(i), 0, 0}});
    keys.track(1).scales = {{0, {1, 1, 1}}, {1e-7f, {1, 3, 1}}};
    keys.track(2).positions = {{0, {}}, {0.5f, {1, 0, 0}}};
    keys.track(2).positionInterpolation = Interpolation::Step;
    ANIMATION_CHECK(player.set_clip(&keys));
    player.seek(0.999f);
    player.seek(0.5f);
    ANIMATION_CHECK(close(player.pose().local[0].position.x, 128) &&
                    close(player.pose().local[2].position.x, 1));
    player.seek(5e-8f);
    ANIMATION_CHECK(close(player.pose().local[1].scale.y, 2) && !player.pose().local[2].position.x);
    keys.track(2).positionInterpolation = Interpolation::CubicSpline;
    ANIMATION_CHECK(!keys.valid_for(rig));
    keys.track(2).positionTangents = {{{}, {4, 0, 0}}, {}};
    ANIMATION_CHECK(player.set_clip(&keys));
    player.seek(0.25f);
    ANIMATION_CHECK(close(player.pose().local[2].position.x, 0.75f));

    AnimationClip packed(3);
    packed.set_duration(1);
    packed.track(0).positions = {{0, {}}, {0.1f, {}}, {0.3f, {2, 0, 0}}, {0.4f, {2, 0, 0}},
                                 {0.6f, {2, 0, 0}}, {0.8f, {4, 0, 0}}, {1, {4, 0, 0}}};
    packed.track(0).scales = {{0, {1, 1, 1}}, {1, {1, 1, 1}}};
    packed.track(0).rotations = {{0, {}}, {1, -math::FromAxisAngle({0, 1, 0}, 0.04f)}};
    packed.track(1).positions = packed.track(0).positions;
    packed.track(1).positionInterpolation = Interpolation::Step;
    packed.track(2) = keys.track(2);
    const auto original = packed;
    ANIMATION_CHECK(packed.compact_constant_keys() == 8 && !packed.compact_constant_keys());
    Pose full;
    full.resize(3);
    std::vector<SampleCursor> cursors(3);
    ANIMATION_CHECK(player.set_clip(&packed));
    for (int i = 0; i <= 20; ++i) {
        const float t = i / 20.f;
        original.sample(rig, t, full, cursors);
        player.seek(t);
        const auto expected = math::Slerp({}, original.track(0).rotations.back().value, t);
        ANIMATION_CHECK(close(std::abs(math::Dot(expected, player.pose().local[0].rotation)), 1));
        for (int c = 0; c < 16; ++c)
            ANIMATION_CHECK(close(full.model[2].m[c], player.pose().model[2].m[c]));
    }

    ANIMATION_CHECK(player.set_clip(&walk) && !player.set_root_motion(1) &&
                    player.set_root_motion(0));
    player.seek(0.75f);
    player.advance(0.5f);
    ANIMATION_CHECK(player.events().size() == 3 && player.events()[0].id == 13 &&
                    player.events()[1].id == 10 && player.events()[2].id == 11 &&
                    close(player.root_motion().translation.x, 4));
    player.evaluate();
    ANIMATION_CHECK(close(player.pose().local[0].position.x, 0));
    player.update(-0.5f);
    ANIMATION_CHECK(player.events().size() == 3 && player.events()[0].id == 10 &&
                    player.events()[1].id == 13 && player.events()[2].id == 12 &&
                    close(player.root_motion().translation.x, -4));
    player.update(3);
    ANIMATION_CHECK(close(player.root_motion().translation.x, 24) && player.events().size() == 12);
    player.update((std::numeric_limits<float>::max)());
    ANIMATION_CHECK(player.events_overflowed() && player.events().size() == 32 &&
                    math::IsFinite(player.root_motion().translation.x));
    player.update(nan);
    ANIMATION_CHECK(!player.events_overflowed() && player.events().empty() &&
                    player.root_motion().translation.x == 0);
    player.set_playback_mode(PlaybackMode::PingPong);
    player.seek(0.75f);
    player.update(0.5f);
    ANIMATION_CHECK(close(player.time(), 0.75f) && player.events().size() == 2 &&
                    close(player.root_motion().translation.x, 0));
    player.set_speed(-1);
    player.update(0.125f);
    ANIMATION_CHECK(close(player.time(), 0.875f));
    player.set_playback_mode(PlaybackMode::Once);
    player.seek(1);
    player.update(0);
    ANIMATION_CHECK(player.playing());
    player.update(2);
    ANIMATION_CHECK(!player.playing() && close(player.time(), 0));
    auto turning = walk;
    turning.track(0).rotations = {{0, {}}, {1, math::FromAxisAngle({0, 0, 1}, math::HalfPi)}};
    player.set_speed(1);
    player.set_playback_mode(PlaybackMode::Loop);
    player.play();
    ANIMATION_CHECK(player.set_clip(&turning));
    player.update(2);
    ANIMATION_CHECK(close(player.root_motion().translation.x, 8) &&
                    close(player.root_motion().translation.y, 8) &&
                    close(std::abs(player.root_motion().rotation.z), 1));

    ANIMATION_CHECK(player.set_root_motion(InvalidBone) && player.set_clip(&walk));
    player.seek(0.25f);
    ANIMATION_CHECK(player.cross_fade(idle, 0.5f));
    player.update(0.25f);
    ANIMATION_CHECK(close(player.pose().local[0].position.x, 2) && player.transitioning());
    ANIMATION_CHECK(player.cross_fade(walk, 0.5f));
    player.evaluate();
    ANIMATION_CHECK(close(player.pose().local[0].position.x, 2));
    player.update(0.5f);
    ANIMATION_CHECK(!player.transitioning() && close(player.pose().local[0].position.x, 4));
    float mask[3]{};
    ANIMATION_CHECK(subtree_mask(rig, 1, {mask, 3}) && mask[0] == 0 && mask[1] == 1 && mask[2] == 1);
    Pose output;
    output.reset_to_bind_pose(rig);
    auto layer = player.pose();
    layer.local[1].rotation = math::FromAxisAngle({0, 0, 1}, math::HalfPi);
    PoseLayer layers[] = {{&layer, 0.5f, {mask, 3}, LayerMode::Additive}};
    ANIMATION_CHECK(blend_layers(rig, output, {layers, 1}, output));
    ANIMATION_CHECK(close(output.local[0].position.x, 0) && close(output.local[1].scale.y, 2) &&
                    close(output.model[2].m[12], 2 - std::sqrt(2.f)));
    mask[2] = nan;
    ANIMATION_CHECK(!blend_layers(rig, output, {layers, 1}, output));

    SkinBinding skin;
    SkinWeights v;
    v.count = 8;
    v.joints[7] = 1;
    v.weights[1] = 1;
    v.weights[7] = 3;
    const std::vector<SkinJoint> joints{{0}, {1, math::Translation({-1, 0, 0})}};
    ANIMATION_CHECK(skin.bind(rig, joints, {v, {}}) && skin.weights()[0].count == 2);
    v.weights[1] = -1;
    ANIMATION_CHECK(!skin.bind(rig, joints, {v}) && skin.vertex_count() == 2);
    v.weights[1] = 1;
    v.joints[1] = 2;
    ANIMATION_CHECK(!skin.bind(rig, joints, {v}));
    SkinMatrix palette[2];
    output.reset_to_bind_pose(rig);
    ANIMATION_CHECK(skin.build_palette(output, {palette, 2}));
    math::Vec3 p[2]{{2, 0, 0}, {4, 0, 0}};
    ANIMATION_CHECK(skin.skin_positions({palette, 2}, {p, 2}, {p, 2}) && close(p[0].x, 2.75f) &&
                    close(p[1].x, 4) && !skin.build_palette(output, {palette, 1}));

    AnimationSystem system;
    ReverseJobs jobs;
    system.update_parallel(jobs, 0.25f, 1);
    Animator actors[3];
    for (auto &a : actors) {
        ANIMATION_CHECK(a.set_skeleton(rig) && a.set_clip(&walk));
        system.add(a);
    }
    ANIMATION_CHECK(system.set_interval(actors[1], 2, 1) && system.set_interval(actors[2], 0));
    system.update_parallel(jobs, 0.25f, 1);
    ANIMATION_CHECK(close(actors[0].pose().local[0].position.x, 2) &&
                    !actors[1].pose().local[0].position.x && actors[2].events().size() == 1);
    system.update(0.25f);
    ANIMATION_CHECK(close(actors[1].pose().local[0].position.x, 4) &&
                    !actors[2].pose().local[0].position.x);
    actors[2].evaluate();
    ANIMATION_CHECK(close(actors[2].pose().local[0].position.x, 4));
    system.remove(actors[0]);
    system.remove(actors[0]);
    ANIMATION_CHECK(!system.set_interval(actors[0], 2) && system.set_interval(actors[2], 1));
    system.update(0.25f);
    ANIMATION_CHECK(system.size() == 2 && close(actors[2].pose().local[0].position.x, 6));
    return true;
}
#undef ANIMATION_CHECK
} // namespace animation_tests
