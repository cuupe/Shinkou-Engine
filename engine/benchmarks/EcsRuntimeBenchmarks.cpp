// Focused ECS runtime costs. Keep construction outside timed steady-state loops;
// print checksums so the compiler cannot discard the work.
#include "shinkou/ecs/ChunkPipeline.h"
#include "shinkou/ecs/CommandBuffer.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <vector>

namespace {
struct Position {
    float x{}, y{}, z{};
};
struct Velocity {
    float x{1}, y{2}, z{3};
};
struct Health {
    int value{100};
};
using Clock = std::chrono::steady_clock;
template <class F> double ms(F &&fn) {
    const auto start = Clock::now();
    fn();
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct Result {
    float value{};
};
double pipeline_benchmark(bool parallel, double &checksum) {
    shinkou::ecs::EntityStore store;
    store.reserve(100000);
    auto &shape = store.archetype<Position, Velocity, Result>();
    for (int i = 0; i < 100000; ++i)
        store.create(shape);
    shinkou::ecs::ChunkPipeline pipeline;
    // A whole system per task isolates cross-system scheduling from chunk
    // fan-out. Both independent producers must precede the result consumer.
    pipeline.add<Position>(
        store.query<Position>(),
        [](auto &c, Position *p) {
            for (unsigned i = 0; i < c.count; ++i)
                for (int n = 0; n < 32; ++n)
                    p[i].x = std::sin(p[i].x + .01f);
        },
        100000);
    pipeline.add<Velocity>(
        store.query<Velocity>(),
        [](auto &c, Velocity *v) {
            for (unsigned i = 0; i < c.count; ++i)
                for (int n = 0; n < 32; ++n)
                    v[i].x = std::cos(v[i].x + .01f);
        },
        100000);
    pipeline.add<const Position, const Velocity, Result>(
        store.query<Position, Velocity, Result>(),
        [](auto &c, const Position *p, const Velocity *v, Result *r) {
            for (unsigned i = 0; i < c.count; ++i)
                r[i].value = p[i].x + v[i].x;
        },
        100000);
    shinkou::jobs::JobSystem jobs(4);
    auto *pool = parallel ? &jobs : nullptr;
    for (int i = 0; i < 4; ++i)
        pipeline.run(pool);
    const double elapsed = ms([&] {
        for (int i = 0; i < 10; ++i)
            pipeline.run(pool);
    });
    store.query<Result>().each<Result>([&](auto, const Result &r) { checksum += r.value; });
    return elapsed / 10;
}

struct Active : shinkou::ecs::IEnableableComponent {};

int filter_benchmark() {
    constexpr std::size_t count = 100000, frames = 1000, rounds = 20;
    shinkou::ecs::EntityStore store;
    std::vector<shinkou::Entity> entities(count);
    store.create_batch(store.archetype<Position, Active>(), entities.data(), count);
    auto &query = store.query<Position, Active>();
    const auto dirtyRows = store.locate(entities.front()).chunk->count;
    if (query.entity_count() != count)
        return 1;

    // Only one row contributes to the sum. Both paths must observe every write,
    // but the filtered path should visit exactly one chunk per frame.
    for (bool filtered : {false, true}) {
        double checksum = 0;
        std::size_t visits = 0;
        const auto sum = [&](shinkou::Entity, const Position &p) {
            checksum += p.x;
            ++visits;
        };
        const auto elapsed = ms([&] {
            for (std::size_t frame = 1; frame <= frames; ++frame) {
                const auto since = store.change_version();
                store.get<Position>(entities.front()).x = static_cast<float>(frame);
                if (filtered)
                    query.each_changed<const Position>(since, sum);
                else
                    query.each<const Position>(sum);
            }
        });
        std::printf("entities=%zu frames=%zu scan=%s us/frame=%.3f visits=%zu checksum=%.0f\n",
                    count, frames, filtered ? "changed" : "full", elapsed * 1000 / frames, visits,
                    checksum);
        const auto expectedVisits = frames * (filtered ? dirtyRows : count);
        if (visits != expectedVisits || checksum != frames * (frames + 1) / 2)
            return 1;
    }

    for (bool bitmap : {true, false}) {
        const auto version = store.structure_version();
        const auto toggle = [&](bool enabled) {
            for (auto entity : entities) {
                if (bitmap)
                    store.set_enabled<Active>(entity, enabled);
                else if (enabled)
                    store.emplace<Active>(entity);
                else
                    store.remove<Active>(entity);
            }
        };
        toggle(false);
        if (query.entity_count() != 0)
            return 1;
        toggle(true);
        const auto elapsed = ms([&] {
            for (std::size_t round = 0; round < rounds; ++round) {
                toggle(false);
                toggle(true);
            }
        });
        std::printf("entities=%zu rounds=%zu toggle=%s ms/round=%.3f\n", count, rounds,
                    bitmap ? "bitmap" : "remove_add", elapsed / rounds);
        const auto &first = store.get<Position>(entities.front());
        if (query.entity_count() != count || first.x != frames ||
            (bitmap && store.structure_version() != version))
            return 1;
    }
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--filters")
        return filter_benchmark();
    constexpr int count = 100000, rounds = 20;
    shinkou::ecs::EntityStore store;
    store.reserve(count);
    auto &shape = store.archetype<Position, Velocity>();
    std::vector<shinkou::Entity> entities;
    entities.reserve(count);
    for (int i = 0; i < count; ++i)
        entities.push_back(store.create(shape));
    // Warm transition edges and command storage before measurement.
    for (auto e : entities)
        store.emplace<Health>(e);
    for (auto e : entities)
        store.remove<Health>(e);
    const double migrate = ms([&] {
        for (int r = 0; r < rounds; ++r) {
            for (auto e : entities)
                store.emplace<Health>(e);
            for (auto e : entities)
                store.remove<Health>(e);
        }
    });
    shinkou::ecs::CommandBuffer buffer(store);
    for (auto e : entities)
        buffer.set_component<Position>(e, Position{1, 2, 3});
    buffer.playback();
    double record = 0, playback = 0;
    for (int r = 0; r < rounds; ++r) {
        record += ms([&] {
            for (auto e : entities)
                buffer.set_component<Position>(e, Position{float(r), 2, 3});
        });
        playback += ms([&] { buffer.playback(); });
    }
    double checksum = 0;
    auto &query = store.query<Position, Velocity>();
    const double update = ms([&] {
        for (int r = 0; r < 1000; ++r)
            query.each<Position, Velocity>([](shinkou::Entity, Position &p, const Velocity &v) {
                p.x += v.x * .01f;
                p.y += v.y * .01f;
                p.z += v.z * .01f;
            });
    });
    query.each<Position>([&](shinkou::Entity, Position &p) { checksum += p.x; });
    const double destroy = ms([&] {
        for (auto e : entities)
            store.destroy(e);
    });
    std::printf("entities=%d rounds=%d migrate_ms/round=%.3f record_ms/round=%.3f "
                "playback_ms/round=%.3f update_us/frame=%.3f destroy_ms=%.3f checksum=%.3f\n",
                count, rounds, migrate / rounds, record / rounds, playback / rounds,
                update * 1000 / 1000, destroy, checksum);
    if (argc > 1 && std::string_view(argv[1]) == "--storage-only")
        return 0;
    double serialChecksum = 0, parallelChecksum = 0;
    const auto serial = pipeline_benchmark(false, serialChecksum);
    const auto parallel = pipeline_benchmark(true, parallelChecksum);
    std::printf("pipeline_ms/frame serial=%.3f parallel=%.3f speedup=%.2fx checksum_serial=%.6f "
                "checksum_parallel=%.6f\n",
                serial, parallel, serial / parallel, serialChecksum, parallelChecksum);
    return serialChecksum == parallelChecksum ? 0 : 1;
}
