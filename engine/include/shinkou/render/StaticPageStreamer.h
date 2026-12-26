#pragma once

#include "shinkou/render/StaticMeshPage.h"
#include "shinkou/jobs/JobSystem.h"
#include <functional>

namespace shinkou::render {

struct StaticPageBudget {
    std::size_t residentBytes{256u * 1024 * 1024};
    unsigned maxInFlight{4}, maxPublishes{2}, holdFrames{60}, retryFrames{120};
};

struct StaticPageStreamStats {
    std::size_t residentBytes{}, residentPages{}, inFlight{};
    std::uint64_t published{}, discarded{}, failures{}, evicted{};
};

// Loader runs without world or renderer access. It may read, decompress
// and build a CPU page using previously reserved entities and asset handles.
// The provider and the pool must outlive queued work. One owner per world.
class StaticPageStreamer final {
  public:
    using Loader = std::function<std::shared_ptr<const StaticMeshPage>(Entity)>;
    StaticPageStreamer(jobs::JobSystem &, Loader, StaticPageBudget = {});
    ~StaticPageStreamer();
    StaticPageStreamer(const StaticPageStreamer &) = delete;
    StaticPageStreamer &operator=(const StaticPageStreamer &) = delete;

    // World thread after extraction. Does not wait for work or mutate submitted draws.
    void update(World &, const RenderScene &);
    const StaticPageStreamStats &stats() const noexcept;
    void wait(); // Optional explicit drain. Publication still requires update().
    void clear(World &); // Drain and detach only pages still owned by this streamer.

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace shinkou::render
