#include "shinkou/render/StaticMeshPage.h"
#include "SceneFrustum.h"
#include "RenderWorkerPool.h"
#include "StaticCasterStream.h"
#include "shinkou/render/HiZOcclusion.h"
#include <atomic>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace shinkou::render {
// One bounded spare per scene family. A graph, atlas snapshot or copied
// scene may outlive extraction, so recycle only on the final shared release.
struct detail::StaticCasterPool {
    using Stream = detail::StaticCasterStream;
    std::atomic<Stream *> spare{nullptr};
    ~StaticCasterPool() { delete spare.load(); }
    static std::shared_ptr<Stream> acquire(const std::shared_ptr<StaticCasterPool> &pool) {
        auto stream = std::shared_ptr<Stream>(new Stream, [pool](Stream *old) noexcept {
            if (old->translations.capacity() > 1024 * 1024 || old->runs.capacity() > 65536 ||
                old->draws.capacity() || old->materials.capacity() || old->bounds.capacity())
                delete old;
            else
                delete pool->spare.exchange(old);
        });
        // Never reuse a once_flag. Only the two unpublished arrays move.
        if (std::unique_ptr<Stream> old{pool->spare.exchange(nullptr)}) {
            old->translations.swap(stream->translations);
            old->runs.swap(stream->runs);
            // extract_pages overwrites the live prefix before publishing it.
        }
        return stream;
    }
};

struct RenderScene::EligibilityCache {
    // Prototype validation is invariant during one extraction, even across
    // different pages. Compare the complete ray_eligible key on collisions.
    struct Entry { const MeshRendererComponent *mesh{}; bool accepted{}; };
    std::array<Entry, 64> entries{};
};

namespace {
using math::Vec3;
struct Box {
    Vec3 lo, hi;
    void include(Box b) noexcept {
        lo = {std::min(lo.x,b.lo.x),std::min(lo.y,b.lo.y),std::min(lo.z,b.lo.z)};
        hi = {std::max(hi.x,b.hi.x),std::max(hi.y,b.hi.y),std::max(hi.z,b.hi.z)};
    }
    Vec3 center() const noexcept { return lo * .5f + hi * .5f; }
};

Box bounds(const StaticMeshInstance &instance) {
    const auto &m = instance.transform;
    const auto &mesh = instance.mesh;
    const float r = mesh.boundsRadius;
    if (!instance.entity || !mesh.vertexBuffer || !mesh.indexBuffer || !mesh.material ||
        !mesh.indexCount || mesh.vertexBuffer.kind != ResourceKind::Buffer ||
        mesh.indexBuffer.kind != ResourceKind::Buffer || mesh.material.kind != ResourceKind::Material ||
        !(r > 0) || !std::isfinite(r) || !math::IsAffine(m, 0))
        throw std::invalid_argument("invalid static mesh instance");
    const auto c = mesh.boundsCenter;
    // Project the affine sphere on the three box axes. Include float
    // cancellation in the model transform, even for off-center meshes.
    float lo[3], hi[3];
    for (int i = 0; i != 3; ++i) {
        const double x = m(i,0), y = m(i,1), z = m(i,2), t = m(i,3);
        const double center = x*c.x + y*c.y + z*c.z + t;
        const double extent = r * std::sqrt(x*x + y*y + z*z);
        const double pad = 16 * std::numeric_limits<float>::epsilon() *
            (std::abs(x*c.x) + std::abs(y*c.y) + std::abs(z*c.z) + std::abs(t) + extent);
        const auto a = center - extent - pad, b = center + extent + pad;
        if (!(a >= -std::numeric_limits<float>::max() && b <= std::numeric_limits<float>::max()))
            throw std::invalid_argument("non-finite or overflowing static mesh bounds");
        lo[i] = float(a);
        hi[i] = float(b);
    }
    return {{lo[0],lo[1],lo[2]}, {hi[0],hi[1],hi[2]}};
}

// Spread each 10-bit centroid coordinate over every third bit.
unsigned spread(unsigned x) noexcept {
    x = (x | (x << 16)) & 0x030000ffu;
    x = (x | (x <<  8)) & 0x0300f00fu;
    x = (x | (x <<  4)) & 0x030c30c3u;
    return (x | (x << 2)) & 0x09249249u;
}

unsigned morton(Vec3 center, Box span) noexcept {
    const auto code = [](double p, double lo, double hi) {
        if (!(hi > lo)) return 0u;
        return spread(unsigned(std::clamp((p-lo)*1024/(hi-lo), 0., 1023.)));
    };
    return code(center.x,span.lo.x,span.hi.x) |
          (code(center.y,span.lo.y,span.hi.y)<<1) |
          (code(center.z,span.lo.z,span.hi.z)<<2);
}

constexpr unsigned leafSize = 8;
constexpr std::uint8_t outside = 0x80, allPlanes = 0x3f;

// Children inherit only the planes that intersect the parent. Zero means
// wholly inside. NaNs and large cancellation must never reject a subtree.
std::uint8_t clip(const detail::ViewFrustum &frustum, Box local, Vec3 delta,
                  std::uint8_t planes) noexcept {
    if (!planes || planes == outside) return planes;
    const auto lo = local.lo + delta, hi = local.hi + delta;
    auto magnitude = [](float a, float b, float d) {
        return std::max(std::abs(a), std::abs(b)) + std::abs(d);
    };
    const math::Vec4 scale{magnitude(local.lo.x,local.hi.x,delta.x),
                           magnitude(local.lo.y,local.hi.y,delta.y),
                           magnitude(local.lo.z,local.hi.z,delta.z), 1.f};
    const float tolerance = 4 * math::Dot(frustum.roundoff,scale);
    if (!std::isfinite(tolerance)) return planes;
    for (unsigned i = 0; i != 6; ++i) {
        if (!(planes & (1u << i))) continue;
        const auto &p = frustum.planes[i];
        const auto ax=p.x*lo.x, bx=p.x*hi.x, ay=p.y*lo.y, by=p.y*hi.y, az=p.z*lo.z, bz=p.z*hi.z;
        const float high = std::max(ax,bx) + std::max(ay,by) + std::max(az,bz) + p.w;
        if (high < -tolerance) return outside;
        const float low = std::min(ax,bx) + std::min(ay,by) + std::min(az,bz) + p.w;
        if (low > tolerance) planes &= ~(1u<<i);
    }
    return planes;
}

// For a visible point |clip.x/w| and |clip.y/w| <= 1. Bound the change
// after perspective divide by (|rowXY| + |rowW|) * error / minimum W.
// Crossing the eye plane requires full detail. Works for orthographic views.
float pixel_error(Box box, Vec3 offset, const math::Mat4 &vp, unsigned width, unsigned height,
                  float error) noexcept {
    const auto infinity = std::numeric_limits<float>::infinity();
    if (!width || !height || !(error > 0) || !std::isfinite(error)) return infinity;
    const auto lo = box.lo + offset, hi = box.hi + offset;
    const auto norm = [&](int row) {
        const double x=vp(row,0), y=vp(row,1), z=vp(row,2);
        return std::sqrt(x*x+y*y+z*z);
    };
    const auto w = norm(3);
    const double minW = double(vp(3,3)) + double(vp(3,0))*(vp(3,0)<0 ? hi.x : lo.x) +
        double(vp(3,1))*(vp(3,1)<0 ? hi.y : lo.y) + double(vp(3,2))*(vp(3,2)<0 ? hi.z : lo.z) - w*error;
    if (!(minW > 0)) return infinity;
    const auto factor = std::max((norm(0)+w)*width, (norm(1)+w)*height);
    const double pixels = .5 * error * factor / minW;
    return pixels <= std::numeric_limits<float>::max() ? float(pixels) : infinity;
}
} // namespace

std::shared_ptr<const StaticMeshPage> StaticMeshPage::build(std::vector<StaticMeshInstance> instances) {
    if (instances.empty() || instances.size() > UINT32_MAX/2)
        throw std::invalid_argument("invalid static page size");
    auto page = std::shared_ptr<StaticMeshPage>(new StaticMeshPage);
    const unsigned n = unsigned(instances.size());
    std::vector<Box> boxes;
    boxes.reserve(n);
    for (const auto &instance : instances)
        boxes.push_back(bounds(instance));
    Box span{boxes.front().center(),boxes.front().center()};
    for (const auto &box : boxes) span.include({box.center(),box.center()});
    std::vector<std::uint64_t> keys(n);
    for (unsigned i = 0; i != n; ++i)
        keys[i] = (std::uint64_t(morton(boxes[i].center(),span)) << 32) | i;
    std::sort(keys.begin(),keys.end());
    // Translation-only scenery needs no 4x4 matrix per placement. Keep exact
    // affine bases (including shear) and share adjacent repeated prototypes.
    const auto equivalent = [](const MeshRendererComponent &a, const MeshRendererComponent &b) {
        return a.vertexBuffer.id == b.vertexBuffer.id && a.indexBuffer.id == b.indexBuffer.id &&
               a.material.id == b.material.id && a.indexCount == b.indexCount &&
               a.firstIndex == b.firstIndex && a.vertexOffset == b.vertexOffset &&
               a.visible == b.visible && a.gpuDriven == b.gpuDriven &&
               a.boundsCenter.x == b.boundsCenter.x && a.boundsCenter.y == b.boundsCenter.y &&
               a.boundsCenter.z == b.boundsCenter.z && a.boundsRadius == b.boundsRadius;
    };
    constexpr Basis identity{1,0,0, 0,1,0, 0,0,1};
    auto &meshes = page->meshes_;
    auto &bases = page->bases_;
    page->instances_.reserve(n);
    for (const auto &source : instances) {
        if (meshes.empty() || !equivalent(source.mesh,meshes.back()))
            meshes.push_back(source.mesh);
        const auto &m = source.transform.m;
        const Basis basis{m[0],m[1],m[2],m[4],m[5],m[6],m[8],m[9],m[10]};
        unsigned b = UINT32_MAX;
        if (basis != identity) {
            if (bases.empty() || bases.back() != basis) bases.push_back(basis);
            b = unsigned(bases.size()-1);
        }
        page->instances_.push_back({source.entity, {m[12],m[13],m[14]},
                                    unsigned(meshes.size()-1), b});
    }
    meshes.shrink_to_fit();
    bases.shrink_to_fit();
    auto &nodes = page->nodes_;
    auto &order = page->order_;
    order.resize(n);
    for (unsigned i = 0; i != n; ++i) order[i] = std::uint32_t(keys[i]);
    nodes.reserve(1 + 3 * (n / leafSize));
    nodes.resize(1);
    const auto build_range = [&](auto &self, unsigned index, unsigned first, unsigned end) -> Box {
        if (end-first <= leafSize) {
            auto box = boxes[order[first]];
            for (unsigned i = first+1; i < end; ++i) box.include(boxes[order[i]]);
            nodes[index] = {box.lo,box.hi,first,end-first};
            return box;
        }
        // Split at the highest differing Morton bit. Coincident centroids
        // use a balanced index split, keeping recursion bounded.
        unsigned mid = first + (end-first)/2;
        const auto diff = (keys[first] ^ keys[end-1]) >> 32;
        if (diff) {
            std::uint64_t bit = std::uint64_t(1) << 61;
            while (!((keys[first] ^ keys[end-1]) & bit)) bit >>= 1;
            const auto split = (keys[first] & ~(bit-1)) | bit;
            mid = unsigned(std::lower_bound(keys.begin()+first,keys.begin()+end,split) - keys.begin());
        }
        const unsigned child = unsigned(nodes.size());
        nodes.resize(child+2);
        auto box = self(self,child,first,mid);
        box.include(self(self,child+1,mid,end));
        nodes[index] = {box.lo,box.hi,child,0};
        return box;
    };
    build_range(build_range,0,0,n);
    nodes.shrink_to_fit();
    return page;
}

std::size_t StaticMeshPage::memory_bytes() const noexcept {
    return sizeof(*this) + instances_.capacity()*sizeof(Instance) +
        meshes_.capacity()*sizeof(MeshRendererComponent) + bases_.capacity()*sizeof(Basis) +
        order_.capacity()*sizeof(std::uint32_t) + nodes_.capacity()*sizeof(Node);
}

math::Mat4 StaticMeshPage::model(const Instance &source, Vec3 delta) const noexcept {
    auto matrix = math::Translation(source.translation + delta);
    if (source.basis != UINT32_MAX) {
        const auto &b = bases_[source.basis];
        for (unsigned i = 0; i < 3; ++i)
            std::copy_n(b.data() + 3 * i, 3, &matrix.m[4 * i]);
    }
    return matrix;
}

bool RenderScene::extract_ray_page(const World &world, const Renderer &renderer,
                                   const std::shared_ptr<const StaticMeshPage> &page,
                                   Vec3 offset, std::size_t pageIndex, EligibilityCache &cache) {
    if (pageIndex == rayPages_.size()) rayPages_.emplace_back();
    auto &range = rayPages_[pageIndex];
    const auto lifetime = world.ecs().entity_lifetime_version();
    bool reusable = range.first == rayWrite_ && range.page.lock() == page &&
                    offset.x == range.offset.x && offset.y == range.offset.y &&
                    offset.z == range.offset.z;
    // A handle can be retired independently of the immutable page. Recheck
    // just its compressed prototypes, not every placement or upload payload.
    range.eligible.resize(page->meshes_.size());
    for (std::size_t i = 0; i < page->meshes_.size(); ++i) {
        const auto &mesh = page->meshes_[i];
        auto &entry = cache.entries[mesh.material.id % cache.entries.size()];
        const auto *old = entry.mesh;
        if (!old || old->material.id != mesh.material.id || old->visible != mesh.visible ||
            old->material.kind != mesh.material.kind || old->vertexBuffer.kind != mesh.vertexBuffer.kind ||
            old->indexBuffer.kind != mesh.indexBuffer.kind ||
            old->vertexBuffer.id != mesh.vertexBuffer.id || old->indexBuffer.id != mesh.indexBuffer.id ||
            old->indexCount != mesh.indexCount || old->firstIndex != mesh.firstIndex)
            entry = {&mesh, ray_eligible(renderer, mesh)};
        const auto accepted = entry.accepted;
        if (range.eligible[i] != accepted) reusable = false;
        range.eligible[i] = accepted;
    }
    if (reusable && range.lifetime != lifetime) {
        // Unrelated spawns must not force the whole world to be materialized.
        // Revisit partial pages so formerly invalid reserved IDs can become live.
        reusable = range.allAlive && std::all_of(page->instances_.begin(), page->instances_.end(),
            [&](const auto &instance) { return world.ecs().valid(instance.entity); });
    }
    range.lifetime = lifetime;
    if (reusable) {
        rayWrite_ += range.count;
        return true;
    }
    range.page = page;
    range.offset = offset;
    range.first = rayWrite_;
    range.allAlive = true;
    const bool append = rayWrite_ == shadowMeshes_.size();
    for (const auto &instance : page->instances_) {
        if (!range.eligible[instance.mesh]) continue;
        if (!world.ecs().valid(instance.entity)) {
            range.allAlive = false;
            continue;
        }
        const auto &mesh = page->meshes_[instance.mesh];
        MeshDraw draw{mesh.vertexBuffer, mesh.indexBuffer, mesh.indexCount, page->model(instance, offset),
                      mesh.firstIndex, mesh.vertexOffset};
        if (append) {
            shadowMeshes_.push_back(std::move(draw));
            shadowMaterials_.push_back(mesh.material);
        } else {
            append_ray(std::move(draw), mesh.material);
        }
    }
    if (append) {
        rayChanged_ |= rayWrite_ != shadowMeshes_.size();
        rayWrite_ = shadowMeshes_.size();
    }
    range.count = rayWrite_ - range.first;
    return false;
}

void RenderScene::extract_pages(const World &world, const Renderer &renderer, const RasterExtraction *raster) {
    using detail::ViewFrustum;
    detailedPages_.clear();
    const bool cull = view_.has_camera() && view_.projection.farPlane > 0;
    HiZOcclusion pyramid;
    const bool useHiZ = raster && raster->occluders && pyramid.build(view_,*raster->occluders);
    std::array<ViewFrustum,MaxShadowTiles+1> volumes;
    volumes[0] = ViewFrustum(view_.viewProjection);
    for (const auto &cascade : rasterCascades_)
        volumes[1 + cascade.index] = ViewFrustum(cascade.viewProjection);
    const auto count = 1 + rasterCascades_.size();
    auto *rays = raster ? raster->rayScene : nullptr;
    std::size_t rayPageCount = 0;
    EligibilityCache eligibility;
    using Masks = std::array<std::uint8_t,MaxShadowTiles+1>;
    constexpr unsigned cameraBit = 1u << MaxShadowTiles;
    // A resident opaque page with one ray draw per placement already owns
    // the exact, origin-adjusted model matrices in authored order. Carry
    // offsets (never pointers into the growing ray vectors) to the next flush.
    struct PageWork {
        const StaticMeshPage *page;
        Vec3 delta;
        Masks planes;
        std::size_t first, scratch;
        unsigned uniformMask, nodes{}, leaves{}, candidates{}, visible{}, casters{};
        unsigned runCount{};
        std::size_t firstRun{}, firstCaster{};
        std::size_t prototypeBase{}, firstVisible{};
    };
    std::vector<PageWork> pending;
    std::vector<unsigned> visiblePerPrototype;
    std::vector<std::size_t> templateSlots;
    constexpr std::size_t maxPlacements = 1024 * 1024;
    // Reuse constructed MeshDraw records, including their vector headers.
    // Recycled slots outside the live range are never materialized.
    std::size_t liveRuns = 0;
    std::size_t placements = 0, scratch = 0;
    // A mixed scene must expose a single, stable sequence. Convert a compact
    // prefix before the first ordinary append. Its masks are already in order.
    const auto expandPrefix = [&] {
        if (!staticCasters_) return;
        staticCasters_->translations.resize(shadowMasks_.size());
        staticCasters_->runs.resize(liveRuns);
        liveRuns = 0;
        staticCasters_->materialize();
        shadowMeshes_ = std::move(staticCasters_->draws);
        shadowMaterials_ = std::move(staticCasters_->materials);
        shadowBounds_ = std::move(staticCasters_->bounds);
        staticCasters_.reset();
    };
    // A moving rigid prefix must not force a full matrix expansion of
    // hundreds of thousands of page casters. Keep exact draw order, masks
    // and descriptions, converting only provably translational matrices.
    bool testedPrefix = false;
    const auto compactPrefix = [&] {
        if (testedPrefix || shadowMeshes_.empty() || deformedShadows_) return;
        testedPrefix = true;
        const auto identity = math::Mat4::Identity();
        if (shadowMeshes_.size() > UINT32_MAX || shadowMasks_.size() != shadowMeshes_.size())
            return;
        for (std::size_t i = 0; i < shadowMeshes_.size(); ++i) {
            const auto &draw = shadowMeshes_[i];
            const auto *m = draw.transform.m;
            if (shadowMasks_[i] == ShadowMaskAll || m[15] != 1.f ||
                std::memcmp(m, identity.m, sizeof(float) * 12) ||
                !std::isfinite(m[12]) || !std::isfinite(m[13]) || !std::isfinite(m[14]))
                return;
        }
        if (!casterPool_) casterPool_ = std::make_shared<detail::StaticCasterPool>();
        auto stream = detail::StaticCasterPool::acquire(casterPool_);
        // Keep a recycled static tail live. Shrinking here would zero-fill
        // the entire tail again immediately before the parallel overwrite.
        if (stream->translations.size() < shadowMeshes_.size())
            stream->translations.resize(shadowMeshes_.size());
        auto &runs = stream->runs;
        for (std::size_t i = 0; i < shadowMeshes_.size(); ++i) {
            const auto &draw = shadowMeshes_[i];
            const auto *m = draw.transform.m;
            stream->translations[i] = {m[12], m[13], m[14], 1.f};
            const auto &surface = shadowMaterials_[i];
            const auto mask = shadowMasks_[i];
            const auto *last = liveRuns ? &runs[liveRuns - 1] : nullptr;
            if (!last || last->surface.id != surface.id || last->views != mask ||
                last->draw.vertexBuffer.id != draw.vertexBuffer.id ||
                last->draw.indexBuffer.id != draw.indexBuffer.id ||
                last->draw.firstIndex != draw.firstIndex || last->draw.indexCount != draw.indexCount ||
                last->draw.vertexOffset != draw.vertexOffset) {
                if (runs.size() == liveRuns) runs.emplace_back();
                runs[liveRuns++] = {draw, surface, mask, std::uint32_t(i), 0};
            }
            ++runs[liveRuns - 1].count;
        }
        staticCasters_ = std::move(stream);
        shadowMeshes_.clear();
        shadowMaterials_.clear();
        shadowBounds_.clear();
    };
    const auto flush = [&] {
        if (pending.empty()) return;
        if (raster->compactCasters && placements >= 32768) compactPrefix();
        pageScratch_.clear();
        pageScratch_.resize(scratch);
        const bool mayCompact = raster->compactCasters && shadowMeshes_.empty() &&
                                (staticCasters_ || placements >= 32768);
        std::size_t prototypes = 0;
        if (mayCompact) {
            for (auto &work : pending) {
                work.prototypeBase = prototypes;
                prototypes += work.page->meshes_.size();
            }
            visiblePerPrototype.assign(prototypes, 0);
        }
        const auto classifyPage = [&](std::size_t job) noexcept {
            auto &work = pending[job];
            const auto &page = *work.page;
            if (work.uniformMask) {
                work.nodes = 1;
                work.candidates = unsigned(page.size());
                if (work.uniformMask & cameraBit) {
                    work.visible = work.candidates;
                    if (mayCompact) {
                        if (page.meshes_.size() == 1) visiblePerPrototype[work.prototypeBase] = work.visible;
                        else for (const auto &source : page.instances_)
                            ++visiblePerPrototype[work.prototypeBase + source.mesh];
                    }
                }
                if (work.uniformMask & ShadowMaskAll) {
                    work.casters = work.candidates;
                    work.runCount = unsigned(page.meshes_.size());
                }
                return;
            }
            // Only descend with unresolved frusta. A small page intersecting
            // one sun cascade doesn't need to revisit every distant light.
            std::uint8_t active[MaxShadowTiles+1];
            unsigned activeCount = 0, full = 0;
            const auto viewBit = [](unsigned k) { return k ? 1u << (k - 1) : cameraBit; };
            for (unsigned k = 0; k < count; ++k) {
                if (!work.planes[k]) full |= viewBit(k);
                else if (work.planes[k] != outside) active[activeCount++] = std::uint8_t(k);
            }
            const auto visitNode = [&](auto &self, unsigned index, Masks mask, unsigned inside,
                                       const std::uint8_t *views, unsigned length) -> void {
                const auto &node = page.nodes_[index];
                ++work.nodes;
                std::uint8_t remaining[MaxShadowTiles+1];
                unsigned partial = 0;
                for (unsigned n = 0; n < length; ++n) {
                    const auto k = views[n];
                    if (index)
                        mask[k] = clip(volumes[k], {node.lo, node.hi}, work.delta, mask[k]);
                    if (!mask[k]) inside |= viewBit(k);
                    else if (mask[k] != outside) remaining[partial++] = k;
                }
                if (!inside && !partial) return;
                if (!node.count) {
                    self(self, node.first, mask, inside, remaining, partial);
                    self(self, node.first + 1, mask, inside, remaining, partial);
                    return;
                }
                work.leaves += node.count;
                for (unsigned i = node.first; i < node.first + node.count; ++i) {
                    const auto slot = page.order_[i];
                    unsigned flags = inside;
                    if (partial) {
                        const auto &source = page.instances_[slot];
                        const auto &mesh = page.meshes_[source.mesh];
                        // Keep the large ray array out of the cache for rigid
                        // translated pages. The same translation expression is
                        // used when publishing both rays and visible items.
                        const auto translated = source.basis == UINT32_MAX;
                        const auto model = translated ? math::Translation(source.translation + work.delta)
                            : rays->shadowMeshes_[work.first + slot].transform;
                        for (unsigned n = 0; n < partial; ++n) {
                            const auto k = remaining[n];
                            if (volumes[k].intersects(model, mesh.boundsCenter, mesh.boundsRadius))
                                flags |= viewBit(k);
                        }
                    }
                    if (!flags) continue;
                    ++work.candidates;
                    work.visible += bool(flags & cameraBit);
                    work.casters += bool(flags & ShadowMaskAll);
                    pageScratch_[work.scratch + slot] = flags;
                }
            };
            visitNode(visitNode, 0, work.planes, full, active, activeCount);
            if (mayCompact && work.candidates) {
                unsigned lastMask = 0, lastMesh = UINT32_MAX;
                for (std::size_t i = 0; i < page.size(); ++i) {
                    const auto mask = unsigned(pageScratch_[work.scratch + i]);
                    if (mask & cameraBit)
                        ++visiblePerPrototype[work.prototypeBase + page.instances_[i].mesh];
                    const auto flags = mask & ShadowMaskAll;
                    if (!flags) continue;
                    const auto mesh = page.instances_[i].mesh;
                    work.runCount += flags != lastMask || mesh != lastMesh;
                    lastMask = flags;
                    lastMesh = mesh;
                }
            }
        };
        auto *pool = (scratch >= 16384 || mayCompact) && pending.size() > 1
                     ? render_detail::default_pool() : nullptr;
        if (pool && !pool->is_worker_thread())
            render_detail::run_group(pool, 0, pending.size(), classifyPage, true);
        else
            for (std::size_t i = 0; i < pending.size(); ++i) classifyPage(i);

        // Publish deterministically. Only the caller mutates resource snapshots,
        // and every homogeneous shadow interval copies the original ray range.
        std::size_t visible = 0, casters = 0;
        std::size_t totalRuns = liveRuns;
        for (auto &work : pending) {
            work.firstCaster = shadowMasks_.size() + casters;
            work.firstVisible = stats_.visibleMeshes + visible;
            work.firstRun = totalRuns;
            totalRuns += work.runCount;
            visible += work.visible;
            casters += work.casters;
            stats_.staticNodes += work.nodes;
            stats_.staticLeafTests += work.leaves;
            stats_.staticCandidates += work.candidates;
        }
        stats_.culledMeshes += placements - visible;
        const auto reserve = [](auto &items, std::size_t extra) {
            const auto needed = items.size() + extra;
            if (needed > items.capacity())
                items.reserve(std::max(needed, items.capacity() + items.capacity() / 2));
        };
        const auto neededMeshes = stats_.visibleMeshes + visible;
        if (neededMeshes > meshes_.size()) reserve(meshes_, neededMeshes - meshes_.size());
        reserve(shadowMasks_, casters);
        const bool compact = mayCompact &&
            (staticCasters_ || casters >= 32768) &&
            shadowMasks_.size() <= UINT32_MAX - casters &&
            std::all_of(pending.begin(), pending.end(), [](const auto &work) {
                return !work.casters || work.page->bases_.empty();
            });
        const bool packVisible = compact && visible >= 4096 && prototypes < visible;
        if (compact) {
            if (!casterPool_) casterPool_ = std::make_shared<detail::StaticCasterPool>();
            if (!staticCasters_) staticCasters_ = detail::StaticCasterPool::acquire(casterPool_);
            auto &translations = staticCasters_->translations;
            auto &runs = staticCasters_->runs;
            shadowMasks_.resize(shadowMasks_.size() + casters);
            if (translations.capacity() < shadowMasks_.size())
                translations.reserve(std::max(shadowMasks_.size(),
                    std::min(maxPlacements, translations.capacity() * 3 / 2)));
            if (translations.size() < shadowMasks_.size()) translations.resize(shadowMasks_.size());
            if (runs.size() < totalRuns) {
                if (runs.capacity() < totalRuns && totalRuns <= 65536)
                    runs.reserve(std::min<std::size_t>(65536, totalRuns + totalRuns / 4));
                runs.resize(totalRuns);
            }
            liveRuns = totalRuns;
            if (packVisible) {
                // Prototype IDs increase in authored order. Capture each
                // visible prototype once on the caller, in a dense prefix
                // so snapshot_resources never reads a stale previous slot.
                if (meshes_.size() < neededMeshes) meshes_.resize(neededMeshes);
                templateSlots.clear();
                templateSlots.reserve(prototypes);
                const auto first = stats_.visibleMeshes;
                auto dest = first;
                for (const auto &work : pending) {
                    if (!work.visible) continue;
                    const auto &page = *work.page;
                    for (std::size_t i = 0; i < page.meshes_.size(); ++i) {
                        const auto n = visiblePerPrototype[work.prototypeBase + i];
                        if (!n) continue;
                        const auto &mesh = page.meshes_[i];
                        MeshRenderItem item;
                        item.vertexBuffer = mesh.vertexBuffer;
                        item.indexBuffer = mesh.indexBuffer;
                        item.material = mesh.material;
                        item.indexCount = mesh.indexCount;
                        item.firstIndex = mesh.firstIndex;
                        item.vertexOffset = mesh.vertexOffset;
                        item.boundsCenter = mesh.boundsCenter;
                        item.boundsRadius = mesh.boundsRadius;
                        store_mesh(renderer, mesh, item, true, 0);
                        templateSlots.push_back(dest);
                        dest += n;
                    }
                }
                if (stats_.visibleMeshes != first + templateSlots.size() || dest != neededMeshes)
                    throw std::logic_error("static page prototype changed during extraction");
                // Scatter backwards. A destination can only be at or after
                // its template's source, and never belongs to another job.
                for (auto i = templateSlots.size(); i-- > 0;)
                    if (templateSlots[i] != first + i)
                        meshes_[templateSlots[i]] = std::move(meshes_[first + i]);
                stats_.visibleMeshes = neededMeshes;
            }
            // The prefix sums above give every page a disjoint output slice.
            // Grouping across pages happens in the per-tile draw builder.
            const auto pack = [&](std::size_t job) noexcept {
                const auto &work = pending[job];
                if (!work.casters && !(packVisible && work.visible)) return;
                const auto &page = *work.page;
                auto dest = work.firstCaster;
                auto run = work.firstRun;
                auto visibleSlot = work.firstVisible;
                unsigned previousVisible = UINT32_MAX;
                unsigned lastMask = 0, lastMesh = UINT32_MAX;
                for (std::size_t i = 0; i < page.size(); ++i) {
                    const auto mask = work.uniformMask ? work.uniformMask :
                                      unsigned(pageScratch_[work.scratch + i]);
                    if (!mask) continue;
                    const auto &source = page.instances_[i];
                    const auto p = source.translation + work.delta;
                    if (packVisible && (mask & cameraBit)) {
                        auto &item = meshes_[visibleSlot];
                        if (previousVisible == source.mesh) item = meshes_[visibleSlot - 1];
                        previousVisible = source.mesh;
                        ++visibleSlot;
                        item.entity = source.entity;
                        item.transform = source.basis == UINT32_MAX ? math::Translation(p)
                            : rays->shadowMeshes_[work.first + i].transform;
                    }
                    const auto flags = mask & ShadowMaskAll;
                    if (!flags) continue;
                    if (flags != lastMask || source.mesh != lastMesh) {
                        const auto &mesh = page.meshes_[source.mesh];
                        auto &range = runs[run++];
                        range.draw.vertexBuffer = mesh.vertexBuffer;
                        range.draw.indexBuffer = mesh.indexBuffer;
                        range.draw.indexCount = mesh.indexCount;
                        range.draw.firstIndex = mesh.firstIndex;
                        range.draw.vertexOffset = mesh.vertexOffset;
                        range.draw.transform = math::Translation(p);
                        range.surface = mesh.material;
                        range.views = lastMask = flags;
                        range.first = std::uint32_t(dest);
                        range.count = 0;
                        lastMesh = source.mesh;
                    }
                    ++runs[run - 1].count;
                    shadowMasks_[dest] = flags;
                    translations[dest++] = {p.x, p.y, p.z, 1.f};
                }
            };
            if (pool && !pool->is_worker_thread())
                render_detail::run_group(pool, 0, pending.size(), pack, true);
            else
                for (std::size_t i = 0; i < pending.size(); ++i) pack(i);
        } else {
            expandPrefix();
            reserve(shadowMeshes_, casters);
            reserve(shadowMaterials_, casters);
            shadowBounds_.resize(shadowBounds_.size() + casters);
        }
        if (!packVisible) for (const auto &work : pending) {
            if (!work.candidates) continue;
            const auto &page = *work.page;
            const auto mask = [&](std::size_t i) {
                return work.uniformMask ? work.uniformMask : unsigned(pageScratch_[work.scratch+i]);
            };
            if (work.casters && !compact) {
                for (std::size_t i = 0; i < page.size();) {
                    const unsigned flags = mask(i) & ShadowMaskAll;
                    const auto begin = i;
                    if (work.uniformMask) i = page.size();
                    else do { ++i; } while (i < page.size() && (mask(i) & ShadowMaskAll) == flags);
                    if (!flags) continue;
                    shadowMasks_.insert(shadowMasks_.end(), i - begin, flags);
                    const auto first = work.first + begin;
                    const auto end = work.first + i;
                    const auto draws = rays->shadowMeshes_.begin();
                    const auto materials = rays->shadowMaterials_.begin();
                    shadowMeshes_.insert(shadowMeshes_.end(), draws + first, draws + end);
                    shadowMaterials_.insert(shadowMaterials_.end(), materials + first, materials + end);
                }
            }
            if (!work.visible) continue;
            unsigned last = UINT32_MAX;
            for (std::size_t i = 0; i < page.size(); ++i) {
                if (!(mask(i) & cameraBit)) continue;
                const auto &source = page.instances_[i];
                const auto &draw = rays->shadowMeshes_[work.first + i];
                if (last == source.mesh) {
                    const auto dst = stats_.visibleMeshes;
                    if (dst < meshes_.size())
                        meshes_[dst] = meshes_[dst - 1];
                    else
                        meshes_.push_back(meshes_.back());
                    meshes_[dst].entity = source.entity;
                    meshes_[dst].transform = draw.transform;
                    ++stats_.visibleMeshes;
                    continue;
                }
                last = source.mesh;
                const auto &mesh = page.meshes_[last];
                MeshRenderItem item;
                item.entity = source.entity;
                item.transform = draw.transform;
                item.vertexBuffer = mesh.vertexBuffer;
                item.indexBuffer = mesh.indexBuffer;
                item.material = mesh.material;
                item.indexCount = mesh.indexCount;
                item.firstIndex = mesh.firstIndex;
                item.vertexOffset = mesh.vertexOffset;
                item.boundsCenter = mesh.boundsCenter;
                item.boundsRadius = mesh.boundsRadius;
                store_mesh(renderer, mesh, item, true, 0);
            }
        }
        pending.clear();
        placements = scratch = 0;
    };
    const auto visit = [&](Entity entity, const StaticMeshPageComponent &component) {
        if (!component.visible || (!component.detail && !component.proxy))
            return;
        const auto &o = component.origin, &origin = view_.worldOrigin;
        const Vec3 delta{float(o[0]-origin[0]),float(o[1]-origin[1]),float(o[2]-origin[2])};
        if (!std::isfinite(delta.x) || !std::isfinite(delta.y) || !std::isfinite(delta.z))
            throw std::invalid_argument("static page outside render coordinate range");
        ++stats_.staticPages;
        // Rays use the best resident geometry regardless of camera, Hi-Z,
        // shadow masks or raster LOD. Keep streaming priorities view-driven.
        if (rays) {
            if (rays->extract_ray_page(world, renderer,
                                       component.detail ? component.detail : component.proxy,
                                       delta, rayPageCount++, eligibility))
                ++stats_.rayPagesReused;
            else
                ++stats_.rayPagesRebuilt;
        }
        const auto *detail = component.detail.get(), *proxy = component.proxy.get();
        const auto *page = detail ? detail : proxy;
        const auto node_box = [](const StaticMeshPage::Node &node) { return Box{node.lo,node.hi}; };
        // Keep the same conservative proxy envelope after publication. Shrinking
        // it can reduce perspective error and immediately evict the new detail.
        Box root = node_box((proxy ? proxy : detail)->nodes_.front());
        const auto e = component.geometricError;
        const bool bounded = e > 0 && std::isfinite(e);
        if (proxy && bounded) {
            root.lo = root.lo - Vec3{e,e,e};
            root.hi = root.hi + Vec3{e,e,e};
        }
        if (detail && proxy) root.include(node_box(detail->nodes_.front()));
        // Without a valid displacement bound an unloaded page cannot be rejected.
        const bool unknownBounds = !detail && !bounded;
        Masks initial{};
        initial.fill(allPlanes);
        if (!cull) initial[0] = 0;
        auto classify = [&](Box box, Masks &mask) {
            bool live = !raster;
            for (std::size_t i = 0; i < count; ++i) {
                mask[i] = clip(volumes[i],box,delta,mask[i]);
                if (i==0 && useHiZ && mask[i]!=outside) {
                    ++stats_.hizTests;
                    if (pyramid.occluded({box.lo+delta,box.hi+delta})) {
                        mask[i]=outside;
                        ++stats_.hizRejected;
                    }
                }
                live |= mask[i] != outside;
            }
            return live;
        };
        if (!unknownBounds && !classify(root,initial)) {
            ++stats_.rejectedPages;
            stats_.extractedMeshes += page->size();
            stats_.culledMeshes += page->size();
            return;
        }

        if (proxy) {
            float error = std::numeric_limits<float>::infinity();
            if (raster && cull) {
                error = initial[0] == outside ? 0.f :
                    pixel_error(root,delta,view_.viewProjection,raster->width,raster->height,
                                component.geometricError);
                for (const auto &cascade : rasterCascades_)
                    if (initial[1+cascade.index] != outside)
                        error = std::max(error, pixel_error(root,delta,cascade.viewProjection,
                            cascade.atlasSize,cascade.atlasSize,component.geometricError));
            }
            const bool coarse = component.maxPixelError > 0 && std::isfinite(component.maxPixelError)
                                && error <= component.maxPixelError;
            if (!detail || coarse) {
                page = proxy;
                ++stats_.proxyPages;
                if (detail && detail->size() > page->size())
                    stats_.skippedByProxy += detail->size() - page->size();
                if (!detail && !coarse) requests_.push_back({entity,error});
            }
        }
        if (proxy && page == detail) detailedPages_.push_back(entity);
        stats_.extractedMeshes += page->size();
        // Most streaming pages fit a small linear mask array. A larger, sparsely
        // visible page only pays for its survivors, never a full-size scratch clear.
        const auto partial = [](auto m) { return m != 0 && m != outside; };
        const bool complete = std::none_of(initial.begin(), initial.begin()+count, partial);
        const bool direct = !complete && page->size() <= 4096;
        if (rays && !proxy && !useHiZ && count <= MaxShadowTiles &&
            (direct || complete) && page->size() <= maxPlacements) {
            const auto &range = rays->rayPages_[rayPageCount - 1];
            if (range.allAlive && range.count == page->size()) {
                if (placements + page->size() > maxPlacements || pending.size() >= 4096) flush();
                unsigned flags = 0;
                if (complete) {
                    if (!initial[0]) flags |= cameraBit;
                    for (unsigned k = 1; k < count; ++k)
                        if (!initial[k]) flags |= 1u << (k-1);
                }
                pending.push_back({page, delta, initial, range.first, scratch, flags});
                placements += page->size();
                if (!complete) scratch += page->size();
                return;
            }
        }
        flush();
        expandPrefix();
        pageScratch_.clear();
        if (direct) pageScratch_.resize(page->size());
        const auto traverse = [&](auto &self, unsigned index, Masks mask) -> void {
            const auto &node = page->nodes_[index];
            ++stats_.staticNodes;
            if ((index || (proxy && detail)) && !classify(node_box(node),mask))
                return;
            if (!node.count) {
                self(self,node.first,mask);
                self(self,node.first+1,mask);
                return;
            }
            stats_.staticLeafTests += node.count;
            for (unsigned i = node.first; i < node.first+node.count; ++i) {
                const auto slot = page->order_[i];
                const auto &source = page->instances_[slot];
                const auto &mesh = page->meshes_[source.mesh];
                if (!mesh.visible) continue;
                const auto model = page->model(source, delta);
                const auto intersects = [&](unsigned k) {
                    return !mask[k] || (mask[k] != outside &&
                        volumes[k].intersects(model,mesh.boundsCenter,mesh.boundsRadius));
                };
                unsigned visible = intersects(0) ? (1u << MaxShadowTiles) : 0u;
                if (!raster) visible |= ShadowMaskAll; // full scene for RT and arbitrary consumers
                for (unsigned k = 1; k < count; ++k)
                    if (intersects(k)) visible |= 1u << (k-1);
                if (direct)
                    pageScratch_[slot] = visible;
                else if (visible)
                    pageScratch_.push_back((std::uint64_t(slot)<<(MaxShadowTiles+1)) | visible);
            }
        };
        // Emit in authored order for equal-depth surfaces and stable primitive IDs.
        // The same immutable page was just validated for rays. Its lifetime
        // proof covers only eligible instances. Proxies, partial pages and
        // transparent entities still need their individual generation checks.
        const RayPage *verified = rays && page == (detail ? detail : proxy)
                                    ? &rays->rayPages_[rayPageCount - 1] : nullptr;
        unsigned lastPrototype = UINT32_MAX;
        bool casts = false;
        std::size_t candidates = 0;
        const auto emit = [&](std::size_t slot, unsigned flags) {
            const auto &instance = page->instances_[slot];
            const auto &mesh = page->meshes_[instance.mesh];
            if (!mesh.visible) return;
            ++candidates;
            const bool live = verified && verified->allAlive && verified->eligible[instance.mesh];
            if (!live && !world.ecs().valid(instance.entity)) {
                ++stats_.culledMeshes;
                return;
            }
            const auto shadows = flags & ShadowMaskAll;
            if (raster && !(flags & cameraBit) && shadows && shadows != ShadowMaskAll) {
                ++stats_.culledMeshes;
                if (instance.mesh != lastPrototype) {
                    casts = verified ? verified->eligible[instance.mesh] != 0 : ray_eligible(renderer, mesh);
                    lastPrototype = instance.mesh;
                }
                if (casts) {
                    shadowMaterials_.push_back(mesh.material);
                    auto &draw = shadowMeshes_.emplace_back();
                    draw.vertexBuffer = mesh.vertexBuffer;
                    draw.indexBuffer = mesh.indexBuffer;
                    draw.indexCount = mesh.indexCount;
                    draw.transform = page->model(instance, delta);
                    draw.firstIndex = mesh.firstIndex;
                    draw.vertexOffset = mesh.vertexOffset;
                    shadowBounds_.emplace_back();
                    shadowMasks_.push_back(shadows);
                }
                return;
            }
            MeshRenderItem item;
            item.entity = instance.entity;
            item.transform = page->model(instance, delta);
            item.vertexBuffer = mesh.vertexBuffer;
            item.indexBuffer = mesh.indexBuffer;
            item.material = mesh.material;
            item.indexCount = mesh.indexCount;
            item.firstIndex = mesh.firstIndex;
            item.vertexOffset = mesh.vertexOffset;
            item.boundsCenter = mesh.boundsCenter;
            item.boundsRadius = mesh.boundsRadius;
            store_mesh(renderer, mesh, item, (flags & cameraBit) != 0, shadows);
        };
        if (complete) {
            ++stats_.staticNodes;
            unsigned flags = !initial[0] ? cameraBit : 0u;
            if (!raster) flags |= ShadowMaskAll;
            for (unsigned i=1; i<count; ++i)
                if (!initial[i]) flags |= 1u << (i-1);
            for (std::size_t i=0; i<page->size(); ++i)
                emit(i, flags);
        } else if (direct) {
            traverse(traverse, 0, initial);
            for (std::size_t i=0; i<pageScratch_.size(); ++i)
                if (pageScratch_[i]) emit(i, unsigned(pageScratch_[i]));
        } else {
            traverse(traverse, 0, initial);
            std::sort(pageScratch_.begin(),pageScratch_.end());
            for (auto key : pageScratch_)
                emit(key >> (MaxShadowTiles+1), unsigned(key) & (cameraBit | ShadowMaskAll));
        }
        stats_.culledMeshes += page->size() - candidates;
        stats_.staticCandidates += candidates;
    };
    // A small dynamic prefix followed by a million placements can otherwise
    // double both output vectors just beyond the last power of two. Only
    // visit page headers on first residency. Eligibility and entity lifetime
    // are still checked at emission, so bound this speculative reservation.
    if (rays && rays->rayPages_.empty()) {
        constexpr std::size_t limit = (192u << 20) / (sizeof(MeshDraw) + sizeof(ResourceHandle));
        std::size_t estimate = std::min(limit, rays->rayWrite_);
        world.ecs().each<StaticMeshPageComponent>([&](Entity, const StaticMeshPageComponent &component) {
            const auto &page = component.detail ? component.detail : component.proxy;
            if (!component.visible || !page || estimate == limit) return;
            estimate += std::min(page->size(), limit - estimate);
        });
        if (estimate > rays->rayWrite_ && estimate >= 4096) {
            rays->shadowMeshes_.reserve(estimate);
            rays->shadowMaterials_.reserve(estimate);
        }
    }
    world.ecs().each<StaticMeshPageComponent>(visit);
    flush();
    if (staticCasters_) {
        staticCasters_->translations.resize(shadowMasks_.size());
        staticCasters_->runs.resize(liveRuns);
    }
    if (rays) rays->rayPages_.resize(rayPageCount);
    std::sort(requests_.begin(), requests_.end(), [](const auto &a, const auto &b) {
        if (a.projectedError != b.projectedError) return a.projectedError > b.projectedError;
        return a.page.id < b.page.id;
    });
}
} // namespace shinkou::render
