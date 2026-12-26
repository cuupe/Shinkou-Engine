#include "shinkou/components/MotionComponents.h"
#include "shinkou/components/SpriteComponents.h"
#include "shinkou/jobs/JobSystem.h"

#include <charconv>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <string_view>

namespace {
using namespace shinkou;
using namespace shinkou::components;
using Clock = std::chrono::steady_clock;

struct Workload {
    std::size_t count{8192}, frames{60}, workers{4};
};
constexpr std::size_t warmup = 8;
// A binary fraction and powers-of-two speeds give exactly representable translations.
constexpr Seconds dt = 1.f / 64;

bool parse(std::string_view arg, std::size_t &value, std::size_t limit) {
    const auto *end = arg.data() + arg.size();
    const auto result = std::from_chars(arg.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && value > 0 && value <= limit;
}

template <class Tick, class Validate>
bool measure(const Workload &work, const char *label, Tick tick, Validate validate) {
    for (std::size_t i = 0; i < warmup; ++i)
        tick();
    const auto start = Clock::now();
    for (std::size_t i = 0; i < work.frames; ++i)
        tick();
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    if (!validate() || seconds <= 0) {
        std::cerr << label << " validation or timing failed\n";
        return false;
    }
    std::cout << label << " us/frame=" << 1e6 * seconds / work.frames
              << " items/s=" << double(work.count) * work.frames / seconds << " validated\n";
    return true;
}

Motion movement() {
    Motion motion;
    motion.velocity = {2, -1, .5f};
    motion.angularVelocity = {0, .75f, 0};
    return motion;
}

bool valid_matrix(const math::Mat4 &matrix, const Workload &work) {
    const float elapsed = dt * static_cast<float>(warmup + work.frames);
    return matrix.m[12] == 2 * elapsed && matrix.m[13] == -elapsed &&
           matrix.m[14] == .5f * elapsed && matrix.m[15] == 1 &&
           std::isfinite(matrix.m[0]) && std::isfinite(matrix.m[2]);
}

bool objects(const Workload &work, ObjectStorage storage) {
    World world;
    world.reserve(work.count);
    for (std::size_t i = 0; i < work.count; ++i)
        world.create_object({}, storage).add_component<MotionComponent>()->motion = movement();
    return measure(
        work, storage == ObjectStorage::Regular ? "Motion/Regular" : "Motion/Ecs",
        [&] { world.update(dt); },
        [&] {
            std::size_t valid = 0;
            world.each_game_object([&](const GameObject &object) {
                if (!valid_matrix(object.transform_component()->world_matrix(), work))
                    return;
                const auto *chunkPose = object.get_ecs_component<ecs::LocalToWorld>();
                if (storage == ObjectStorage::Regular ? !chunkPose
                                                      : chunkPose && valid_matrix(chunkPose->matrix, work))
                    ++valid;
            });
            return valid == work.count;
        });
}

bool repeated_sources(const Workload &work) {
    World world;
    world.reserve((work.count + 3) / 4);
    GameObject *current{};
    for (std::size_t i = 0; i < work.count; ++i) {
        if (i % 4 == 0)
            current = &world.create_object({}, (i & 4) ? ObjectStorage::Ecs : ObjectStorage::Regular);
        current->add_component<AudioSourceComponent>()->assetId = i + 1;
    }
    std::uint64_t sum = 0;
    const auto add = [&](const AudioSourceComponent &source) { sum += source.assetId; };
    const auto valid = [&] {
        return sum == std::uint64_t(work.count) * (work.count + 1) / 2 * (work.frames + warmup);
    };
    if (!measure(work, "AudioSource/ByObject", [&] {
            world.each_game_object([&](const GameObject &object) {
                object.each_component<AudioSourceComponent>(add);
            });
        }, valid))
        return false;
    sum = 0;
    return measure(work, "AudioSource/ByType", [&] {
        world.each_component<AudioSourceComponent>(add);
    }, valid);
}

bool native_motion(const Workload &work, jobs::JobSystem *pool) {
    World world;
    world.set_job_system(pool);
    world.add_ecs_system<MotionSystem>();
    auto &registry = world.ecs();
    registry.reserve(work.count);
    auto &type = registry.store().archetype<MotionBody, ecs::LocalToWorld>();
    for (std::size_t i = 0; i < work.count; ++i) {
        const Entity entity = registry.create(type);
        registry.get<MotionBody>(entity) = MotionBody{{}, movement()};
    }
    return measure(
        work, pool ? "MotionSystem/chunks-pool" : "MotionSystem/chunks-serial",
        [&] { world.update(dt); },
        [&] {
            std::size_t valid = 0;
            registry.each<MotionBody, ecs::LocalToWorld>(
                [&](Entity, const MotionBody &body, const ecs::LocalToWorld &pose) {
                    if (valid_matrix(pose.matrix, work) && body.pose.position.x == pose.matrix.m[12])
                        ++valid;
                });
            return valid == work.count;
        });
}

bool sprites(const Workload &work) {
    World world;
    auto &registry = world.ecs();
    registry.reserve(work.count);
    auto &type = registry.store().archetype<Sprite, ecs::LocalToWorld>();
    Sprite sprite;
    // CPU extraction only. No resource lookup or GPU submission is measured.
    sprite.style.material = {1, render::ResourceKind::Material};
    sprite.style.columns = sprite.style.rows = 4;
    sprite.size = {8, 8};
    for (std::size_t i = 0; i < work.count; ++i) {
        const Entity entity = registry.create(type);
        sprite.frame = static_cast<std::uint32_t>(i % 16);
        registry.get<Sprite>(entity) = sprite;
        const auto x = static_cast<float>(i % 128) * 12 - 762;
        const auto y = static_cast<float>(i / 128 % 64) * 12 - 378;
        registry.get<ecs::LocalToWorld>(entity).matrix = math::Translation({x, y, 0});
    }
    SpriteBatch batch;
    bool success = true;
    return measure(
        work, "SpriteBatch/chunks-extract",
        [&] { success &= batch.extract(world, 1920, 1080); },
        [&] {
            if (!success || batch.vertices().size() != work.count * 4 ||
                batch.indices().size() != work.count * 6 || batch.runs().size() != 1)
                return false;
            for (const auto index : batch.indices())
                if (index >= batch.vertices().size())
                    return false;
            for (const auto &v : batch.vertices())
                if (!std::isfinite(v.position.x) || !std::isfinite(v.position.y) ||
                    !(v.uv.x >= 0 && v.uv.x <= 1 && v.uv.y >= 0 && v.uv.y <= 1))
                    return false;
            const auto &run = batch.runs().front();
            return run.firstIndex == 0 && run.indexCount == batch.indices().size() &&
                   run.material.id == sprite.style.material.id;
        });
}
} // namespace

int main(int argc, char **argv) {
    Workload work;
    if (argc > 4 || (argc > 1 && !parse(argv[1], work.count, 500000)) ||
        (argc > 2 && !parse(argv[2], work.frames, 100000)) ||
        (argc > 3 && !parse(argv[3], work.workers, shinkou::jobs::JobSystem::kMaxWorkers))) {
        std::cerr << "Usage: " << argv[0] << " [count=8192 [frames=60 [workers=4]]]\n";
        return 2;
    }
    std::cout << std::fixed << std::setprecision(2) << "count=" << work.count
              << " frames=" << work.frames << " warmup=" << warmup << " dt=" << std::setprecision(6)
              << dt << std::setprecision(2) << " pool_workers=" << work.workers << '\n';
    if (!repeated_sources(work) || !objects(work, shinkou::ObjectStorage::Regular) ||
        !objects(work, shinkou::ObjectStorage::Ecs) || !native_motion(work, nullptr))
        return 1;
    {
        shinkou::jobs::JobSystem pool(work.workers);
        if (!native_motion(work, &pool))
            return 1;
    }
    return sprites(work) ? 0 : 1;
}
