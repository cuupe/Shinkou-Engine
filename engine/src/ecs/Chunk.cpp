#include "shinkou/ecs/Chunk.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <stdexcept>

namespace shinkou::ecs {

Archetype::Archetype(std::vector<TypeId> types, ChunkAllocator &allocator)
    : types_(std::move(types)), allocator_(&allocator) {
    std::sort(types_.begin(), types_.end());
    types_.erase(std::unique(types_.begin(), types_.end()), types_.end());
    key_ = hash_type_ids(types_.data(), types_.size());

    TypeId maxId = 0;
    for (const auto id : types_)
        maxId = std::max(maxId, id);
    columns_.resize(static_cast<std::size_t>(maxId) + 1u);

    infos_.reserve(types_.size());
    std::uint32_t cursor = align_up(sizeof(Chunk), alignof(ColumnVersion));
    entityStride_ = static_cast<std::uint32_t>(sizeof(Entity));
    for (const auto id : types_) {
        const auto *info = type_info(id);
        assert(info && "component type used before registration");
        if (info->alignment > 64 || info->size > kChunkSize)
            throw std::length_error("component exceeds chunk alignment or size");
        infos_.push_back(info);
        auto &column = columns_[id];
        column.version = cursor;
        cursor += sizeof(ColumnVersion);
        column.size = info->size;
        if (info->enableable)
            enableableTypes_.push_back(id);
        if (info->shared)
            sharedTypes_.push_back(info);
        if (info->per_entity())
            entityStride_ += info->size;
    }
    for (const auto *info : sharedTypes_) {
        cursor = align_up(cursor, info->alignment);
        columns_[info->id].shared = cursor;
        cursor += info->size;
    }
    entityOffset_ = align_up(cursor, alignof(Entity));
    if (entityOffset_ >= kChunkSize)
        throw std::length_error("chunk metadata exceeds 16 KiB");

    // Find the largest capacity whose exact layout still fits in 16 KiB.
    const std::uint32_t available = kChunkSize - entityOffset_;
    std::uint32_t capacity = available / std::max(entityStride_, 1u);
    while (capacity && compute_layout(capacity) > kChunkSize)
        --capacity;
    if (!capacity)
        throw std::length_error("archetype cannot fit one entity in 16 KiB");
}

Archetype::~Archetype() = default;

std::uint32_t Archetype::compute_layout(std::uint32_t capacity) noexcept {
    capacity_ = capacity;
    std::uint32_t cursor = entityOffset_ + capacity * static_cast<std::uint32_t>(sizeof(Entity));
    for (const auto *info : infos_) {
        if (!info->per_entity())
            continue;
        cursor = align_up(cursor, info->alignment);
        columns_[info->id].offset = cursor;
        cursor += capacity * info->size;
    }
    for (const auto id : enableableTypes_) {
        cursor = align_up(cursor, alignof(std::uint64_t));
        columns_[id].bitmap = cursor;
        cursor += ((capacity + 63u) / 64u) * sizeof(std::uint64_t);
    }
    return cursor;
}

std::size_t Archetype::shared_key(const Chunk *source, TypeId overrideId, const void *value) const {
    std::size_t key = 0;
    for (const auto *info : sharedTypes_) {
        auto *part = info->id == overrideId ? value : source ? source->shared(info->id) : nullptr;
        key = key * core::fnv1aPrime ^ info->hash(part ? part : info->defaultValue());
    }
    return key;
}

void Archetype::unlink_partial(Chunk &chunk) {
    const auto range = sharedPartial_.equal_range(shared_key(&chunk, kInvalidTypeId, nullptr));
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == &chunk) {
            sharedPartial_.erase(it);
            return;
        }
    }
    assert(false && "shared partial chunk was not indexed");
}

const std::uint64_t *Chunk::bitmap(TypeId id) const noexcept {
    const auto offset = id < archetype->columns_.size() ? archetype->columns_[id].bitmap : 0u;
    return offset ? reinterpret_cast<const std::uint64_t *>(bytes() + offset) : nullptr;
}

bool Chunk::is_enabled(TypeId id, std::uint32_t row) const noexcept {
    if (row >= count)
        return false;
    const auto *bits = bitmap(id);
    row += firstRow_;
    return bits && (bits[row / 64] & (std::uint64_t{1} << (row % 64)));
}

bool Chunk::set_enabled(TypeId id, std::uint32_t row, bool enabled) noexcept {
    if (row >= count)
        return false;
    auto *bits = const_cast<std::uint64_t *>(bitmap(id));
    if (!bits)
        return false;
    row += firstRow_;
    auto &word = bits[row / 64];
    const auto bit = std::uint64_t{1} << (row % 64);
    if (bool(word & bit) != enabled) {
        word ^= bit;
        mark_changed(id);
    }
    return true;
}

void Chunk::initialize_enabled(std::uint32_t first, std::uint32_t rows) noexcept {
    for (auto id : archetype->enableableTypes_) {
        auto *bits = const_cast<std::uint64_t *>(bitmap(id));
        const auto last = (first + rows - 1) / 64;
        // Unused bits after the live range are don't-care.
        bits[first / 64] |= ~std::uint64_t{0} << (first % 64);
        for (auto word = first / 64 + 1; word <= last; ++word)
            bits[word] = ~std::uint64_t{0};
    }
}

void Chunk::transfer_enabled(const Chunk &source, std::uint32_t from, std::uint32_t to) noexcept {
    for (auto id : archetype->enableableTypes_) {
        const auto *bits = source.bitmap(id);
        const bool enabled = !bits || (bits[from / 64] & (std::uint64_t{1} << (from % 64)));
        auto &word = const_cast<std::uint64_t *>(bitmap(id))[to / 64];
        const auto bit = std::uint64_t{1} << (to % 64);
        word = enabled ? word | bit : word & ~bit;
    }
}

void Archetype::add_chunk(Chunk *chunk) noexcept {
    if (chunks_.empty() || firstPartialChunk_ > chunks_.size())
        firstPartialChunk_ = 0;
    chunk->indexInArchetype = static_cast<std::uint32_t>(chunks_.size());
    chunks_.push_back(chunk);
}

void Archetype::remove_chunk(Chunk *chunk) noexcept {
    const auto index = static_cast<std::size_t>(chunk->indexInArchetype);
    assert(index < chunks_.size() && chunks_[index] == chunk);
    if (index < firstPartialChunk_)
        firstPartialChunk_ = index;
    chunks_[index] = chunks_.back();
    chunks_.pop_back();
    if (index < chunks_.size())
        chunks_[index]->indexInArchetype = static_cast<std::uint32_t>(index);
    if (firstPartialChunk_ >= chunks_.size())
        firstPartialChunk_ = 0;
}

ChunkAllocator::ChunkAllocator() = default;
ChunkAllocator::~ChunkAllocator() = default;

Chunk *ChunkAllocator::allocate(Archetype &archetype) {
    Chunk *chunk = nullptr;
    if (!free_.empty()) {
        chunk = free_.back();
        free_.pop_back();
    } else {
        // 16 KiB blocks are kept alive for the allocator lifetime so chunk
        // pointers never move; the extra 64 bytes allow a 64-byte alignment.
        auto block = std::make_unique<std::uint8_t[]>(static_cast<std::size_t>(kChunkSize) + 64u);
        const auto address = reinterpret_cast<std::uintptr_t>(block.get());
        const auto aligned = (address + 63u) & ~static_cast<std::uintptr_t>(63u);
        chunk = reinterpret_cast<Chunk *>(aligned);
        blocks_.push_back(std::move(block));
    }
    ::new (chunk) Chunk{};
    chunk->storage_ = reinterpret_cast<std::uint8_t *>(chunk);
    chunk->archetype = &archetype;
    chunk->capacity = archetype.capacity();
    for (auto id : archetype.types_)
        ::new (chunk->bytes() + archetype.columns_[id].version) ColumnVersion{0};
    for (auto id : archetype.enableableTypes_) {
        const auto words = (chunk->capacity + 63u) / 64u;
        auto *bits = chunk->bytes() + archetype.columns_[id].bitmap;
        for (std::uint32_t i = 0; i < words; ++i)
            ::new (bits + i * sizeof(std::uint64_t)) std::uint64_t{0};
    }
    ++live_;
    return chunk;
}

void ChunkAllocator::deallocate(Chunk *chunk) noexcept {
    if (!chunk)
        return;
    for (const auto *info : chunk->archetype->sharedTypes_)
        info->destruct(chunk->bytes() + chunk->archetype->columns_[info->id].shared, 1);
    chunk->archetype = nullptr;
    chunk->count = 0;
    free_.push_back(chunk);
    --live_;
}

} // namespace shinkou::ecs
