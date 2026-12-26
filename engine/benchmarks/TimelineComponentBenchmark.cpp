#include "shinkou/World.h"
#include "shinkou/components/TimelineComponents.h"
#include <chrono>
#include <iostream>

// One immutable asset and independent playback cursors at 64 different phases.
// Includes world dispatch, transform propagation and ECS LocalToWorld writes.
bool benchmark_timeline(std::size_t count, std::size_t frames) {
    using namespace shinkou;
    using namespace shinkou::components;
    using Clock = std::chrono::steady_clock;
    if (!count || !frames)
        return false;
    constexpr Seconds dt = 1.f / 64;
    animation::AnimationClip clip(2);
    clip.set_duration(1);
    for (int i = 0; i <= 64; ++i)
        clip.track(0).positions.push_back({i * dt, {float(i), 0, 0}});
    clip.track(1).scaleInterpolation = animation::Interpolation::Step;
    clip.track(1).scales = {{0, {1, 1, 1}}, {.5f, {2, 2, 1}}};
    clip.events = {{.5f, 7}};
    auto asset = TimelineResource::publish(std::move(clip));
    if (!asset)
        return false;
    World world;
    world.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto &obj = world.create_object({}, (i & 1) ? ObjectStorage::Regular : ObjectStorage::Ecs);
        auto *player = obj.add_component<TimelinePlayerComponent>();
        if (!player || !player->bind(asset, {{obj.id()}, {obj.id()}}) ||
            !player->seek((obj.id() % 64) * dt))
            return false;
        player->mode = animation::PlaybackMode::Loop;
    }
    constexpr std::size_t warmup = 8;
    for (std::size_t i = 0; i < warmup; ++i)
        world.update(dt);
    const auto start = Clock::now();
    for (std::size_t i = 0; i < frames; ++i)
        world.update(dt);
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    std::size_t valid = 0;
    world.each_component<TimelinePlayerComponent>([&](const auto &player) {
        const auto &obj = player.game_object();
        const auto step = (obj.id() + warmup + frames) % 64;
        if (player.resource() != asset || player.time() != step * dt ||
            player.events().size() != (step == 32 ? 1u : 0u) ||
            (step == 32 && player.events()[0].id != 7))
            return;
        const auto expected = [step](const math::Mat4 &m) {
            return m.m[12] == float(step) && m.m[0] == (step >= 32 ? 2.f : 1.f);
        };
        if (!expected(obj.transform_component()->world_matrix()))
            return;
        const auto *chunk = obj.template get_ecs_component<ecs::LocalToWorld>();
        if (obj.storage() == ObjectStorage::Regular ? !chunk : chunk && expected(chunk->matrix))
            ++valid;
    });
    if (valid != count || seconds <= 0) {
        std::cerr << "TimelinePlayer/Mixed validation or timing failed\n";
        return false;
    }
    std::cout << "TimelinePlayer/Mixed tracks/player=2 us/frame=" << 1e6 * seconds / frames
              << " items/s=" << double(count) * frames / seconds << " validated\n";
    return true;
}
