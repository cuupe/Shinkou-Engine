#include "shinkou/animation/AnimationLayers.h"
#include "shinkou/animation/AnimationRig.h"
#include "shinkou/animation/AnimationStream.h"
#include "shinkou/animation/Avatar.h"
#include "shinkou/animation/FootPlant.h"
#include "shinkou/animation/Skinning.h"

#include "shinkou/animation/AnimationOptimization.h"
#include "shinkou/animation/Kinematics.h"
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string_view>

using namespace shinkou;
using namespace shinkou::animation;

namespace {

template <class Body>
void measure(const char *name, int frames, std::size_t items, Body body) {
    body(0);
    double checksum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < frames; ++i)
        checksum += body(i);
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
    std::cout << name << ", " << items * frames / elapsed.count() << ", " << checksum << '\n';
}

} // namespace

int main(int argc, char **argv) {
    const int frames = argc > 1 && std::string_view(argv[1]) == "--quick" ? 8 : 180;
    constexpr std::size_t bones = 96, actors = 64, vertices = 8192;
    Skeleton rig;
    rig.bindPose.resize(bones);
    rig.inverseBindMatrices.resize(bones, math::Mat4::Identity());
    AnimationClip walk(bones), rest(bones);
    walk.set_duration(1);
    std::vector<SkinJoint> joints;
    for (std::size_t i = 0; i < bones; ++i) {
        rig.parents.push_back(i ? static_cast<BoneIndex>((i - 1) / 2) : InvalidBone);
        rig.bindPose[i].position.y = 0.15f;
        joints.push_back({static_cast<BoneIndex>(i)});
        for (int k = 0; k <= 60; ++k) {
            const float t = k / 60.f;
            const float angle = 0.35f * std::sin(math::TwoPi * t + static_cast<float>(i));
            walk.track(i).positions.push_back({t, {i ? 0 : t, 0.15f, 0}});
            walk.track(i).rotations.push_back({t, math::FromAxisAngle({0, 0, 1}, angle)});
            walk.track(i).scales.push_back({t, {1, 1, 1}});
        }
    }
    std::cout << "frames=" << frames << " actors=" << actors << " bones=" << bones
              << " vertices=" << vertices << " removed_keys=" << walk.compact_constant_keys() << '\n';
    std::cout << "workload, items_per_second, checksum\n";
    AnimationClip reduced;
    KeyReduction report;
    if (!reduce_keys(rig, walk, {.0001f, .001f, .0001f, 0}, reduced, report))
        return 4;
    std::stringstream packed;
    if (!bake_animation(packed, rig, reduced, .25f))
        return 5;
    std::cout << "reduced_bytes=" << packed.tellp() << " removed_keys=" << report.removed
              << " max_radians=" << report.rotationError << '\n';
    Skeleton person;
    person.parents = {InvalidBone, 0, 1, 1, 3, 4, 1, 6, 7, 0, 9, 10, 0, 12, 13};
    person.names = {"hips",          "spine",         "head",          "leftUpperArm",
                    "leftLowerArm",  "leftHand",      "rightUpperArm", "rightLowerArm",
                    "rightHand",     "leftUpperLeg",  "leftLowerLeg",  "leftFoot",
                    "rightUpperLeg", "rightLowerLeg", "rightFoot"};
    person.bindPose.resize(bones);
    person.inverseBindMatrices.resize(bones, math::Mat4::Identity());
    person.bindPose[1].position.y = person.bindPose[2].position.y = .5f;
    for (size_t i = 3; i < 9; ++i)
        person.bindPose[i].position.x = i < 6 ? -.3f : .3f;
    for (size_t i = 9; i < 15; ++i)
        person.bindPose[i].position = {i == 9 ? -.1f : i == 12 ? .1f : 0, -.4f, 0};
    for (size_t i = 15; i < bones; ++i) {
        person.parents.push_back(1);
        person.names.push_back("aux" + std::to_string(i));
    }
    auto profile = Avatar::detect(person);
    AvatarTransfer transfer;
    if (!profile.ready() || !transfer.bind(person, profile, person, profile))
        return 1;
    AvatarScratch scratch;
    scratch.resize(person, person);
    Pose sourcePose, avatarPose;
    sourcePose.reset_to_bind_pose(person);
    avatarPose.resize(bones);
    measure("humanoid_pose", frames, actors, [&](int frame) {
        double sum = 0;
        for (size_t j = 0; j < actors; ++j) {
            sourcePose.local[3].rotation = math::FromAxisAngle({0, 0, 1}, (frame + j) * .01f);
            sourcePose.local[0].position.x = .025f * std::sin(frame * .05f);
            if (!update_model_matrices(person, sourcePose) ||
                !transfer.apply(sourcePose, avatarPose, scratch))
                std::abort();
            sum += avatarPose.model[11].m[12];
        }
        return sum;
    });
    measure("fabrik_chain", frames, actors, [&](int frame) {
        double sum = 0;
        for (std::size_t j = 0; j < actors; ++j) {
            IkResult result;
            avatarPose.reset_to_bind_pose(person);
            if (!solve_fabrik_ik(person, avatarPose, 1, 5,
                                 {-.6f, .8f, .1f * std::sin((frame + j) * .05f)}, {}, result))
                std::abort();
            sum += avatarPose.model[5].m[12] + result.error;
        }
        return sum;
    });
    FootPlantSolver plants;
    if (!plants.bind(person, profile, person, profile))
        return 1;
    std::vector<FootPlantState> contacts(actors);
    measure("humanoid_pose_with_contacts", frames, actors, [&](int frame) {
        double sum = 0;
        for (size_t j = 0; j < actors; ++j) {
            sourcePose.local[3].rotation = math::FromAxisAngle({0, 0, 1}, (frame + j) * .01f);
            sourcePose.local[0].position.x = .025f * std::sin(frame * .05f);
            if (!update_model_matrices(person, sourcePose) ||
                !transfer.apply(sourcePose, avatarPose, scratch) ||
                !plants.apply(sourcePose, avatarPose, frame / 60.f, contacts[j]))
                std::abort();
            sum += avatarPose.model[11].m[12];
        }
        return sum;
    });
    std::vector<Animator> crowd(actors);
    AnimationSystem system;
    system.reserve(actors);
    for (std::size_t i = 0; i < actors; ++i) {
        if (!crowd[i].set_skeleton(rig) || !crowd[i].set_clip(&walk))
            return 1;
        crowd[i].seek(static_cast<float>(i) / actors);
        system.add(crowd[i]);
    }
    std::vector<SkinWeights> weights(vertices);
    for (std::size_t i = 0; i < vertices; ++i) {
        weights[i].count = 4;
        for (int j = 0; j < 4; ++j) {
            weights[i].joints[j] = static_cast<BoneIndex>((i + j) % bones);
            weights[i].weights[j] = 0.25f;
        }
    }
    SkinBinding skin;
    std::vector<SkinMatrix> palette(bones);
    std::vector<math::Vec3> input(vertices, {1, 2, 3}), output(vertices);
    BlendSpace space;
    BlendSpaceCursors cursors(bones);
    Pose mixed;
    mixed.resize(bones);
    RetargetMap map;
    std::vector<BoneIndex> indices(bones);
    for (std::size_t i = 0; i < bones; ++i)
        indices[i] = static_cast<BoneIndex>(i);
    if (!space.bind_1d(rig, {{{0, 0}, &rest}, {{1, 0}, &walk}}) ||
        !map.bind(rig, rig, {indices.data(), indices.size()}) ||
        !skin.bind(rig, std::move(joints), std::move(weights)))
        return 2;

    std::stringstream archive(std::ios::in | std::ios::out | std::ios::binary);
    AnimationStream stream;
    AnimationPage pages[2];
    Animator streamed(rig);
    if (!bake_animation(archive, rig, walk, 0.25f) || !stream.open(archive, rig) ||
        !streamed.set_clip(stream.timeline()) || !stream.load(archive, 0, pages[0]) ||
        !pages[0].evaluate(streamed))
        return 3;
    std::cout << "stream_bytes=" << archive.tellp() << " pages=" << stream.page_count() << '\n';
    unsigned frame = 0;
    measure("cached_page_bone", frames, bones, [&](int) {
        // Oscillate inside the page without a seek or another pose evaluation.
        streamed.advance((frame++ % 24 < 12 ? 1.f : -1.f) / 60);
        return pages[0].evaluate(streamed) ? streamed.pose().model.back().m[12] : -1.f;
    });
    // Force misses for decode throughput without measuring filesystem or SSD caches.
    unsigned nextPage = 0;
    measure("page_decode_from_memory", frames, 1, [&](int) {
        const float t = (nextPage++ % 4) * 0.25f;
        return stream.load(archive, t, pages[1]) ? 1 : 0;
    });
    const auto update = [&](int i) {
        system.update(1.f / 60);
        return crowd[i % actors].pose().model.back().m[12];
    };
    measure("full_actor", frames, actors, update);
    MotionLayer upper;
    upper.clip = std::make_shared<AnimationClip>(walk);
    upper.weight = .75f;
    upper.offset = .2f;
    upper.playback = PlaybackMode::Loop;
    upper.mask.weights.resize(bones);
    if (!upper.mask.paint(rig, 2, 1, true))
        return 6;
    auto arm = upper;
    arm.mode = LayerMode::Additive;
    arm.firstFrame = true;
    arm.mask.weights.assign(bones, 0);
    if (!arm.mask.paint(rig, 5, .5f, true))
        return 6;
    auto plan = AnimationLayers::compile(rig, {upper, arm});
    for (auto &actor : crowd)
        if (!plan || !actor.set_layers(plan))
            return 6;
    measure("two_masked_layers_actor", frames, actors, update);
    for (auto &actor : crowd)
        actor.set_layers(nullptr);
    for (std::size_t i = 0; i < actors; ++i)
        system.set_interval(crowd[i], 4, static_cast<std::uint32_t>(i));
    measure("staggered_actor_interval_4", frames, actors, update);
    measure("blend_space_bone", frames, bones, [&](int i) {
        space.sample({0.4f, 0}, (i % 60) / 60.f, mixed, cursors);
        return mixed.model.back().m[12];
    });
    measure("retarget_bone", frames, bones, [&](int i) {
        map.apply(crowd[i % actors].pose(), rig, mixed);
        return mixed.model.back().m[12];
    });
    measure("palette_joint", frames, bones, [&](int i) {
        skin.build_palette(crowd[i % actors].pose(), {palette.data(), bones});
        return palette.back().rows[0].w;
    });
    measure("skin_vertex_4_weights", frames, vertices, [&](int i) {
        skin.skin_positions({palette.data(), bones}, {input.data(), vertices}, {output.data(), vertices});
        return output[i % vertices].x;
    });
    return 0;
}
