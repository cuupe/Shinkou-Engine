#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace shinkou::render {

// The owning frame slot must pass its fence before take() or clear(). Only
// fully initialized, read-only structured inputs can reuse a larger allocation.
// Keep the map node intact so hundreds of small draws don't each allocate and
// move a full native resource record twice per frame.
template <class Records> class TransientStreamPool {
    using Node = typename Records::node_type;
    struct Entry {
        std::size_t capacity{};
        Node node;
    };
    std::vector<Entry> entries_;
    std::size_t bytes_{};

  public:
    // A batch of 65,536 current/previous transforms plus flags uses 9 MiB.
    static constexpr std::size_t maxStreamBytes = 9u << 20;

    bool park(Records &records, typename Records::iterator it, std::size_t capacity,
              std::size_t budget) {
        if (entries_.size() >= 512 || bytes_ + capacity > budget)
            return false;
        entries_.emplace_back();
        auto &entry = entries_.back();
        entry.capacity = capacity;
        entry.node = records.extract(it);
        bytes_ += capacity;
        return true;
    }

    Node take(std::size_t capacity) {
        // Graph retirement reverses creation order. The previous draw is
        // usually the first candidate, even for a long chain of tiny batches.
        auto best = entries_.end();
        const auto upper = capacity + std::max<std::size_t>(4096, capacity / 4);
        for (auto it = entries_.end(); it != entries_.begin();) {
            --it;
            if (it->capacity < capacity || it->capacity > upper)
                continue;
            if (best == entries_.end() || it->capacity < best->capacity)
                best = it;
            if (it->capacity == capacity)
                break;
        }
        if (best == entries_.end())
            return {};
        bytes_ -= best->capacity;
        Node node = std::move(best->node);
        if (best != entries_.end() - 1)
            *best = std::move(entries_.back());
        entries_.pop_back();
        return node;
    }

    template <class Release> void clear(Release release) {
        for (auto &entry : entries_)
            release(entry.node.mapped());
        entries_.clear();
        bytes_ = 0;
    }
};

} // namespace shinkou::render
