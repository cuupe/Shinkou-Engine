#pragma once

#include "shinkou/ecs/Chunk.h"

#include <algorithm>
#include <cstdint>
#include <tuple>
#include <utility>
#include <vector>

namespace shinkou::ecs {

class EntityStore;

// Filters are per traversal. Two systems sharing a cached Query can use
// independent checkpoints without mutating the cached chunk list.
template <class... Ts> auto changed(ChangeVersion since) {
    static_assert(sizeof...(Ts) != 0);
    return [since](const Chunk &chunk) {
        return ((chunk.change_version(type_id<Ts>()) > since) || ...);
    };
}

template <class T> auto with_shared(T value) {
    static_assert(is_shared_v<T>);
    return [value = std::move(value)](const Chunk &chunk) {
        const auto *part = chunk.shared<T>();
        return part && *part == value;
    };
}

// Cached archetype match for a component signature.
//
// The chunk list is rebuilt only when the store's structure version changes
// (archetype created, chunk allocated or released).  Between structural changes
// iterating a query costs one pointer bump per chunk and one linear scan per
// matching array, with no per-entity indirection and no hashing.
class Query {
  public:
    Query(const EntityStore &store, std::vector<TypeId> all, std::vector<TypeId> none = {});

    const std::vector<TypeId> &all() const noexcept {
        return all_;
    }
    const std::vector<TypeId> &none() const noexcept {
        return none_;
    }

    // Allocation-free signature check used by the query cache.  `all` must be
    // sorted ascending, exactly like the stored signature.
    bool signature_matches(const TypeId *all, std::size_t count) const noexcept {
        if (all_.size() != count || !none_.empty())
            return false;
        if (count == 0u)
            return true;
        return std::equal(all_.begin(), all_.end(), all);
    }

    // Physical candidates for scheduling. Use visit() to apply live bitmaps.
    const std::vector<Chunk *> &chunks();
    std::size_t entity_count();

    // fn(Entity, T&...) for every matching entity.
    template <class... Ts, class Fn> void each(Fn &&fn) {
        each<Ts...>([](const Chunk &) { return true; }, fn);
    }
    template <class... Ts, class Filter, class Fn> void each(Filter &&filter, Fn &&fn) {
        each_chunk<>(filter, [&](Chunk &chunk) {
            each_impl<Ts...>(chunk, fn, std::index_sequence_for<Ts...>{});
        });
    }
    template <class... Ts, class Fn> void each_changed(ChangeVersion since, Fn &&fn) {
        each<Ts...>(changed<Ts...>(since), fn);
    }

    // One callback per contiguous matching range. Unmasked queries keep the
    // original physical Chunk& fast path. Do not retain a slice after return.
    template <class... Ts, class Fn> void each_chunk(Fn &&fn) {
        each_chunk<Ts...>([](const Chunk &) { return true; }, fn);
    }
    template <class... Ts, class Filter, class Fn> void each_chunk(Filter &&filter, Fn &&fn) {
        for (Chunk *chunk : chunks()) {
            if (filter(std::as_const(*chunk)))
                visit(*chunk, [&](Chunk &range) { fn(range, range.data<Ts>()...); });
        }
    }

    template <class Fn> void visit(Chunk &chunk, Fn &&fn) const {
        if (enabled_.empty() && disabled_.empty()) {
            if (chunk.count)
                fn(chunk);
            return;
        }
        // Wrap by reference so const functors and plain functions also work
        // with the non-owning type-erased callback.
        auto invoke = [&fn](Chunk &range) { fn(range); };
        visit_enabled(chunk, &invoke, [](void *context, Chunk &range) {
            (*static_cast<decltype(invoke) *>(context))(range);
        });
    }

  private:
    void visit_enabled(Chunk &chunk, void *context, void (*fn)(void *, Chunk &)) const;
    template <class T> static ComponentAccess<T> *pointer(Chunk &chunk) {
        if constexpr (is_shared_v<T>)
            return chunk.shared<T>();
        else if constexpr (std::is_empty_v<T>)
            return &detail::tag_instance<T>();
        else
            return chunk.data<T>();
    }

    template <class T> static T &element(T *values, std::uint32_t index) {
        if constexpr (is_shared_v<T> || std::is_empty_v<T>)
            return *values;
        else
            return values[index];
    }
    template <class... Ts, class Fn, std::size_t... Is>
    static void each_impl(Chunk &chunk, Fn &fn, std::index_sequence<Is...>) {
        auto pointers = std::make_tuple(pointer<Ts>(chunk)...);
        const Entity *entities = chunk.entities();
        const auto count = chunk.count;
        for (std::uint32_t index = 0; index < count; ++index)
            fn(entities[index], element(std::get<Is>(pointers), index)...);
    }

    bool matches(const Archetype &archetype) const noexcept;

    const EntityStore *store_{nullptr};
    std::vector<TypeId> all_;
    std::vector<TypeId> none_;
    std::vector<TypeId> enabled_;
    std::vector<TypeId> disabled_;
    // Archetypes never change their signatures or disappear. Match only newly
    // appended archetypes; unrelated chunk churn must not rescan old signatures.
    std::vector<const Archetype *> matchedArchetypes_;
    std::size_t scannedArchetypes_{0};
    std::vector<Chunk *> chunkList_;
    std::uint64_t cachedStructureVersion_{0};
    bool valid_{false};
};

} // namespace shinkou::ecs
