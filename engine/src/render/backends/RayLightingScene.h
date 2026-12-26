#pragma once
#include "DxrLighting.h"
#include "RayInputSnapshot.h"
#include "RayLightBins.h"
#include "../RenderWorkerPool.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>

// CPU packing and the shader ABI are shared between DXR and Vulkan. No GPU
// handles here: the cache is per lighting instance and survives graph resets.
namespace shinkou::render::ray_detail {
using namespace math;
struct Parameters {
    Mat4 inverseVP, view;
    unsigned w, h, samples, lightCount;
    float strength, bias, distance, farPlane;
    Vec3 sky;
    float specular;
    Vec3 gridMin;
    float indirect;
    Vec3 invStep;
    unsigned probeOffset;
    unsigned materialMask{UINT32_MAX}, materialShift{}, reserved[2]{};
};
constexpr unsigned gridX=12, gridY=8, gridZ=12;
constexpr unsigned probeCount=gridX*gridY*gridZ;
struct Surface {
    Vec4 color;
    Vec3 glow;
    float rough;
    float indirectScale;
    unsigned tile;
    float cutoff, metal;
};
static_assert(sizeof(Parameters) == 224 && sizeof(Surface) == 48 && sizeof(PbrMeshVertex) == 32);
struct Stream {
    ResourceHandle id;
    Mat4 matrix;
    const BufferDesc *buffer;
    unsigned first{UINT32_MAX}, last{}, base{};
};
struct DrawRange {
    unsigned firstTriangle, opaque;
};
static_assert(sizeof(DrawRange)==8 && sizeof(GpuLightData)==64);

class LightingScene {
  protected:
    // Retain the previous GPU input in place. Source snapshots contain only
    // the referenced index spans and non-identity vertex streams. Handles,
    // allocation addresses and frame numbers cannot identify in-place edits.
    // The packed-index byte budget is UINT32_MAX. Thus the source byte
    // offset, stream number and destination index all fit in 32 bits.
    struct IndexSlice {
        std::int64_t packedBias{};
        unsigned offset{}, stream{}, firstIndex{}, count{}, lo{}, hi{};
        std::int32_t vertexOffset{};
        std::uint8_t stride{};
        bool reusable{};
    };
    struct Pose {
        Mat4 matrix;
        unsigned offset{}, count{}, base{};
    };
    // Only the prefix requires per-draw validation on a pose update. Retain
    // the exact draw-to-stream map so formerly coincident instances may split
    // or merge without accidentally reusing the old packed index values.
    struct DynamicDraw {
        unsigned vertex, index, material, first, count;
        std::int32_t offset;
        unsigned stream{UINT32_MAX};
    };
    std::vector<DynamicDraw> dynamicDraws_;
    std::vector<Stream> movingStreams_;
    struct StreamSlot {
        unsigned index{UINT32_MAX}, tag{};
    };
    std::vector<StreamSlot> movingBuckets_;
    std::vector<PbrMeshVertex> movingSources_;
    std::vector<Pose> movingPoses_;
    unsigned dynamicStreams_{}, dynamicRuns_{};
    unsigned splitGeometryCount_{}, dynamicVertexCount_{};
    bool prefixOnly_{};
    bool allOpaque_{};
    std::vector<PbrMeshVertex> vertexData_;
    std::vector<PbrMeshVertex> sourceVertices_;
    std::vector<Pose> poses_;
    std::vector<std::uint8_t> sourceIndices_;
    std::vector<IndexSlice> slices_;
    std::vector<unsigned> indexData_, atlas_{0xffffffffu};
    std::vector<DrawRange> ranges_, packedRanges_;
    std::vector<std::uint16_t> canonical_;
    bool canonicalValid_{};
    // Coherent materials keep one opaque/cutout flag per native geometry.
    // For highly fragmented input, bound driver descriptor counts without
    // sorting triangles. The tail is two material run IDs per uint2.
    static constexpr unsigned runsPerGeometry = 256;
    static unsigned groups_for(std::size_t n) noexcept {
        return unsigned((n + runsPerGeometry - 1) / runsPerGeometry);
    }
    unsigned geometry_count() const noexcept {
        return packedRanges_.empty() ? unsigned(ranges_.size()) :
               groups_for(dynamicRuns_) + groups_for(ranges_.size() - dynamicRuns_);
    }
    const std::vector<DrawRange> &geometry_data() const noexcept {
        return packedRanges_.empty() ? ranges_ : packedRanges_;
    }
    void pack_ranges() {
        packedRanges_.clear();
        canonical_.clear();
        splitGeometryCount_ = dynamicRuns_;
        const auto triangles = unsigned(indexData_.size() / 3);
        // Limit the extra table to 64 MiB and avoid expansion for big meshes
        // with few material changes.
        // Dense static pages can already average 128 triangles per run.
        // A handful of larger meshes or a coherent dynamic prefix should
        // not disable grouping for the entire static suffix.
        const auto trianglesPerRun = dynamicRuns_ ? 256u : 128u;
        if (ranges_.size() < 4096 || triangles > (1u << 24) ||
            triangles > std::uint64_t(ranges_.size()) * trianglesPerRun)
            return;
        splitGeometryCount_ = groups_for(dynamicRuns_);
        const unsigned groups = splitGeometryCount_ + groups_for(ranges_.size() - dynamicRuns_);
        packedRanges_.resize(groups + (triangles + 1) / 2);
        // Keep the original run in the low half. The high half selects a
        // byte-identical surface for cache locality on incoherent ray hits.
        // Wider IDs retain the original 32-bit format.
        if (ranges_.size() <= 65536) {
            std::unordered_map<std::string_view, unsigned> first;
            canonical_.resize(ranges_.size());
            for (unsigned i=0; i<ranges_.size(); ++i) {
                const std::string_view key(reinterpret_cast<const char *>(&surfaces_[i]),
                                           sizeof(Surface));
                canonical_[i] = std::uint16_t(first.emplace(key,i).first->second);
            }
            if (first.size() == ranges_.size()) canonical_.clear();
        }
        for (unsigned i = 0; i < ranges_.size(); ++i) {
            const auto &run = ranges_[i];
            // The two BLASs use independent GeometryIndex spaces. Keep
            // triangle offsets and both material IDs in global coordinates.
            const bool suffix = i >= dynamicRuns_;
            const unsigned local = suffix ? i - dynamicRuns_ : i;
            auto &header = packedRanges_[(suffix ? splitGeometryCount_ : 0) + local / runsPerGeometry];
            if (!(local % runsPerGeometry))
                header = {run.firstTriangle, (groups << 1) | 1u};
            // A group containing cutouts needs the shader's exact per-hit
            // alpha test. Opaque hits in a mixed group commit unconditionally.
            if (!run.opaque)
                header.opaque &= ~1u;
            const unsigned end = i + 1 < ranges_.size() ? ranges_[i+1].firstTriangle : triangles;
            const unsigned id = canonical_.empty() ? i : i | (unsigned(canonical_[i]) << 16);
            for (unsigned tri = run.firstTriangle; tri < end; ++tri) {
                auto &pair = packedRanges_[groups + tri / 2];
                (tri % 2 ? pair.opaque : pair.firstTriangle) = id;
            }
        }
    }
    std::vector<Surface> surfaces_;
    std::vector<Stream> streams_;
    std::vector<StreamSlot> streamBuckets_;
    struct AtlasTile {
        unsigned slot{};
        std::uint64_t version{};
    };
    std::unordered_map<unsigned, AtlasTile> tiles_;
    RayInputSnapshot inputs_;
    std::uint64_t surfaceVersion_{};
    bool reusedGeometry_{};
    const Renderer *atlasOwner_{};
    std::uint64_t atlasGeneration_{};
    Vec3 boundsMin_{}, boundsMax_{}, staticMin_{}, staticMax_{};
    bool boundsValid_{}, staticBoundsValid_{};
    bool dirtyAtlas_{true}, built_{};
    unsigned refits_{};
    Parameters params{};
    std::vector<GpuLightData> lights;
    bool newIndices{}, newVertices{}, rebuild{}, refit{};

    // A compact sRGB atlas is sufficient for secondary hits. Retain only
    // immutable base-color pages and bound the total cache to 64 MiB.
    unsigned page(Renderer &renderer, ResourceHandle texture) {
        if (!texture)
            return UINT32_MAX;
        const auto version = renderer.retained_data_revision(texture);
        const auto found = tiles_.find(texture.id);
        if (found != tiles_.end() && found->second.version == version)
            return found->second.slot;
        const auto *desc = renderer.resource_description(texture);
        const auto *src = desc ? std::get_if<TextureDesc>(desc) : nullptr;
        if (!src || !src->width || !src->height || src->dimension != TextureDimension::Texture2D ||
            (src->format != "rgba8" && src->format != "bgra8") ||
            src->initialData.size() / 4 < size_t(src->width) * src->height ||
            (found == tiles_.end() && tiles_.size() >= 256))
            return UINT32_MAX;
        const unsigned slot = found == tiles_.end() ? unsigned(tiles_.size()) : found->second.slot;
        if (found == tiles_.end())
            atlas_.resize((slot + 1) * 65536u);
        auto *dst = atlas_.data() + slot * 65536u;
        const bool bgra = src->format == "bgra8";
        for (unsigned y = 0; y < 256; y++) {
            size_t row = size_t(((2 * y + 1) * src->height) >> 9) * src->width;
            for (unsigned x = 0; x < 256; x++) {
                const auto *p =
                    src->initialData.data() + 4 * (row + (((2 * x + 1) * src->width) >> 9));
                dst[y * 256 + x] = unsigned(p[bgra ? 2 : 0]) | (unsigned(p[1]) << 8) |
                                   (unsigned(p[bgra ? 0 : 2]) << 16) | (unsigned(p[3]) << 24);
            }
        }
        dirtyAtlas_ = true;
        tiles_[texture.id] = {slot, version};
        return slot;
    }
    static void reset_slots(std::vector<StreamSlot> &slots, size_t draws) {
        // At most one new entry per draw. Always leave a free slot, and
        // keep the table below 75% load even for all-unique placements.
        size_t n = 1;
        while (n <= draws + draws / 3) n <<= 1;
        slots.assign(n, StreamSlot{});
    }

    static unsigned stream_for(const MeshDraw &draw, const BufferDesc &vb,
                               std::vector<Stream> &streams, std::vector<StreamSlot> &buckets,
                               unsigned first = 0) {
        const auto &m = draw.transform.m;
        const auto matches = [&](const Stream &s) {
            return s.id.id == draw.vertexBuffer.id &&
                   !std::memcmp(s.matrix.m + 12, m + 12, 4 * sizeof(float)) &&
                   !std::memcmp(s.matrix.m, m, 12 * sizeof(float));
        };
        // Consecutive submeshes usually share their stream. Bound lookup cost
        // for larger scenes without allocating a hash node for each instance.
        if (streams.size() > first && matches(streams.back()))
            return unsigned(streams.size() - 1);
        // Test the tag in the small, contiguous probe table before touching
        // a random full matrix. Mix translation bits across the low and high
        // halves even on regular grids of integer and half-integer positions.
        const auto id = Mat4::Identity();
        std::uint64_t xy, zw;
        std::memcpy(&xy, m + 12, sizeof(xy));
        std::memcpy(&zw, m + 14, sizeof(zw));
        auto hash = xy ^ ((zw ^ (std::uint64_t(draw.vertexBuffer.id) << 32)) * 0x9e3779b97f4a7c15ull);
        if (std::memcmp(id.m, m, 12 * sizeof(float)))
            hash ^= std::hash<std::string_view>{}({reinterpret_cast<const char *>(m), 12 * sizeof(float)});
        hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ull;
        hash = (hash ^ (hash >> 27)) * 0x94d049bb133111ebull;
        hash ^= hash >> 31;
        const auto mask = buckets.size() - 1;
        auto slot = size_t(hash) & mask;
        const auto tag = unsigned(hash >> 32);
        while (buckets[slot].index != UINT32_MAX) {
            const auto entry = buckets[slot];
            // Static indices must never reference the mutable prefix.
            if (entry.tag == tag && entry.index >= first && matches(streams[entry.index]))
                return entry.index;
            slot = (slot + 1) & mask;
        }
        streams.push_back({draw.vertexBuffer, draw.transform, &vb});
        buckets[slot] = {unsigned(streams.size() - 1), tag};
        return buckets[slot].index;
    }

    template <class T>
    static void scan_indices(IndexSlice &slice, const std::uint8_t *src) {
        unsigned lo = UINT32_MAX, hi = 0;
        for (size_t j = 0; j < slice.count; ++j) {
            T value;
            std::memcpy(&value, src + j * sizeof(T), sizeof(T));
            lo = std::min(lo, unsigned(value));
            hi = std::max(hi, unsigned(value));
        }
        slice.lo = lo;
        slice.hi = hi;
    }

    template <class T>
    bool pack_indices(const IndexSlice &slice, unsigned *dst, bool compare) const noexcept {
        const auto *src = sourceIndices_.data() + slice.offset;
        // Range validation has already proved each final index fits. Unsigned
        // addition also gives the exact result for a negative vertex offset.
        const auto bias = unsigned(slice.packedBias);
        if (!compare) {
            for (size_t j = 0; j < slice.count; ++j) {
                T value;
                std::memcpy(&value, src + j * sizeof(T), sizeof(T));
                dst[j] = unsigned(value) + bias;
            }
            return false;
        }
        // A changed source or base can still produce identical packed indices.
        // Compare the final values so such changes do not force a BLAS rebuild.
        unsigned changes = 0;
        for (size_t j = 0; j < slice.count; ++j) {
            T value;
            std::memcpy(&value, src + j * sizeof(T), sizeof(T));
            const unsigned packed = unsigned(value) + bias;
            changes |= dst[j] ^ packed;
            dst[j] = packed;
        }
        return changes != 0;
    }

    static bool transform_vertices(const Mat4 &matrix, const Mat4 &inv,
                                   const PbrMeshVertex *src, PbrMeshVertex *dst,
                                   size_t count, bool compare,
                                   const PbrMeshVertex *sameNormals) noexcept {
        bool changed = false;
        const bool affine = matrix.m[3] == 0 && matrix.m[7] == 0 && matrix.m[11] == 0 &&
                            matrix.m[15] == 1;
        for (size_t j = 0; j < count; ++j) {
            auto v = src[j];
            v.position = affine ? TransformVector(matrix, v.position) +
                                      Vec3{matrix.m[12], matrix.m[13], matrix.m[14]}
                                : TransformPoint(matrix, v.position);
            const auto n = v.normal;
            // Flat faces often share a normal. Preserve signed zero and the
            // scalar Normalize contract for all other vertices.
            if (sameNormals)
                v.normal = sameNormals[j].normal;
            else if (j && !std::memcmp(&src[j - 1].normal, &v.normal, sizeof(Vec3)))
                v.normal = dst[j - 1].normal;
            else
                v.normal = Normalize(Vec3{Dot(n, {inv.m[0], inv.m[1], inv.m[2]}),
                                          Dot(n, {inv.m[4], inv.m[5], inv.m[6]}),
                                          Dot(n, {inv.m[8], inv.m[9], inv.m[10]})});
            if (compare && !changed && std::memcmp(&dst[j], &v, sizeof(v)))
                changed = true;
            dst[j] = v;
        }
        return changed;
    }

    // Dispatch independent spans only after allocating all output storage.
    // Running inside a recorder on this same pool must remain non-blocking.
    template<class Function>
    static void for_blocks(size_t count, const Function &fn) {
        constexpr size_t block = 1024;
        auto *pool = count >= 16 * block ? render_detail::default_pool() : nullptr;
        if (!pool || pool->is_worker_thread()) {
            fn(0, count);
            return;
        }
        const auto work = [&](size_t i) noexcept {
            const auto start = i * block;
            fn(start, std::min(block, count - start));
        };
        render_detail::run_group(pool, 0, (count + block - 1) / block, work, true);
    }

    void pack_vertices(bool valid, bool movingOnly = false) {
        // Streams can include submeshes excluded from ray queries. Only
        // transform the span referenced by ray-visible triangles.
        const auto id = Mat4::Identity();
        // Consecutive instances can share one byte-exact source snapshot,
        // even when every instance has a different world transform.
        const auto shared_source = [](const Stream *previous, const Stream &s) {
            return previous && previous->buffer == s.buffer && previous->first == s.first &&
                   previous->last == s.last;
        };
        const Stream *previous = nullptr;
        // Independent pose/source caches let a dynamic stream cross identity
        // without shifting any offsets into the retained static cache.
        auto &streams = movingOnly ? movingStreams_ : streams_;
        size_t total = 0, transformed[2]{}, poseCount[2]{};
        for (size_t i = 0; i < streams.size(); ++i) {
            auto &s = streams[i];
            const bool moving = i < dynamicStreams_;
            if (i == dynamicStreams_) previous = nullptr;
            s.base = unsigned(total);
            const auto count = size_t(s.last) - s.first + 1;
            total += count;
            if (total > UINT32_MAX / sizeof(PbrMeshVertex))
                throw std::runtime_error("ray lighting vertex budget exceeded");
            if (std::memcmp(&id, &s.matrix, sizeof(Mat4))) {
                if (!shared_source(previous, s)) transformed[moving] += count;
                previous = &s;
                ++poseCount[moving];
            } else {
                previous = nullptr;
            }
        }
        newVertices = !valid || (!movingOnly && total != vertexData_.size());
        if (!movingOnly) {
            vertexData_.resize(total);
            sourceVertices_.resize(transformed[0]);
            poses_.resize(poseCount[0]);
            dynamicVertexCount_ = dynamicStreams_ ? streams[dynamicStreams_].base : 0;
        } else if (total != dynamicVertexCount_) {
            throw std::runtime_error("ray lighting prefix layout changed");
        }
        movingSources_.resize(transformed[1]);
        movingPoses_.resize(poseCount[1]);
        previous = nullptr;
        bool sourceUnchanged = false;
        const Stream *inverseSource = nullptr;
        Mat4 inv;
        size_t pose = 0, offset = 0;
        for (size_t i = 0; i < streams.size(); ++i) {
            const auto &s = streams[i];
            const bool moving = i < dynamicStreams_;
            if (i == dynamicStreams_) {
                previous = inverseSource = nullptr;
                pose = offset = 0;
            }
            const auto count = size_t(s.last) - s.first + 1;
            const auto bytes = count * sizeof(PbrMeshVertex);
            auto *dst = vertexData_.data() + s.base;
            const auto *src = s.buffer->initialData.data() + size_t(s.first) * sizeof(PbrMeshVertex);
            if (!std::memcmp(&id, &s.matrix, sizeof(Mat4))) {
                previous = nullptr;
                if (!valid || std::memcmp(dst, src, bytes)) {
                    std::memcpy(dst, src, bytes);
                    newVertices = true;
                }
                continue;
            }

            auto &cache = (moving ? movingPoses_ : poses_)[pose++];
            const bool shared = shared_source(previous, s);
            const auto *prior = previous;
            previous = &s;
            if (!shared) offset += count;
            auto *original = (moving ? movingSources_ : sourceVertices_).data() + offset - count;
            const bool sameSpan = valid && cache.offset == offset - count && cache.count == count;
            // A repeated span may already hold this frame's bytes. Carry the
            // first comparison forward so in-place changes reach every pose.
            if (!shared) sourceUnchanged = sameSpan && !std::memcmp(original, src, bytes);
            const bool sameInput = sameSpan && sourceUnchanged;
            if (sameInput && cache.base == s.base &&
                !std::memcmp(&cache.matrix, &s.matrix, sizeof(Mat4)))
                continue;
            // Only the inverse linear block transforms normals. Retain the
            // exact affine inverse across translations, including its signed
            // zeros. Check inverse translation overflow just as InverseAffine
            // does, falling back to the original pivoted path when necessary.
            const auto &m = s.matrix.m;
            const bool sameLinear = inverseSource && m[15] == 1 &&
                !std::memcmp(&inverseSource->matrix.m[0], &m[0], 12 * sizeof(float)) &&
                IsFinite(TransformVector(inv, {m[12], m[13], m[14]}));
            const auto *sameNormals = sameLinear && shared && inverseSource == prior
                ? vertexData_.data() + prior->base : nullptr;
            if (sameLinear || (m[3] == 0 && m[7] == 0 && m[11] == 0 && m[15] == 1 &&
                               InverseAffine(s.matrix, inv))) {
                inverseSource = &s;
            } else {
                inverseSource = nullptr;
                if (!Inverse(s.matrix, inv))
                    throw std::runtime_error("ray lighting singular mesh transform");
            }
            cache = {s.matrix, unsigned(offset - count), unsigned(count), s.base};
            const auto process = [&](size_t first, size_t n) noexcept {
                if (!shared && !sameInput)
                    std::memcpy(original + first, src + first * sizeof(PbrMeshVertex),
                                n * sizeof(PbrMeshVertex));
                return transform_vertices(s.matrix, inv, original + first, dst + first,
                                          n, !newVertices, sameNormals ? sameNormals + first : nullptr);
            };
            // Copy and transform each disjoint span while it is still hot.
            // Inversion and allocation stay on the caller before dispatch.
            if (count < 16384) {
                newVertices |= process(0, count);
            } else {
                std::atomic<bool> changed{false};
                for_blocks(count, [&](size_t first, size_t n) noexcept {
                    if (process(first, n))
                        changed.store(true, std::memory_order_relaxed);
                });
                newVertices |= changed.load(std::memory_order_relaxed);
            }

            // A long run of translated copies shares the
            // exact linear transform, normalized normals and source snapshot.
            // Identity matrices instead take the raw-copy path above. Stop at
            // those, nonfinite offsets and the dynamic/static boundary.
            constexpr size_t maxTemplate = 64;
            // Also batch an animated prefix once a changed vertex has
            // already established that the prefix must be uploaded.
            if (!newVertices || count > maxTemplate || !inverseSource ||
                std::memcmp(id.m, m, 12 * sizeof(float)))
                continue;
            const auto limit = moving ? size_t(dynamicStreams_) : streams.size();
            const auto begin = i + 1;
            auto end = begin;
            while (end < limit) {
                const auto &next = streams[end];
                const auto &t = next.matrix.m;
                if (!shared_source(&s, next) || t[15] != 1 ||
                    std::memcmp(t, m, 12 * sizeof(float)) ||
                    !std::memcmp(t + 12, id.m + 12, 3 * sizeof(float)) ||
                    !IsFinite(Vec3{t[12], t[13], t[14]}))
                    break;
                ++end;
            }
            if (end - begin < 8) continue;
            PbrMeshVertex prototype[maxTemplate];
            for (size_t j = 0; j < count; ++j) {
                prototype[j] = dst[j];
                // Retain the exact arithmetic, including signed zero. Do not
                // recover local positions by subtracting a world offset.
                prototype[j].position = TransformVector(s.matrix, original[j].position);
            }
            auto *out = (moving ? movingPoses_ : poses_).data() + pose;
            for_blocks(end - begin, [&](size_t first, size_t n) noexcept {
                for (auto k = first; k < first + n; ++k) {
                    const auto &copy = streams[begin + k];
                    const auto &t = copy.matrix.m;
                    out[k] = {copy.matrix, unsigned(offset - count), unsigned(count), copy.base};
                    auto *vertices = vertexData_.data() + copy.base;
                    for (size_t j = 0; j < count; ++j) {
                        auto v = prototype[j];
                        v.position = v.position + Vec3{t[12], t[13], t[14]};
                        vertices[j] = v;
                    }
                }
            });
            pose += end - begin;
            i = end - 1;
            previous = inverseSource = &streams[i];
        }
        if (newVertices)
            boundsValid_ = false;
        if (newVertices && !movingOnly)
            staticBoundsValid_ = false;
    }

    void remap_indices() {
        // Slices have disjoint output spans. Avoid reading back a completely
        // new destination, while retaining exact comparisons on warm input.
        std::atomic<bool> changed{newIndices};
        for_blocks(slices_.size(), [&](size_t first, size_t n) noexcept {
            bool dirty = changed.load(std::memory_order_relaxed);
            for (auto i = first; i < first + n; ++i) {
                auto &slice = slices_[i];
                const auto &s = streams_[slice.stream];
                const auto bias = std::int64_t(slice.vertexOffset) + s.base - s.first;
                if (slice.reusable && slice.packedBias == bias)
                    continue;
                slice.packedBias = bias;
                auto *dst = indexData_.data() + slice.firstIndex;
                dirty |= slice.stride == 4 ? pack_indices<std::uint32_t>(slice, dst, !dirty)
                                           : pack_indices<std::uint16_t>(slice, dst, !dirty);
            }
            if (dirty) changed.store(true, std::memory_order_relaxed);
        });
        newIndices = changed.load(std::memory_order_relaxed);
    }

    bool update_prefix(Renderer &r, const RenderScene &scene) {
        const auto &draws = scene.shadow_meshes();
        const auto &materials = scene.shadow_materials();
        if (!splitGeometryCount_ || dynamicDraws_.size() != scene.ray_dynamic_count() ||
            dynamicDraws_.size() >= draws.size() || draws.size() != materials.size())
            return false;
        movingStreams_.clear();
        movingStreams_.reserve(dynamicStreams_);
        reset_slots(movingBuckets_, dynamicDraws_.size());
        ResourceHandle last{};
        const BufferDesc *vb = nullptr;
        // Do not touch the committed streams until the entire prefix has
        // passed validation. Even an unrelated renderer allocation can
        // relocate descriptors, so reacquire CPU pointers by handle.
        for (size_t i = 0; i < dynamicDraws_.size(); ++i) {
            const auto &old = dynamicDraws_[i];
            const auto &draw = draws[i];
            if (draw.vertexBuffer.id != old.vertex || draw.indexBuffer.id != old.index ||
                materials[i].id != old.material || draw.firstIndex != old.first ||
                draw.indexCount != old.count || draw.vertexOffset != old.offset ||
                draw.instanceCount != 1 || draw.firstInstance || !draw.vertexBindings.empty())
                return false;
            if (old.stream == UINT32_MAX) continue; // Hidden or unregistered.
            if (last.id != old.vertex) {
                last = draw.vertexBuffer;
                const auto *desc = r.resource_description(last);
                vb = desc ? std::get_if<BufferDesc>(desc) : nullptr;
            }
            const auto &src = streams_[old.stream];
            if (!vb || !vb->retainCpuCopy || vb->stride != sizeof(PbrMeshVertex) ||
                src.last >= vb->initialData.size() / sizeof(PbrMeshVertex) ||
                stream_for(draw, *vb, movingStreams_, movingBuckets_) != old.stream)
                return false;
            auto &dst = movingStreams_[old.stream];
            dst.first = src.first;
            dst.last = src.last;
        }
        if (movingStreams_.size() != dynamicStreams_) return false;
        pack_vertices(true, true);
        newIndices = false;
        prefixOnly_ = newVertices;
        return true;
    }

    void gather(Renderer &r, const RenderScene &scene, const RayMaterials &library, bool valid) {
        if (atlasOwner_ != &r || atlasGeneration_ != r.device_generation()) {
            atlasOwner_ = &r;
            atlasGeneration_ = r.device_generation();
            tiles_.clear();
            atlas_.assign(1, 0xffffffffu);
            dirtyAtlas_ = true;
        }
        size_t used = 0, raw = 0, sliceCount = 0;
        const auto oldRuns = dynamicRuns_, oldVertices = dynamicVertexCount_;
        dynamicStreams_ = dynamicRuns_ = 0;
        const auto &draws = scene.shadow_meshes();
        const auto &materials = scene.shadow_materials();
        const auto splitAt = scene.static_geometry_revision() &&
                             scene.ray_dynamic_count() < draws.size() ? scene.ray_dynamic_count() : 0;
        dynamicDraws_.resize(splitAt);
        streams_.clear();
        reset_slots(streamBuckets_, draws.size());
        surfaces_.clear();
        newIndices = !valid;
        auto buffer = [&](ResourceHandle handle) {
            const auto *desc = r.resource_description(handle);
            return desc ? std::get_if<BufferDesc>(desc) : nullptr;
        };
        size_t k = 0;
        ResourceHandle lastMaterial{}, lastVertex{}, lastIndex{}, emitted{};
        const PbrMaterialDesc *selected = nullptr;
        const BufferDesc *vb = nullptr, *ib = nullptr;
        const std::uint8_t *lastSource = nullptr;
        bool sourceUnchanged = false;
        for (const auto &draw : draws) {
            if (splitAt && k == splitAt) {
                dynamicStreams_ = unsigned(streams_.size());
                dynamicRuns_ = unsigned(surfaces_.size());
                emitted = {};
            }
            const auto material = materials.at(k++);
            if (k <= splitAt)
                dynamicDraws_[k-1] = {draw.vertexBuffer.id, draw.indexBuffer.id, material.id,
                                      draw.firstIndex, draw.indexCount, draw.vertexOffset};
            inputs_.observe(r, library, draw, material);
            if (lastMaterial.id != material.id) {
                lastMaterial = material;
                const auto it = library.find(material.id);
                selected = it != library.end() && it->second.visibleInRays ? &it->second : nullptr;
            }
            if (!selected || !draw.indexCount)
                continue;
            if (lastVertex.id != draw.vertexBuffer.id) vb = buffer(lastVertex = draw.vertexBuffer);
            if (lastIndex.id != draw.indexBuffer.id) ib = buffer(lastIndex = draw.indexBuffer);
            if (!vb || !ib || !vb->retainCpuCopy || !ib->retainCpuCopy ||
                vb->stride != sizeof(PbrMeshVertex) || (ib->stride != 2 && ib->stride != 4) ||
                vb->initialData.empty() || draw.indexCount % 3 || draw.instanceCount != 1 ||
                size_t(draw.firstIndex) + draw.indexCount > ib->initialData.size() / ib->stride ||
                used + draw.indexCount > UINT32_MAX / sizeof(unsigned))
                throw std::runtime_error("ray lighting needs retained indexed PBR triangle streams");

            const size_t i = sliceCount++;
            // Avoid copying the growing stream and slice arrays when a small
            // prefix pushes a dense world past a power of two. Delay until
            // geometry is actually being emitted, and cap unused headroom.
            if (i == 4095 && !valid) {
                constexpr size_t limit = (160u << 20) / (sizeof(Stream) + sizeof(IndexSlice));
                const auto target = std::min(limit, draws.size());
                slices_.reserve(target);
                if (streams_.size() >= 2048)
                    streams_.reserve(target);
            }
            if (i == slices_.size())
                slices_.emplace_back();
            auto &slice = slices_[i];
            const size_t bytes = size_t(draw.indexCount) * ib->stride;
            const auto *src = ib->initialData.data() + size_t(draw.firstIndex) * ib->stride;
            const bool shared = i && src == lastSource && slices_[i - 1].count == draw.indexCount &&
                                slices_[i - 1].stride == ib->stride;
            lastSource = src;
            if (!shared) raw += bytes;
            const auto offset = raw - bytes;
            const bool sameSpan = valid && slice.offset == offset && slice.count == draw.indexCount &&
                                  slice.stride == ib->stride;
            if (!shared)
                sourceUnchanged = sameSpan &&
                                  !std::memcmp(src, sourceIndices_.data() + offset, bytes);
            const bool sameInput = sameSpan && sourceUnchanged;
            if (!sameInput) {
                slice.offset = unsigned(offset);
                slice.count = draw.indexCount;
                slice.stride = std::uint8_t(ib->stride);
                if (shared) {
                    slice.lo = slices_[i - 1].lo;
                    slice.hi = slices_[i - 1].hi;
                } else {
                    if (slice.stride == 4)
                        scan_indices<std::uint32_t>(slice, src);
                    else
                        scan_indices<std::uint16_t>(slice, src);
                    if (raw > sourceIndices_.size()) sourceIndices_.resize(raw);
                    std::memcpy(sourceIndices_.data() + offset, src, bytes);
                }
            }
            slice.reusable = sameInput && slice.firstIndex == used;
            slice.firstIndex = unsigned(used);

            // Revalidate the range even on a byte hit. A replacement vertex
            // buffer can be smaller and the signed draw offset may have moved.
            slice.vertexOffset = draw.vertexOffset;
            const auto lo = std::int64_t(slice.lo) + draw.vertexOffset;
            const auto hi = std::int64_t(slice.hi) + draw.vertexOffset;
            if (lo < 0 || hi > UINT32_MAX || std::uint64_t(hi) >= vb->initialData.size() / vb->stride)
                throw std::runtime_error("ray lighting index out of range");
            slice.stream = stream_for(draw, *vb, streams_, streamBuckets_, dynamicStreams_);
            if (k <= splitAt) dynamicDraws_[k-1].stream = slice.stream;
            auto &stream = streams_[slice.stream];
            stream.first = std::min(stream.first, unsigned(lo));
            stream.last = std::max(stream.last, unsigned(hi));
            // GeometryIndex selects one surface and the start of a run.
            // PrimitiveIndex is relative to that run. Never sort draws or
            // merge through another surface, even for identical geometry.
            if (emitted.id != material.id) {
                emitted = material;
                const auto &m = *selected;
                const DrawRange range{unsigned(used / 3), unsigned(!m.alphaTest || m.alphaCutoff <= 0)};
                const Surface surface{m.baseColorFactor, m.emissiveFactor * m.emissiveStrength,
                                      m.roughness, m.indirectDiffuseScale, page(r, m.baseColorTexture),
                                      m.alphaTest ? m.alphaCutoff : 0.f, m.metallic};
                const auto run = surfaces_.size();
                if (!run || run == dynamicRuns_ || ranges_[run-1].opaque != range.opaque ||
                    std::memcmp(&surfaces_.back(), &surface, sizeof(surface))) {
                    if (run == ranges_.size()) {
                        ranges_.push_back(range);
                        newIndices = true;
                    } else {
                        if (ranges_[run].firstTriangle != range.firstTriangle ||
                            ranges_[run].opaque != range.opaque)
                            newIndices = true;
                        ranges_[run] = range;
                    }
                    surfaces_.push_back(surface);
                }
            }
            used += draw.indexCount;
        }
        if (!used)
            return;
        // Either side may have been filtered away by ray material visibility.
        if (!dynamicStreams_ || dynamicStreams_ == streams_.size()) {
            dynamicStreams_ = dynamicRuns_ = 0;
            dynamicDraws_.clear();
        }
        newIndices |= indexData_.size() != used || ranges_.size() != surfaces_.size();
        sourceIndices_.resize(raw);
        ranges_.resize(surfaces_.size());
        slices_.resize(sliceCount);
        indexData_.resize(used);
        pack_vertices(valid);
        if (oldRuns != dynamicRuns_ || oldVertices != dynamicVertexCount_) {
            newIndices = true;
            staticBoundsValid_ = false;
        }
        remap_indices();
        if (newIndices) {
            pack_ranges();
            canonicalValid_ = !canonical_.empty();
        } else if (!canonical_.empty()) {
            // A material-only edit can split an alias without touching the
            // BLAS or its lookup table. Select the original IDs in that case.
            canonicalValid_ = true;
            for (unsigned i=0; i<canonical_.size(); ++i)
                if (canonical_[i] != i &&
                    std::memcmp(&surfaces_[i], &surfaces_[canonical_[i]], sizeof(Surface))) {
                    canonicalValid_ = false;
                    break;
                }
        }
    }
    bool prepare(Renderer &r, const RenderScene &scene, const RayMaterials &library,
                 const RenderView &view, const RayLightingSettings &s, unsigned width,
                 unsigned height) {
        params = {};
        if (!width || !height || !Inverse(view.viewProjection, params.inverseVP))
            throw std::runtime_error("Invalid ray lighting target or view");
        // A failed gather or GPU submission must never leave a partially
        // updated CPU snapshot eligible for a refit on the next attempt.
        const bool valid = built_;
        const auto previousCount = vertexData_.size();
        built_ = false;
        prefixOnly_ = false;
        reusedGeometry_ = valid && inputs_.matches(r, scene, library);
        if (reusedGeometry_) {
            newIndices = newVertices = false;
        } else if (valid && splitGeometryCount_ && inputs_.matches_static(r, scene, library) &&
                   update_prefix(r, scene)) {
            inputs_.finish(scene);
        } else {
            inputs_.begin(r, scene);
            gather(r, scene, library, valid);
            // Classification changes only on a gather. Refit-only frames
            // validate every material against the committed snapshot.
            allOpaque_ = std::all_of(ranges_.begin(), ranges_.end(),
                                     [](const DrawRange &range) { return range.opaque != 0; });
            if (surfaces_.empty())
                return false;
            inputs_.finish(scene);
            ++surfaceVersion_;
        }
        if (!canonical_.empty()) {
            params.materialMask = 65535u;
            params.materialShift = canonicalValid_ ? 16u : 0u;
        }
        lights = make_gpu_light_data(scene.lights());
        // This is a private copy. Pack cone cosines and inverse squared
        // range once per light, instead of recomputing them at every hit.
        for (auto &light : lights) {
            const float reach = std::max(.001f, light.parameters[0]);
            // The ray shader doesn't consume entity IDs. Keep castsShadow
            // before reusing the original channel for range attenuation.
            light.parameters[3] = light.parameters[2];
            light.parameters[2] = 1.f / (reach * reach);
            if (light.position[3] > 1.5f) {
                const float outer = std::cos(light.direction[3] * (Pi * .5f));
                const float inner = std::cos(light.parameters[1] * (Pi * .5f));
                light.direction[3] = outer;
                light.parameters[1] = std::max(outer + .0001f, inner);
            }
        }
        params.view = view.viewMatrix;
        const float scale = std::min(1.f, float(s.maxDimension) / std::max(width, height));
        const auto w = params.w = std::max(1u, unsigned(width * scale + .5f));
        const auto h = params.h = std::max(1u, unsigned(height * scale + .5f));
        params.samples = s.samples;
        params.lightCount = unsigned(lights.size());
        RayLightBins::append(lights);
        params.strength = s.reflections ? s.reflectionStrength : 0;
        params.specular = s.reflections ? s.localSpecularStrength : 0;
        params.indirect = s.globalIllumination ? s.indirectStrength : 0;
        const unsigned gx = (w + 7) / 8, gy = (h + 7) / 8;
        if (params.indirect>0) {
            // A small, scene-space diffuse cache shared by all primary
            // hits. Store after the padded image and group counters, so
            // no irradiance data is copied across devices or read back.
            auto lo=s.probeCenter-s.probeHalfExtent, hi=s.probeCenter+s.probeHalfExtent;
            if (s.probeHalfExtent.x==0) {
                if (!boundsValid_) {
                    const auto include = [](Vec3 &a, Vec3 &b, Vec3 p) {
                        a.x=std::min(a.x,p.x); b.x=std::max(b.x,p.x);
                        a.y=std::min(a.y,p.y); b.y=std::max(b.y,p.y);
                        a.z=std::min(a.z,p.z); b.z=std::max(b.z,p.z);
                    };
                    lo=hi=vertexData_.front().position;
                    const auto moving = dynamicVertexCount_ ? dynamicVertexCount_ : vertexData_.size();
                    for (size_t i = 0; i < moving; ++i)
                        include(lo, hi, vertexData_[i].position);
                    if (dynamicVertexCount_) {
                        if (!staticBoundsValid_) {
                            constexpr float inf = std::numeric_limits<float>::infinity();
                            staticMin_ = {inf,inf,inf};
                            staticMax_ = {-inf,-inf,-inf};
                            for (size_t i = moving; i < vertexData_.size(); ++i)
                                include(staticMin_, staticMax_, vertexData_[i].position);
                            staticBoundsValid_ = true;
                        }
                        // Preserve first-occurrence tie breaking, including
                        // signed zero, by extending the dynamic bounds last.
                        lo.x=std::min(lo.x,staticMin_.x); hi.x=std::max(hi.x,staticMax_.x);
                        lo.y=std::min(lo.y,staticMin_.y); hi.y=std::max(hi.y,staticMax_.y);
                        lo.z=std::min(lo.z,staticMin_.z); hi.z=std::max(hi.z,staticMax_.z);
                    }
                    boundsMin_ = lo;
                    boundsMax_ = hi;
                    boundsValid_ = true;
                }
                lo = boundsMin_;
                hi = boundsMax_;
            }
            const auto size=hi-lo;
            const float pad=std::max(4*s.bias,.005f*std::max({size.x,size.y,size.z}));
            params.gridMin=lo-Vec3{pad,pad,pad};
            params.invStep={(gridX-1)/(size.x+2*pad),(gridY-1)/(size.y+2*pad),
                            (gridZ-1)/(size.z+2*pad)};
            params.probeOffset=((w+31u)&~31u)*h+2*gx*gy;
        }
        params.bias = s.bias;
        params.farPlane = view.projection.farPlane;
        params.distance = s.maxDistance;
        params.sky = s.environment;
        if (lights.empty()) lights.push_back({});
        rebuild = newVertices || newIndices;
        // An in-place BLAS update requires unchanged topology and vertex count.
        // Periodic rebuilds keep the hierarchy tight over large motions.
        refit = !newIndices && previousCount == vertexData_.size() && refits_ < 59;
        built_ = !rebuild;
        return true;
    }
    void commit(TextureDesc &output, RayLightingStats &stats, RayExecution execution) {
        dirtyAtlas_ = false;
        built_ = true;
        output.width = params.w;
        output.height = params.h;
        output.format = "rgba16f";
        output.hdr = true;
        if (rebuild) refits_ = refit ? refits_ + 1 : 0;
        stats.execution = execution;
        stats.primary = params.w*params.h;
        stats.indirect = params.indirect>0 ? probeCount*64 : 0;
        stats.triangles = unsigned(indexData_.size()/3);
        stats.reusedGeometry = reusedGeometry_;
        stats.dynamicTriangles = splitGeometryCount_ ? geometry_data()[splitGeometryCount_].firstTriangle : 0;
        stats.reusedStaticBlas = prefixOnly_ && splitGeometryCount_;
    }
};
} // namespace shinkou::render::ray_detail
