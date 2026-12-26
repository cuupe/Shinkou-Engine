#include "shinkou/World.h"
#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/components/IkComponents.h"

#include <chrono>
#include <iostream>
#include <vector>

bool benchmark_ik(std::size_t count, std::size_t frames) {
    using namespace shinkou;
    using namespace shinkou::animation;
    using namespace shinkou::components;
    if (!count || !frames)
        return false;
    AnimationAsset asset;
    auto &s = asset.skeleton;
    s.parents = {InvalidBone, 0, 1};
    s.bindPose.resize(3);
    s.bindPose[1].position = s.bindPose[2].position = {1, 0, 0};
    s.inverseBindMatrices.assign(3, math::Mat4::Identity());
    asset.clip.resize_tracks(3);
    asset.clip.set_duration(1);
    auto clip = AnimationResource::publish(std::move(asset));
    World world;
    auto &target = world.create_object("goal");
    target.transform_component()->set_position({1, 1, 0});
    std::vector<IkRigComponent *> rigs;
    rigs.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto &actor = world.create_object("actor", i % 2 ? ObjectStorage::Regular : ObjectStorage::Ecs);
        auto *anim = actor.add_component<AnimatorComponent>();
        auto *rig = actor.add_component<IkRigComponent>();
        if (!anim || !rig || !anim->bind(clip))
            return false;
        rig->target = {target.id()};
        rigs.push_back(rig);
    }

    constexpr float dt = 1.f / 60;
    for (int i = 0; i < 4; ++i)
        world.update(dt);
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < frames; ++i) {
        target.transform_component()->set_position({1, (i % 2) ? 1.f : -1.f, 0});
        world.update(dt);
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const auto expected = target.transform_component()->local.position;
    for (auto *rig : rigs) {
        const auto &pose = rig->game_object().get_component<AnimatorComponent>()->player()->pose();
        if (!rig->applied() || !rig->result().reached ||
            !(math::Length(math::TransformPoint(pose.model[2], {}) - expected) < 5.e-4f))
            return false;
    }
    std::cout << "IK mixed FABRIK actors=" << count << " frames=" << frames
              << " us/frame=" << elapsed * 1.e6 / frames
              << " actors/s=" << double(count) * frames / elapsed << '\n';
    return true;
}
