#pragma once

#include "shinkou/jobs/JobSystem.h"
#include <algorithm>
#include <atomic>
#include <functional>

namespace shinkou::render::render_detail {
inline std::size_t default_concurrency() {
    static const auto count = std::min<std::size_t>(8, jobs::JobSystem::hardware_worker_count());
    return count;
}

// Standalone graph recorders and large CPU ray batches share one lazy pool.
inline jobs::JobSystem *default_pool() noexcept {
    try {
        static jobs::JobSystem pool(default_concurrency());
        return &pool;
    } catch (...) {
        return nullptr;
    }
}

template <typename Record>
void run_group(jobs::JobSystem *pool, std::size_t begin, std::size_t end, const Record &record,
               bool callerHelps = false) {
    if (end - begin == 1) {
        record(begin);
        return;
    }
    if (!pool)
        pool = default_pool();
    if (!pool) {
        for (auto i = begin; i < end; ++i)
            record(i);
        return;
    }

    // Submit helpers immediately, including for two-pass levels. The adaptive
    // parallel_for probe would always finish a pair serially. The submission
    // thread stays out of parallel recorders during normal dispatch.
    std::atomic<std::size_t> next{begin};
    const auto work = [&] {
        for (;;) {
            const auto index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= end)
                return;
            record(index);
        }
    };
    jobs::Counter done;
    try {
        pool->submit_batch(jobs::JobSystem::Function{std::cref(work)},
                           std::min(end - begin, pool->worker_count()), &done);
    } catch (...) {
        // submit_batch rolls back unqueued completions. Drain any published
        // tasks before completing the remaining range on the caller.
        pool->wait_for_workers(done);
        work();
        return;
    }
    // The ray batch can help with its own work, never unrelated graph recorders.
    if (callerHelps)
        work();
    pool->wait_for_workers(done);
}
} // namespace shinkou::render::render_detail
