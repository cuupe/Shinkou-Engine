#pragma once

#include "shinkou/platform/Memory.h"

#include <algorithm>
#include <cstddef>
#include <new>
#include <vector>
#if !defined(SHINKOU_PLATFORM_WINDOWS)
#include <sys/mman.h>
#endif

namespace shinkou::platform::detail {

inline bool valid_memory_flags(MemoryFlags flags) noexcept {
    constexpr auto available = MemoryFlags::LargePages | MemoryFlags::CommitOnReserve;
    return !(static_cast<std::uint32_t>(flags) & ~static_cast<std::uint32_t>(available));
}

inline bool valid_memory_protection(MemoryProtection protection) noexcept {
    return !(static_cast<std::uint32_t>(protection) &
             ~static_cast<std::uint32_t>(MemoryProtection::ReadWriteExecute));
}

#if !defined(SHINKOU_PLATFORM_WINDOWS)
inline int mmap_protection(MemoryProtection protection) noexcept {
    const auto flags = static_cast<std::uint32_t>(protection);
    int native = 0;
    if ((flags & static_cast<std::uint32_t>(MemoryProtection::Read)) != 0)
        native |= PROT_READ;
    if ((flags & static_cast<std::uint32_t>(MemoryProtection::Write)) != 0)
        native |= PROT_WRITE;
    if ((flags & static_cast<std::uint32_t>(MemoryProtection::Execute)) != 0)
        native |= PROT_EXEC;
    return native;
}
#endif

inline std::size_t round_up_to_page(std::size_t bytes, std::size_t page) noexcept {
    return align_up(bytes, page);
}

// Keep sparse half-open ranges so a repeated decommit never subtracts unrelated
// pages. The public size estimate still counts overlapping commit requests.
class CommittedRanges {
    struct Range {
        std::size_t start, end;
    };
    std::vector<Range> ranges_;
    std::size_t estimate_{};

  public:
    // Each operation adds at most one interval. Reserve before touching the OS
    // so neither inserting a new range nor splitting an old one can fail later.
    bool prepare() {
        if (ranges_.size() < ranges_.capacity())
            return true;
        if (ranges_.size() >= ranges_.max_size() / 2)
            return false;
        try {
            ranges_.reserve(ranges_.empty() ? 4 : ranges_.size() * 2);
        } catch (const std::bad_alloc &) {
            return false;
        }
        return true;
    }

    bool prepare_decommit(std::size_t start, std::size_t end) {
        // Releasing a whole region must still work under memory pressure.
        if (ranges_.size() < ranges_.capacity())
            return true;
        const auto found = std::upper_bound(ranges_.begin(), ranges_.end(), start,
                                            [](std::size_t x, Range r) { return x < r.end; });
        return found == ranges_.end() || found->start >= start || found->end <= end || prepare();
    }

    void commit(std::size_t start, std::size_t end, std::size_t capacity) noexcept {
        estimate_ += (std::min)(end - start, capacity - estimate_);
        auto first = std::lower_bound(ranges_.begin(), ranges_.end(), start,
                                      [](Range r, std::size_t x) { return r.end < x; });
        auto last = first;
        while (last != ranges_.end() && last->start <= end) {
            start = (std::min)(start, last->start);
            end = (std::max)(end, last->end);
            ++last;
        }
        if (first == last) {
            ranges_.insert(first, Range{start, end});
        } else {
            *first = {start, end};
            ranges_.erase(first + 1, last);
        }
    }

    void decommit(std::size_t start, std::size_t end) noexcept {
        auto first = std::upper_bound(ranges_.begin(), ranges_.end(), start,
                                      [](std::size_t x, Range r) { return x < r.end; });
        if (first == ranges_.end() || first->start >= end)
            return;
        if (first->start < start) {
            const auto oldEnd = first->end;
            first->end = start;
            estimate_ -= (std::min)(oldEnd, end) - start;
            ++first;
            if (oldEnd > end) {
                ranges_.insert(first, Range{end, oldEnd});
                return;
            }
        }
        auto last = first;
        while (last != ranges_.end() && last->end <= end) {
            estimate_ -= last->end - last->start;
            ++last;
        }
        if (last != ranges_.end() && last->start < end) {
            estimate_ -= end - last->start;
            last->start = end;
        }
        ranges_.erase(first, last);
        if (ranges_.empty())
            estimate_ = 0;
    }

    bool contains(std::size_t start, std::size_t end) const noexcept {
        const auto range = std::upper_bound(ranges_.begin(), ranges_.end(), start,
                                           [](std::size_t x, Range r) { return x < r.end; });
        return range != ranges_.end() && range->start <= start && range->end >= end;
    }

    std::size_t size() const noexcept { return estimate_; }
};

} // namespace shinkou::platform::detail
