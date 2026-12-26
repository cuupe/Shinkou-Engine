#pragma once

#include "shinkou/Types.h"
#include "shinkou/ecs/Chunk.h"
#include "shinkou/ecs/Query.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace shinkou::ecs {

// Entity -> (chunk, slot) indirection, exactly one flat array entry per entity
// index.  Resolving an entity is one array read, never a hash lookup.
struct EntityInChunk {
    Chunk *chunk{nullptr};
    std::uint32_t index{0};
};

// DOTS-style entity/component storage.
//
// Responsibilities:
//   * 8-byte entity handles: {index, generation}, recycled indices bumped on
//     destroy so stale handles fail validation.
//   * archetypes keyed by the unique component-type set, stored in 16 KiB
//     struct-of-arrays chunks.
//   * structural changes (add/remove component) migrate an entity between
//     archetypes, copying the shared component values and swap-removing the
//     source slot.
//   * cached queries that iterate whole chunks.
//
// The store is single-threaded for structural changes (like Unity's
// EntityManager); component reads and writes inside a chunk are safe to
// distribute over worker threads between sync points.
class EntityStore {
  public:
    EntityStore();
    ~EntityStore();
    EntityStore(const EntityStore &) = delete;
    EntityStore &operator=(const EntityStore &) = delete;

    // ---- entities -------------------------------------------------------
    Entity create() noexcept;
    Entity create(Archetype &archetype) noexcept;
    // Fills caller-owned output with entities, initializing contiguous component
    // columns once per chunk. Same defaults and generation rules as create().
    // output must hold count handles; archetype must belong to this store.
    void create_batch(Archetype &archetype, Entity *output, std::size_t count) noexcept;
    void destroy(Entity entity) noexcept;
    void clear() noexcept;
    bool valid(Entity entity) const noexcept;
    std::size_t alive_count() const noexcept {
        return aliveCount_;
    }
    std::size_t capacity() const noexcept {
        return table_.size() > 0u ? table_.size() - 1u : 0u;
    }
    void reserve(std::size_t entityCapacity);
    EntityInChunk locate(Entity entity) const noexcept;

    // ---- archetypes -----------------------------------------------------
    Archetype &empty_archetype() noexcept {
        return *emptyArchetype_;
    }
    const Archetype &empty_archetype() const noexcept {
        return *emptyArchetype_;
    }

    template <class... Ts> Archetype &archetype() {
        return find_or_create_archetype(std::initializer_list<TypeId>{type_id<Ts>()...});
    }

    Archetype &find_or_create_archetype(std::initializer_list<TypeId> types);
    Archetype &find_or_create_archetype(const std::vector<TypeId> &types);

    std::size_t archetype_count() const noexcept {
        return archetypeList_.size();
    }
    const std::vector<Archetype *> &archetypes() const noexcept {
        return archetypeList_;
    }
    // A chunk can stay alive while one of its entity indices is recycled.
    // Check this stamp before reusing cached valid(Entity) decisions.
    std::uint64_t entity_lifetime_version() const noexcept {
        return entityLifetimeVersion_;
    }
    std::uint64_t structure_version() const noexcept {
        return structureVersion_;
    }
    // Take a checkpoint between jobs. Writable references must be reacquired
    // after a checkpoint, or the caller must explicitly mark the column dirty.
    ChangeVersion change_version() const noexcept {
        return allocator_.change_version();
    }
    std::size_t chunk_count() const noexcept {
        return allocator_.live_chunks();
    }

    // ---- components -----------------------------------------------------
    template <class T> bool has(Entity entity) const noexcept {
        const auto in = locate(entity);
        return in.chunk && in.chunk->archetype->has(type_id<T>());
    }

    template <class T> bool is_enabled(Entity entity) const noexcept {
        static_assert(is_enableable_v<T>);
        const auto in = locate(entity);
        return in.chunk && in.chunk->is_enabled(type_id<T>(), in.index);
    }
    template <class T> bool set_enabled(Entity entity, bool enabled) noexcept {
        static_assert(is_enableable_v<T>);
        const auto in = locate(entity);
        return in.chunk && in.chunk->set_enabled(type_id<T>(), in.index, enabled);
    }

    template <class T> ComponentAccess<T> *try_get(Entity entity) noexcept {
        const auto in = locate(entity);
        if (!in.chunk)
            return nullptr;
        if constexpr (is_shared_v<T>) {
            return in.chunk->shared<T>();
        } else if constexpr (std::is_empty_v<T>) {
            return in.chunk->archetype->has(type_id<T>()) ? &detail::tag_instance<T>() : nullptr;
        } else {
            auto *array = in.chunk->data<T>();
            return array ? array + in.index : nullptr;
        }
    }

    template <class T> const T *try_get(Entity entity) const noexcept {
        return const_cast<EntityStore *>(this)->try_get<const T>(entity);
    }

    template <class T> ComponentAccess<T> &get(Entity entity) {
        auto *value = try_get<T>(entity);
        assert(value && "component not present on entity");
        return *value;
    }

    template <class T> const T &get(Entity entity) const {
        return const_cast<EntityStore *>(this)->template get<const T>(entity);
    }

    template <class T, class... Args> ComponentAccess<T> &emplace(Entity entity, Args &&...args) {
        static_assert(!std::is_const_v<T>);
        assert(valid(entity));
        const auto in = table_[entity.id];
        const auto type = type_id<T>();
        const bool present = in.chunk->archetype->has(type);
        Archetype &target = present ? *in.chunk->archetype : archetype_plus(*in.chunk->archetype, type);
        std::uint32_t targetIndex = 0;
        if constexpr (is_shared_v<T>) {
            const T value(std::forward<Args>(args)...);
            if (present && *in.chunk->shared<T>() == value)
                return *in.chunk->shared<T>();
            auto *chunk = acquire_slot(target, targetIndex, in.chunk, type, &value);
            migrate(entity, in, *chunk, targetIndex);
            return *chunk->template shared<T>();
        } else if constexpr (std::is_empty_v<T>) {
            // Tags have no array. Never construct one at offset zero (the header).
            if (!present) {
                auto *chunk = acquire_slot(target, targetIndex, in.chunk);
                migrate(entity, in, *chunk, targetIndex);
            }
            return detail::tag_instance<T>();
        } else {
            if (present) {
                auto *existing = in.chunk->data<T>() + in.index;
                // A constructor argument may refer to the old component.
                T replacement(std::forward<Args>(args)...);
                existing->~T();
                return *::new (existing) T(std::move_if_noexcept(replacement));
            }
            auto *chunk = acquire_slot(target, targetIndex, in.chunk);
            auto *slot = chunk->bytes() + target.offset(type) + targetIndex * sizeof(T);
            auto *component = ::new (slot) T(std::forward<Args>(args)...);
            migrate(entity, in, *chunk, targetIndex);
            return *component;
        }
    }

    template <class T, class... Args> ComponentAccess<T> &emplace_or_replace(Entity entity, Args &&...args) {
        return emplace<T>(entity, std::forward<Args>(args)...);
    }

    template <class T> void set(Entity entity, const T &value) {
        if constexpr (!is_shared_v<T>) {
            if (auto *slot = try_get<T>(entity)) {
                *slot = value;
                return;
            }
        }
        emplace<T>(entity, value);
    }

    template <class T> void remove(Entity entity) {
        const auto in = locate(entity);
        if (!in.chunk)
            return;
        const auto type = type_id<T>();
        if (!in.chunk->archetype->has(type))
            return;
        Archetype &target = archetype_minus(*in.chunk->archetype, type);

        std::uint32_t targetIndex = 0;
        Chunk *targetChunk = acquire_slot(target, targetIndex, in.chunk);
        migrate(entity, in, *targetChunk, targetIndex);
    }

    // ---- queries --------------------------------------------------------
    template <class... Ts> Query &query() const {
        std::array<TypeId, sizeof...(Ts)> ids{type_id<Ts>()...};
        std::sort(ids.begin(), ids.end());
        const std::uint64_t key = hash_type_ids(ids.data(), ids.size());
        // operator[] on an existing key does not allocate, so the steady-state
        // frame path performs no heap allocation.
        auto &bucket = queries_[key];
        for (auto &candidate : bucket) {
            if (candidate->signature_matches(ids.data(), ids.size()))
                return *candidate;
        }
        bucket.push_back(std::make_unique<Query>(*this, std::vector<TypeId>(ids.begin(), ids.end()),
                                                 std::vector<TypeId>{}));
        return *bucket.back();
    }
    Query &query_with(std::vector<TypeId> all, std::vector<TypeId> none = {}) const;

    // Visits every live entity exactly once.  Intended for editor and debug
    // paths, not for per-frame simulation.
    template <class Fn> void each_entity(Fn &&fn) {
        for (std::uint32_t id = 1; id < table_.size(); ++id) {
            const auto in = table_[id];
            if (!in.chunk)
                continue;
            fn(Entity{id, versions_[id]});
        }
    }

  private:
    friend class Query;
    friend class CommandBuffer;

    std::uint32_t allocate_entity_index() noexcept;
    Archetype &find_or_create_archetype_sorted(std::vector<TypeId> types);
    Chunk *acquire_slot(Archetype &archetype, std::uint32_t &index,
                        const Chunk *source = nullptr, TypeId overrideId = kInvalidTypeId,
                        const void *value = nullptr) noexcept;
    Chunk *acquire_shared(Archetype &archetype, const Chunk *source,
                          TypeId overrideId, const void *value) noexcept;
    void release_slot(Chunk &chunk, std::uint32_t index) noexcept;
    void migrate(Entity entity, EntityInChunk in, Chunk &target, std::uint32_t targetIndex) noexcept;
    void destroy_slot(Chunk &chunk, std::uint32_t index) noexcept;
    Archetype &archetype_plus(Archetype &base, TypeId add);
    Archetype &archetype_minus(Archetype &base, TypeId remove);

    std::vector<EntityInChunk> table_{EntityInChunk{}};
    std::vector<std::uint32_t> versions_{0u};
    std::vector<std::uint32_t> freeIndices_;
    std::unordered_map<std::uint64_t, std::vector<std::unique_ptr<Archetype>>> archetypesByKey_;
    std::vector<Archetype *> archetypeList_;
    std::unique_ptr<Archetype> emptyArchetype_;
    ChunkAllocator allocator_;
    std::vector<TypeId> typeScratch_;
    mutable std::unordered_map<std::uint64_t, std::vector<std::unique_ptr<Query>>> queries_;
    std::size_t aliveCount_{0};
    std::uint32_t nextIndex_{1};
    std::uint64_t structureVersion_{1};
    std::uint64_t entityLifetimeVersion_{1};
};

} // namespace shinkou::ecs
