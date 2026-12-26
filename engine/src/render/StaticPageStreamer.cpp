#include "shinkou/render/StaticPageStreamer.h"
#include <algorithm>
#include <stdexcept>
#include <unordered_map>

namespace shinkou::render {
struct StaticPageStreamer::Impl {
    using Page = std::shared_ptr<const StaticMeshPage>;
    struct Job {
        jobs::Counter done;
        Entity owner;
        Page proxy;
        std::array<double,3> origin;
        Page result;
        bool wanted{};
    };
    struct Resident {
        Page detail;
        std::uint64_t lastUse;
    };
    jobs::JobSystem &pool;
    Loader loader;
    StaticPageBudget budget;
    StaticPageStreamStats stats;
    std::vector<std::unique_ptr<Job>> pending;
    std::unordered_map<Entity,Resident,EntityHash> resident;
    std::unordered_map<Entity,std::uint64_t,EntityHash> retry;
    std::uint64_t worldId{}, frame{};

    Impl(jobs::JobSystem &jobs, Loader fn, StaticPageBudget settings)
        : pool(jobs), loader(std::move(fn)), budget(settings) {
        if (!loader || !budget.maxInFlight || !budget.maxPublishes || !budget.residentBytes)
            throw std::invalid_argument("static page loader and budgets must be nonzero");
        pending.reserve(budget.maxInFlight);
    }

    void evict(World &world, decltype(resident)::iterator it) {
        auto *c = world.ecs().try_get<StaticMeshPageComponent>(it->first);
        // A manual replacement always wins. A proxy removed by the owner
        // transfers the remaining geometry to the owner, preventing holes.
        if (c && c->proxy && c->detail == it->second.detail) {
            c->detail.reset();
            ++stats.evicted;
        }
        stats.residentBytes -= it->second.detail->memory_bytes();
        resident.erase(it);
    }

    bool reserve(World &world, std::size_t bytes) {
        if (bytes > budget.residentBytes)
            return false;
        // Evict unused pages before denying a visible page. Never churn
        // resident detail that is serving this frame's camera or shadows.
        while (stats.residentBytes > budget.residentBytes - bytes) {
            auto victim = resident.end();
            for (auto it = resident.begin(); it != resident.end(); ++it)
                if (it->second.lastUse != frame && (victim == resident.end() ||
                    it->second.lastUse < victim->second.lastUse ||
                    (it->second.lastUse == victim->second.lastUse && it->first.id < victim->first.id)))
                    victim = it;
            if (victim == resident.end()) return false;
            evict(world,victim);
        }
        return true;
    }

    void tick(World &world, const RenderScene &scene) {
        if (scene.world_id() != world.instance_id() || (worldId && worldId != world.instance_id()))
            throw std::invalid_argument("mismatched static page world");
        worldId = world.instance_id();
        ++frame;
        for (const auto id : scene.detail_pages()) {
            const auto it = resident.find(id);
            if (it != resident.end()) it->second.lastUse = frame;
        }
        for (auto it = resident.begin(); it != resident.end();) {
            auto *page = world.ecs().try_get<StaticMeshPageComponent>(it->first);
            if (!page || !page->proxy || page->detail != it->second.detail ||
                frame-it->second.lastUse > budget.holdFrames) {
                const auto old = it++;
                evict(world,old);
            } else ++it;
        }
        for (auto it = retry.begin(); it != retry.end();) {
            if (it->second <= frame) it = retry.erase(it);
            else ++it;
        }
        for (auto &job : pending) job->wanted = false;
        unsigned published = 0;
        for (const auto &request : scene.page_requests()) {
            auto *page = world.ecs().try_get<StaticMeshPageComponent>(request.page);
            if (!page || page->detail || !page->proxy || !page->visible || retry.count(request.page))
                continue;
            auto it = std::find_if(pending.begin(),pending.end(),[&](auto &job) {
                return job->owner == request.page;
            });
            if (it == pending.end()) {
                if (pending.size() >= budget.maxInFlight) continue;
                auto &job = pending.emplace_back(std::make_unique<Job>());
                job->owner = request.page;
                job->proxy = page->proxy;
                job->origin = page->origin;
                job->wanted = true;
                try {
                    pool.submit([this, task = job.get()] {
                        try { task->result = loader(task->owner); }
                        catch (...) { task->result.reset(); }
                    }, &job->done);
                } catch (...) {
                    pending.pop_back();
                    throw;
                }
                continue;
            }
            auto &job = **it;
            if (job.proxy != page->proxy || job.origin != page->origin) continue;
            job.wanted = true;
            if (job.done.remaining() || published == budget.maxPublishes) continue;
            if (!job.result || !reserve(world,job.result->memory_bytes())) {
                if (!job.result) ++stats.failures;
                else ++stats.discarded;
                retry[request.page] = frame + 1 + budget.retryFrames;
            } else {
                resident.emplace(job.owner,Resident{job.result,frame});
                stats.residentBytes += job.result->memory_bytes();
                page->detail = std::move(job.result);
                ++published;
                ++stats.published;
            }
            pending.erase(it);
        }
        for (auto it = pending.begin(); it != pending.end();) {
            if (!(*it)->wanted && !(*it)->done.remaining()) {
                it = pending.erase(it);
                ++stats.discarded;
            } else ++it;
        }
        stats.residentPages = resident.size();
        stats.inFlight = pending.size();
    }
};

StaticPageStreamer::StaticPageStreamer(jobs::JobSystem &jobs, Loader loader, StaticPageBudget budget)
    : impl_(std::make_unique<Impl>(jobs,std::move(loader),budget)) {}

StaticPageStreamer::~StaticPageStreamer() { wait(); }

void StaticPageStreamer::wait() {
    for (auto &job : impl_->pending) impl_->pool.wait_for_workers(job->done);
}

void StaticPageStreamer::update(World &world, const RenderScene &scene) {
    impl_->tick(world,scene);
}

const StaticPageStreamStats &StaticPageStreamer::stats() const noexcept { return impl_->stats; }

void StaticPageStreamer::clear(World &world) {
    if (impl_->worldId && impl_->worldId != world.instance_id())
        throw std::invalid_argument("cannot clear static pages from another world");
    wait();
    while (!impl_->resident.empty()) impl_->evict(world,impl_->resident.begin());
    impl_->pending.clear();
    impl_->retry.clear();
    impl_->stats.residentPages = impl_->stats.inFlight = 0;
    impl_->worldId = 0;
}
} // namespace shinkou::render
