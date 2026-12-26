#include "shinkou/ecs/ChunkPipeline.h"
#include "shinkou/ecs/CommandBuffer.h"
#include "shinkou/ecs/EntityStore.h"
#include "shinkou/ecs/Parallel.h"
#include "shinkou/ecs/Registry.h"
#include "BufferBlobTests.h"
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
struct Position { int value{}; };
struct Velocity { int value{2}; };
struct Result { int value{}; };
struct Tracked {
    static inline int alive = 0;
    static inline int copies = 0;
    std::string text;
    Tracked() { ++alive; }
    explicit Tracked(std::string s) : text(std::move(s)) { ++alive; }
    Tracked(const Tracked& t) : text(t.text) { ++alive; ++copies; }
    ~Tracked() { --alive; }
};
struct alignas(256) Aligned {
    std::uint64_t values[32]{};
    Aligned() {
        if (reinterpret_cast<std::uintptr_t>(this) % alignof(Aligned))
            throw std::runtime_error("misaligned arena payload");
    }
};
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void storage_lifetimes() {
    shinkou::ecs::EntityStore store;
    auto& shape = store.archetype<Tracked, Position>();
    std::vector<shinkou::Entity> entities;
    for (int i = 0; i < 3000; ++i) {
        auto e = store.create(shape);
        store.get<Tracked>(e).text = std::to_string(i);
        store.get<Position>(e).value = i;
        entities.push_back(e);
    }
    // Delete non-last slots, then delete chunks from the tail. Both the live
    // source element and the swapped chunk index must be handled correctly.
    for (int i = 0; i < 3000; i += 2) store.destroy(entities[i]);
    check(Tracked::alive == 1500, "swap-back leaked the old last component");
    for (int i = 2999; i >= 1; i -= 2) {
        check(store.get<Tracked>(entities[i]).text == std::to_string(i), "swap-back corrupted payload");
        store.emplace<Velocity>(entities[i]);
        store.remove<Velocity>(entities[i]);
        store.destroy(entities[i]);
    }
    check(Tracked::alive == 0, "migration/retirement leaked components");
}

void command_lifetimes() {
    shinkou::ecs::EntityStore store;
    const auto e = store.create();
    shinkou::ecs::CommandBuffer commands(store);
    commands.reserve(10000);
    for (int i = 0; i < 10000; ++i) commands.add_component<Tracked>(e, std::to_string(i));
    check(Tracked::alive == 10000, "recorded payload ownership");
    const auto capacity = commands.payload_capacity();
    commands.playback();
    check(Tracked::alive == 1 && store.get<Tracked>(e).text == "9999", "payload destructor/playback");
    for (int i = 0; i < 10000; ++i) commands.add_component<Tracked>(e, "reused");
    check(commands.payload_capacity() == capacity, "arena pages not reused");
    commands.clear();
    check(Tracked::alive == 1, "clear must destroy unplayed payloads");
    // Verify over-aligned placement without inserting into a chunk (the chunk
    // allocator only promises 64-byte alignment).
    for (int i = 0; i < 128; ++i) commands.add_component<Aligned>(e);
    commands.clear();
    store.clear();
    check(Tracked::alive == 0, "store teardown leaked payloads");
}

void dependency_graph(std::size_t workers) {
    shinkou::jobs::JobSystem jobs(workers);
    shinkou::ecs::EntityStore store;
    auto& shape = store.archetype<Position, Velocity, Result>();
    std::vector<shinkou::Entity> entities;
    for (int i = 0; i < 20000; ++i) entities.push_back(store.create(shape));
    auto& p = store.query<Position>();
    auto& v = store.query<Velocity>();
    auto& all = store.query<Position, Velocity, Result>();
    shinkou::ecs::ChunkPipeline pipeline;
    pipeline.add<Position>(p, [](auto& c, Position* values) {
        for (unsigned i = 0; i < c.count; ++i) ++values[i].value;
    });
    pipeline.add<Velocity>(v, [](auto& c, Velocity* values) {
        for (unsigned i = 0; i < c.count; ++i) ++values[i].value;
    });
    pipeline.add<const Position, const Velocity, Result>(all,
        [](auto& c, const Position* p, const Velocity* v, Result* result) {
            for (unsigned i = 0; i < c.count; ++i) result[i].value = p[i].value + v[i].value;
        });
    // Write-after-read must wait for the result system, not just the first writer.
    pipeline.add<Position>(p, [](auto& c, Position* p) {
        for (unsigned i = 0; i < c.count; ++i) p[i].value += 10;
    });
    for (int frame = 1; frame <= 30; ++frame) {
        pipeline.run(frame % 2 ? &jobs : nullptr);
        for (auto e : entities) {
            check(store.get<Position>(e).value == frame * 11, "write-after-read dependency");
            check(store.get<Result>(e).value == frame * 12 - 8, "diamond dependency");
        }
    }
    // Query cache preparation must observe chunks allocated after graph compilation.
    const auto later = store.create(shape);
    pipeline.run(&jobs);
    check(store.get<Result>(later).value == 4, "new entity missing from pipeline query");
    pipeline.clear();
    bool fail = true;
    pipeline.add<Position>(p, [&](auto&, Position*) { if (fail) throw std::runtime_error("kernel failure"); });
    pipeline.add<Position>(p, [](auto&, Position*) {});
    pipeline.add<const Velocity>(v, [](auto&, const Velocity*) {});
    bool caught = false;
    try { pipeline.run(&jobs); } catch (const std::runtime_error&) { caught = true; }
    check(caught, "kernel exception not delivered to caller");
    fail = false;
    pipeline.run(&jobs);
    check(jobs.take_exception() == nullptr, "pipeline leaked an exception to the shared pool");
}

void independent_readers() {
    shinkou::jobs::JobSystem jobs(4);
    shinkou::ecs::EntityStore store;
    store.create(store.archetype<Position>());
    auto& query = store.query<Position>();
    shinkou::ecs::ChunkPipeline pipeline;
    std::atomic<int> entered{0};
    auto reader = [&](auto&, const Position*) {
        entered.fetch_add(1);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (entered.load() != 2) {
            if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("readers serialized");
            std::this_thread::yield();
        }
    };
    pipeline.add<const Position>(query, reader);
    pipeline.add<const Position>(query, reader);
    pipeline.run(&jobs);
}

void parallel_commands() {
    shinkou::jobs::JobSystem jobs(4);
    shinkou::ecs::EntityStore store;
    auto& shape = store.archetype<Position>();
    for (int i = 0; i < 10000; ++i) store.get<Position>(store.create(shape)).value = i;
    auto& query = store.query<Position>();
    shinkou::ecs::CommandBufferGroup commands(store);
    const auto destination = store.create(store.archetype<Result>());
    std::size_t created = 0;
    for (int frame = 0; frame < 3; ++frame) {
        const auto expectedLast = query.chunks().back()->entities()[0].id;
        const auto sourceChunks = query.chunks().size();
        shinkou::ecs::parallel_chunks_recorded<Position>(jobs, query, 2, commands,
            [destination](auto& chunk, auto& buffer, Position* p) {
                for (unsigned i = 0; i < chunk.count; ++i)
                    buffer.template set_component<Result>(chunk.entities()[i], Result{p[i].value * 2});
                const auto child = buffer.create_entity();
                buffer.template add_component<Velocity>(child);
                buffer.template set_component<Result>(destination, Result{int(chunk.entities()[0].id)});
            });
        commands.playback();
        created += sourceChunks;
        check(store.get<Result>(destination).value == int(expectedLast), "partition playback order changed");
        check(store.query<Velocity>().entity_count() == created, "partition placeholders not resolved");
        check(store.query<Position, Result>().entity_count() == 10000, "parallel commands lost entities");
        store.query<Position, Result>().each<Position, Result>([](auto, auto& p, auto& r) {
            check(r.value == p.value * 2, "parallel command payload corrupted");
        });
    }
    bool caught = false;
    try {
        shinkou::ecs::parallel_chunks_recorded<Position>(jobs, query, 1, commands,
            [](auto&, auto& buffer, Position*) { buffer.create_entity(); throw std::runtime_error("record failure"); });
    } catch (const std::runtime_error&) { caught = true; }
    check(caught, "recording exception not propagated");
    commands.prepare(1); // Failed recording must have dropped every partition.
}

void bulk_entities() {
    shinkou::ecs::Registry registry;
    auto& store = registry.store();
    auto& shape = store.archetype<Position, Velocity, Tracked>();
    std::vector<shinkou::Entity> first(17), batch(12345);
    registry.create_batch(shape, first.data(), first.size());
    for (std::size_t i = 0; i < first.size(); i += 2) registry.destroy(first[i]);
    registry.create_batch(shape, batch.data(), batch.size());
    check(Tracked::alive == 12353, "batch creation did not preserve partial chunks");
    for (auto e : batch) {
        check(store.valid(e), "batch entity not live");
        check(store.get<Position>(e).value == 0 && store.get<Velocity>(e).value == 2,
              "batch component defaults differ from scalar creation");
        check(store.get<Tracked>(e).text.empty(), "nontrivial batch defaults");
    }
    registry.create_batch(shape, nullptr, 0);
    auto& query = store.query<Position, Velocity>();
    check(query.entity_count() == 12353, "batch query missed entities");
    int observed = 0;
    registry.set_destroy_observer(&observed, [](void* state, shinkou::Entity) noexcept {
        ++*static_cast<int*>(state);
    });
    const auto copies = Tracked::copies;
    registry.clear();
    check(observed == 12353 && Tracked::alive == 0, "bulk clear observer/destructor lifetime");
    check(Tracked::copies == copies, "bulk clear must not copy dying components");
    check(shape.size() == 0 && store.chunk_count() == 0, "bulk clear left live typed chunks");
    check(query.entity_count() == 0, "cached query retained cleared chunks");
    std::vector<shinkou::Entity> reused(batch.size());
    registry.create_batch(shape, reused.data(), reused.size());
    for (auto old : batch) check(!store.valid(old), "pre-clear handle became valid after batch reuse");
    check(query.entity_count() == reused.size(), "query missed recycled batch chunks");
    registry.clear();
    check(Tracked::alive == 0, "repeated bulk clear leaked components");
}

void incremental_queries() {
    shinkou::ecs::EntityStore store;
    auto& all = store.query<>();
    auto& withoutPosition = store.query_with({}, {shinkou::ecs::type_id<Position>()});
    auto& positions = store.query<Position>();
    check(all.entity_count() == 0 && withoutPosition.entity_count() == 0, "initial queries not empty");
    std::vector<shinkou::Entity> empty(5000);
    store.create_batch(store.empty_archetype(), empty.data(), empty.size());
    check(all.entity_count() == 5000 && withoutPosition.entity_count() == 5000,
          "query omitted empty-archetype entities");
    const auto p = store.create(store.archetype<Position>());
    check(positions.entity_count() == 1 && all.entity_count() == 5001, "new matching archetype not scanned");
    store.create(store.archetype<Velocity>());
    check(withoutPosition.entity_count() == 5001 && positions.entity_count() == 1,
          "new unrelated archetype invalidated query signature");
    store.emplace<Velocity>(p);
    check(positions.entity_count() == 1, "new combined archetype missed");
    store.clear();
    check(store.chunk_count() == 1, "empty archetype should retain only one spare chunk");
    check(all.entity_count() == 0 && positions.entity_count() == 0 && withoutPosition.entity_count() == 0,
          "clear left cached query data");
    store.create(store.archetype<Position, Result>());
    check(positions.entity_count() == 1 && all.entity_count() == 1,
          "incremental query failed after clear and new archetype");
    for (auto e : empty) check(!store.valid(e), "empty batch handle revived after clear");
}

struct Material : shinkou::ecs::ISharedComponentData {
    int id{};
    bool operator==(const Material &other) const noexcept { return id == other.id; }
};
struct Scene : shinkou::ecs::ISharedComponentData {
    std::string name;
    bool operator==(const Scene &other) const noexcept { return name == other.name; }
};
struct Active : shinkou::ecs::IEnableableComponent {};
struct Moving : shinkou::ecs::IEnableableComponent { int speed{5}; };

void shared_chunks() {
    using namespace shinkou::ecs;
    Registry registry;
    auto &store = registry.store();
    auto &shape = store.archetype<Position, Material, Scene, Active>();
    check(shape.entity_stride() == sizeof(shinkou::Entity) + sizeof(Position),
          "shared values or tags charged per row");
    std::vector<shinkou::Entity> ids(2 * shape.capacity());
    registry.create_batch(shape, ids.data(), ids.size());
    const auto a = ids[0], b = ids[1], c = ids[2];
    const auto red = Material{{}, 7};
    const auto yard = Scene{{}, "yard"};
    auto *original = store.locate(a).chunk;
    static_assert(std::is_same_v<decltype(registry.get<Material>(a)), const Material &>);
    check(original->full() && &registry.get<Material>(a) == &registry.get<Material>(b),
          "one shared instance per chunk");
    registry.get<Position>(a).value = 88;
    registry.set_enabled<Active>(a, false);
    store.set(a, red);
    auto *redChunk = store.locate(a).chunk;
    check(redChunk != original && redChunk->archetype == original->archetype &&
              !registry.is_enabled<Active>(a) && registry.get<Position>(a).value == 88,
          "shared regrouping lost state or changed signature");
    check(store.locate(store.create(shape)).chunk == original, "shared hole in full chunk lost");
    const auto unchanged = store.change_version();
    registry.emplace_or_replace<Material>(a, red);
    check(store.change_version() == unchanged && store.locate(a).chunk == redChunk,
          "equal shared assignment moved or dirtied the entity");
    store.set(b, red);
    store.set(c, red);
    store.set(b, yard);
    store.set(c, yard);
    check(store.locate(b).chunk == store.locate(c).chunk && store.locate(b).chunk != redChunk,
          "tuple grouping ignored a second shared component");
    store.emplace<Velocity>(b);
    store.remove<Velocity>(b);
    check(store.get<Scene>(b) == yard && store.get<Material>(b) == red &&
              store.locate(b).chunk == store.locate(c).chunk, "migration lost shared tuple");
    int rows = 0;
    store.query<Material, Scene>().each<Material, Scene>(with_shared(yard),
        [&](auto, const Material &material, const Scene &scene) {
            check(material == red && scene == yard, "shared filter returned unrelated rows");
            ++rows;
        });
    check(rows == 2, "shared filter count");
    CommandBuffer commands(store);
    commands.set_component(a, yard);
    commands.set_enabled<Active>(a, true);
    commands.remove_component<Material>(b);
    commands.playback();
    check(store.locate(a).chunk == store.locate(c).chunk && registry.is_enabled<Active>(a) &&
              !store.has<Material>(b) && store.get<Scene>(b) == yard,
          "deferred shared migration or enable failed");
    registry.clear();
    check(store.get<Scene>(store.create(shape)).name.empty(), "recycled chunk retained shared data");
}

void enableable_queries() {
    using namespace shinkou::ecs;
    EntityStore store;
    auto &shape = store.archetype<Position, Active, Moving>();
    auto &query = store.query<Position, Active, Moving>();
    auto &inactive = store.query_with({type_id<Position>()}, {type_id<Active>()});
    std::vector<shinkou::Entity> ids(3000);
    store.create_batch(shape, ids.data(), ids.size());
    check(query.entity_count() == ids.size() && !inactive.entity_count(), "default enabled mask");
    const auto location = store.locate(ids[63]);
    const auto order = location.chunk->orderVersion;
    const auto structure = store.structure_version();
    std::size_t expected = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        store.set_enabled<Active>(ids[i], i % 3 != 0);
        store.set_enabled<Moving>(ids[i], i % 5 != 0);
        expected += i % 3 != 0 && i % 5 != 0;
    }
    check(store.has<Moving>(ids[0]) && store.get<const Moving>(ids[0]).speed == 5 &&
              store.locate(ids[63]).chunk == location.chunk && store.locate(ids[63]).index == location.index &&
              location.chunk->orderVersion == order && store.structure_version() == structure,
          "bitmap toggle caused structural change");
    check(query.entity_count() == expected && inactive.entity_count() == 1000, "all/none masks");
    std::size_t visited = 0;
    const auto visit = [&](Chunk &range) { visited += range.count; };
    for (auto *chunk : query.chunks())
        query.visit(*chunk, visit);
    check(visited == expected, "direct query visit missed enabled ranges");
    shinkou::jobs::JobSystem jobs(3);
    parallel_chunks<Position>(jobs, query, 1, [](Chunk &chunk, Position *p) {
        for (unsigned row = 0; row < chunk.count; ++row)
            p[row].value = static_cast<int>(chunk.entities()[row].id);
    });
    ChunkPipeline pipeline;
    pipeline.add<Position>(query, [](Chunk &chunk, Position *p) {
        for (unsigned row = 0; row < chunk.count; ++row)
            ++p[row].value;
    }, 1);
    pipeline.run(&jobs);
    CommandBufferGroup group(store);
    parallel_chunks_recorded<const Position>(jobs, query, 2, group,
        [](Chunk &chunk, CommandBuffer &commands, const Position *p) {
            for (unsigned row = 0; row < chunk.count; ++row)
                commands.set_component(chunk.entities()[row], Result{p[row].value});
        });
    group.playback();
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const bool selected = i % 3 != 0 && i % 5 != 0;
        const auto *result = store.try_get<const Result>(ids[i]);
        check(store.is_enabled<Active>(ids[i]) == (i % 3 != 0) &&
                  store.is_enabled<Moving>(ids[i]) == (i % 5 != 0), "swap-back corrupted masks");
        check((result != nullptr) == selected &&
                  store.get<const Position>(ids[i]).value == (selected ? int(ids[i].id) + 1 : 0) &&
                  (!result || result->value == int(ids[i].id) + 1), "masked chunk slice misaligned");
    }
    store.remove<Active>(ids[0]);
    check(inactive.entity_count() == 1000, "none lost entity without enableable type");
    store.emplace<Active>(ids[0]);
    check(store.is_enabled<Active>(ids[0]) && !store.is_enabled<Moving>(ids[0]), "new bit default");
    store.destroy(ids[0]);
    check(!store.set_enabled<Active>(ids[0], true), "stale entity toggle");
    store.clear();
    store.create_batch(shape, ids.data(), ids.size());
    check(query.entity_count() == ids.size(), "recycled bitmap not reset");
}

void change_filters() {
    using namespace shinkou::ecs;
    Registry registry;
    auto &store = registry.store();
    auto &shape = store.archetype<Position, Velocity, Active>();
    std::vector<shinkou::Entity> ids(2 * shape.capacity() + 1);
    store.create_batch(shape, ids.data(), ids.size());
    const auto e = ids.back();
    auto &query = store.query<Position, Velocity>();
    const auto initial = store.change_version();
    check(type_id<const Position>() == type_id<Position>(), "const changed component identity");
    std::as_const(registry).each<Position>([](auto, const auto &) {});
    ChunkPipeline readers;
    readers.add<const Velocity>(query, [](auto &, const Velocity *) {});
    readers.run();
    store.set_enabled<Active>(e, true);
    check(store.change_version() == initial, "read or no-op toggle dirtied a column");
    store.get<Position>(e).value = 27;
    unsigned rows = 0;
    query.each_changed<const Velocity>(initial, [&](auto, const Velocity &) { ++rows; });
    query.each_changed<const Position>(initial, [&](auto entity, const Position &p) {
        check(entity == e && p.value == 27, "wrong changed chunk");
        ++rows;
    });
    check(rows == 1, "change filter leaked between columns");
    const auto second = store.change_version();
    query.each_chunk<Velocity>(changed<Position>(initial), [](Chunk &, Velocity *v) { v->value = 4; });
    query.each_changed<const Position>(second, [&](auto, const Position &) { ++rows; });
    check(rows == 1 && store.get<const Velocity>(e).value == 4 &&
              store.locate(e).chunk->change_version(type_id<Velocity>()) > second,
          "independent checkpoint or explicit write marking");
    const auto beforeToggle = store.change_version();
    store.set_enabled<Active>(e, false);
    check(store.locate(e).chunk->change_version(type_id<Active>()) > beforeToggle &&
              store.locate(e).chunk->change_version(type_id<Position>()) <= beforeToggle,
          "enable change must dirty only its own type");
    const auto beforeDestroy = store.change_version();
    store.destroy(ids[0]);
    rows = 0;
    query.each_changed<const Position>(beforeDestroy, [&](auto, const Position &) { ++rows; });
    check(rows == shape.capacity() - 1, "structural change missed source chunk");
    const auto beforeReuse = store.change_version();
    store.clear();
    store.create(shape);
    query.each_changed<const Position>(beforeReuse, [&](auto, const Position &) { ++rows; });
    check(rows == shape.capacity(), "recycled chunk inherited stale version");
}
}

int main() {
    try {
        storage_lifetimes();
        run_buffer_blob_tests();
        command_lifetimes();
        dependency_graph(1);
        dependency_graph(4);
        independent_readers();
        parallel_commands();
        bulk_entities();
        incremental_queries();
        shared_chunks();
        enableable_queries();
        change_filters();
        std::puts("ecs runtime tests passed");
        return 0;
    } catch (const std::exception& e) {
        std::printf("FAIL: %s\n", e.what());
        return 1;
    }
}
