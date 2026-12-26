#pragma once

#include "shinkou/Types.h"
#include "shinkou/ecs/ComponentType.h"

#include <cstdint>
#include <cassert>
#include <memory>
#include <unordered_map>
#include <vector>

namespace shinkou::ecs {

class Archetype;
class ChunkAllocator;
class EntityStore;
class Query;

using ChangeVersion = std::uint64_t;
using ColumnVersion = std::atomic<ChangeVersion>;

inline constexpr std::uint32_t align_up(std::uint32_t value, std::uint32_t alignment) noexcept {
    if (alignment <= 1u)
        return value;
    return (value + alignment - 1u) & ~(alignment - 1u);
}

// One 16 KiB block of an archetype.
//
//   [ header ][ column versions ][ shared values ][ entities ][ columns ][ bitmaps ]
//
// All arrays are tightly packed and share one index space: the entity at index i
// owns slot i of every component array.  Removing an entity swaps the chunk's
// last entity into the hole, which is why chunk pointers stay stable and why a
// structural change invalidates component pointers but never the chunk itself.
struct Chunk {
    Archetype *archetype{nullptr};
    std::uint32_t count{0};
    std::uint32_t capacity{0};
    // Position of this chunk inside Archetype::chunks(), kept in sync by
    // Archetype::add_chunk/remove_chunk so a freed slot can restore the
    // partial-chunk hint without a search.
    std::uint32_t indexInArchetype{0};
    // Bumped by any structural change touching this chunk.  Systems that cache
    // per-chunk derived data compare this instead of rebuilding every frame.
    std::uint32_t orderVersion{0};

    std::uint8_t *bytes() noexcept {
        return storage_;
    }
    const std::uint8_t *bytes() const noexcept {
        return storage_;
    }

    Entity *entities() noexcept;
    const Entity *entities() const noexcept;

    void *data(TypeId id) noexcept;
    const void *data(TypeId id) const noexcept;

    template <class T> T *data() noexcept {
        static_assert(!is_shared_v<T> && !std::is_empty_v<T>, "only per-row data forms arrays");
        if constexpr (std::is_const_v<T>)
            return std::as_const(*this).data<T>();
        else
            return static_cast<T *>(data(type_id<T>()));
    }
    template <class T> const T *data() const noexcept {
        static_assert(!is_shared_v<T> && !std::is_empty_v<T>, "only per-row data forms arrays");
        return static_cast<const T *>(data(type_id<T>()));
    }
    const void *shared(TypeId id) const noexcept;
    template <class T> const T *shared() const noexcept {
        static_assert(is_shared_v<T>);
        return static_cast<const T *>(shared(type_id<T>()));
    }
    ChangeVersion change_version(TypeId id) const noexcept;
    void mark_changed(TypeId id) noexcept;
    bool is_enabled(TypeId id, std::uint32_t row) const noexcept;
    bool set_enabled(TypeId id, std::uint32_t row, bool enabled) noexcept;

    bool empty() const noexcept {
        return count == 0u;
    }
    bool full() const noexcept {
        return count >= capacity;
    }

  private:
    // A filtered callback can receive a temporary contiguous slice. Its data,
    // masks and versions still refer to the original physical chunk.
    std::uint8_t *storage_{nullptr};
    std::uint32_t firstRow_{0};
    ChangeVersion structuralVersion_{0};
    void touch_structure() noexcept;
    void initialize_enabled(std::uint32_t first, std::uint32_t rows) noexcept;
    void transfer_enabled(const Chunk &source, std::uint32_t from, std::uint32_t to) noexcept;
    const std::uint64_t *bitmap(TypeId id) const noexcept;
    friend class ChunkAllocator;
    friend class Query;
    friend class EntityStore;
};

// Unique component-type combination.  Every entity in an archetype is stored in
// the same shape of chunks, so a query that matches an archetype can iterate
// whole chunks without inspecting individual entities.
class Archetype {
  public:
    Archetype(std::vector<TypeId> types, ChunkAllocator &allocator);
    ~Archetype();
    Archetype(const Archetype &) = delete;
    Archetype &operator=(const Archetype &) = delete;

    const std::vector<TypeId> &types() const noexcept {
        return types_;
    }
    const std::vector<const ComponentTypeInfo *> &infos() const noexcept {
        return infos_;
    }
    std::uint64_t key() const noexcept {
        return key_;
    }

    bool has(TypeId id) const noexcept {
        return id < columns_.size() && columns_[id].version != 0u;
    }
    // Offset from the start of the chunk; 0 means "not present" (the entity
    // array always starts after the header, so no component array sits at 0).
    std::uint32_t offset(TypeId id) const noexcept {
        return id < columns_.size() ? columns_[id].offset : 0u;
    }
    std::uint32_t entity_offset() const noexcept {
        return entityOffset_;
    }
    std::uint32_t entity_stride() const noexcept {
        return entityStride_;
    }
    std::uint32_t capacity() const noexcept {
        return capacity_;
    }
    std::uint32_t size() const noexcept {
        return entityCount_;
    }

    const std::vector<Chunk *> &chunks() const noexcept {
        return chunks_;
    }

  private:
    std::uint32_t compute_layout(std::uint32_t capacity) noexcept;
    void add_chunk(Chunk *chunk) noexcept;
    void remove_chunk(Chunk *chunk) noexcept;
    void note_allocated() noexcept {
        ++entityCount_;
    }
    void note_freed() noexcept {
        --entityCount_;
    }

    std::vector<TypeId> types_;
    std::vector<const ComponentTypeInfo *> infos_;
    struct Column {
        std::uint32_t offset{}, size{}, version{}, bitmap{}, shared{};
    };
    std::vector<Column> columns_;
    std::vector<const ComponentTypeInfo *> sharedTypes_;
    std::vector<TypeId> enableableTypes_;
    // Only non-full shared chunks are candidates. Equality is always checked
    // even when two shared tuples hash to the same bucket.
    std::unordered_multimap<std::size_t, Chunk *> sharedPartial_;
    std::size_t shared_key(const Chunk *source, TypeId overrideId, const void *value) const;
    void unlink_partial(Chunk &chunk);
    std::uint32_t entityOffset_{0};
    std::uint32_t entityStride_{0};
    std::uint32_t capacity_{0};
    std::uint32_t entityCount_{0};
    std::uint64_t key_{0};
    std::vector<Chunk *> chunks_;
    // Archetypes live for the store lifetime. Cache migration edges so repeated
    // add/remove operations never rebuild and sort a component signature.
    std::unordered_map<TypeId, Archetype *> addEdges_;
    std::unordered_map<TypeId, Archetype *> removeEdges_;
    std::size_t firstPartialChunk_{0};
    ChunkAllocator *allocator_{nullptr};

    friend class EntityStore;
    friend struct Chunk;
    friend class ChunkAllocator;
};

// Allocates fixed 16 KiB chunks.  Pointers are stable for the store lifetime,
// which is what lets EntityInChunk live in a flat table.
class ChunkAllocator {
  public:
    ChunkAllocator();
    ~ChunkAllocator();
    ChunkAllocator(const ChunkAllocator &) = delete;
    ChunkAllocator &operator=(const ChunkAllocator &) = delete;

    Chunk *allocate(Archetype &archetype);
    void deallocate(Chunk *chunk) noexcept;
    // Snapshot only between jobs. An odd stamp means at least one write has
    // occurred since the previous snapshot. Only the first writer needs a CAS.
    ChangeVersion change_version() const noexcept {
        const auto stamp = stamp_.load(std::memory_order_relaxed);
        if (stamp & 1u)
            stamp_.store(stamp + 1, std::memory_order_relaxed);
        return (stamp + 1) / 2;
    }
    ChangeVersion write_version() noexcept {
        auto stamp = stamp_.load(std::memory_order_relaxed);
        if (!(stamp & 1u))
            stamp_.compare_exchange_strong(stamp, stamp + 1, std::memory_order_relaxed);
        return stamp / 2 + 1;
    }
    std::size_t live_chunks() const noexcept {
        return live_;
    }
    std::size_t reserved_chunks() const noexcept {
        return free_.size();
    }

  private:
    std::vector<std::unique_ptr<std::uint8_t[]>> blocks_;
    std::vector<Chunk *> free_;
    std::size_t live_{0};
    mutable std::atomic<ChangeVersion> stamp_{0};
};

inline Entity *Chunk::entities() noexcept {
    return reinterpret_cast<Entity *>(bytes() + archetype->entity_offset()) + firstRow_;
}

inline const Entity *Chunk::entities() const noexcept {
    return reinterpret_cast<const Entity *>(bytes() + archetype->entity_offset()) + firstRow_;
}

inline void *Chunk::data(TypeId id) noexcept {
    auto *array = const_cast<void *>(std::as_const(*this).data(id));
    if (array)
        mark_changed(id);
    return array;
}

inline const void *Chunk::data(TypeId id) const noexcept {
    if (id >= archetype->columns_.size())
        return nullptr;
    const auto &column = archetype->columns_[id];
    return column.offset ? bytes() + column.offset + firstRow_ * column.size : nullptr;
}

inline const void *Chunk::shared(TypeId id) const noexcept {
    const auto offset = id < archetype->columns_.size() ? archetype->columns_[id].shared : 0u;
    return offset ? bytes() + offset : nullptr;
}

inline void Chunk::touch_structure() noexcept {
    ++orderVersion;
    structuralVersion_ = archetype->allocator_->write_version();
}

inline void Chunk::mark_changed(TypeId id) noexcept {
    if (!archetype->has(id))
        return;
    const auto stamp = archetype->allocator_->write_version();
    auto *version = reinterpret_cast<ColumnVersion *>(bytes() + archetype->columns_[id].version);
    if (version->load(std::memory_order_relaxed) != stamp)
        version->store(stamp, std::memory_order_relaxed);
}

inline ChangeVersion Chunk::change_version(TypeId id) const noexcept {
    if (!archetype->has(id))
        return 0;
    const auto offset = archetype->columns_[id].version;
    const auto *version = reinterpret_cast<const ColumnVersion *>(bytes() + offset);
    const auto stamp = version->load(std::memory_order_relaxed);
    return stamp > structuralVersion_ ? stamp : structuralVersion_;
}

} // namespace shinkou::ecs
