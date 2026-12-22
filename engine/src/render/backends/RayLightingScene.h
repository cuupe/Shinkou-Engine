#pragma once
#include "DxrLighting.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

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
static_assert(sizeof(Parameters) == 208 && sizeof(Surface) == 48 && sizeof(PbrMeshVertex) == 32);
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
    std::vector<PbrMeshVertex> vertexData_;
    std::vector<PbrMeshVertex> previousVertices_;
    std::vector<unsigned> previousIndices_;
    std::vector<unsigned> indexData_, atlas_{0xffffffffu};
    std::vector<DrawRange> ranges_, previousRanges_;
    std::vector<Surface> surfaces_;
    std::vector<Stream> streams_;
    std::vector<size_t> rangeStreams_;
    std::unordered_map<unsigned, unsigned> tiles_;
    bool dirtyAtlas_{true}, built_{};
    unsigned refits_{};
    Parameters params{};
    std::vector<GpuLightData> lights;
    bool newIndices{}, newVertices{}, rebuild{}, refit{};

    template <class T> static bool same(const std::vector<T> &a, const std::vector<T> &b) {
        return a.size() == b.size() &&
               (a.empty() || !std::memcmp(a.data(), b.data(), a.size() * sizeof(T)));
    }
    // A compact sRGB atlas is sufficient for secondary hits. Retain only
    // immutable base-color pages and bound the total cache to 64 MiB.
    unsigned page(Renderer &renderer, ResourceHandle texture) {
        if (!texture)
            return UINT32_MAX;
        if (auto found = tiles_.find(texture.id); found != tiles_.end())
            return found->second;
        const auto *desc = renderer.resource_description(texture);
        const auto *src = desc ? std::get_if<TextureDesc>(desc) : nullptr;
        if (!src || !src->width || !src->height || src->dimension != TextureDimension::Texture2D ||
            (src->format != "rgba8" && src->format != "bgra8") ||
            src->initialData.size() / 4 < size_t(src->width) * src->height || tiles_.size() >= 256)
            return UINT32_MAX;
        const unsigned slot = unsigned(tiles_.size());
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
        tiles_.emplace(texture.id, slot);
        return slot;
    }
    size_t stream_for(const MeshDraw &draw, const BufferDesc &vb) {
        for (size_t i=0; i<streams_.size(); ++i)
            if (streams_[i].id.id == draw.vertexBuffer.id &&
                !std::memcmp(&streams_[i].matrix, &draw.transform, sizeof(Mat4)))
                return i;
        streams_.push_back({draw.vertexBuffer, draw.transform, &vb});
        return streams_.size()-1;
    }
    void pack_vertices() {
        // Streams can include submeshes excluded from ray queries. Only
        // transform and upload the span referenced by ray-visible triangles.
        size_t total = 0;
        for (auto &s : streams_) {
            s.base = unsigned(total);
            total += size_t(s.last) - s.first + 1;
            if (total > UINT32_MAX / sizeof(PbrMeshVertex))
                throw std::runtime_error("ray lighting vertex budget exceeded");
        }
        vertexData_.resize(total);
        const auto id = Mat4::Identity();
        for (const auto &s : streams_) {
            const auto count = size_t(s.last) - s.first + 1;
            auto *dest = vertexData_.data() + s.base;
            const auto *src = s.buffer->initialData.data() + size_t(s.first)*sizeof(PbrMeshVertex);
            std::memcpy(dest, src, count*sizeof(PbrMeshVertex));
            if (!std::memcmp(&id, &s.matrix, sizeof(Mat4))) continue;
            Mat4 inv;
            if (!Inverse(s.matrix, inv))
                throw std::runtime_error("ray lighting singular mesh transform");
            for (size_t j = 0; j < count; j++) {
                auto &v = dest[j];
                v.position = TransformPoint(s.matrix, v.position);
                const auto n = v.normal;
                v.normal = Normalize(Vec3{Dot(n, {inv.m[0], inv.m[1], inv.m[2]}),
                                          Dot(n, {inv.m[4], inv.m[5], inv.m[6]}),
                                          Dot(n, {inv.m[8], inv.m[9], inv.m[10]})});
            }
        }
        for (size_t i=0; i<ranges_.size(); ++i) {
            const auto &s = streams_[rangeStreams_[i]];
            if (s.base == s.first) continue;
            const auto end = i+1<ranges_.size() ? ranges_[i+1].firstTriangle*3 : indexData_.size();
            for (size_t j=ranges_[i].firstTriangle*3; j<end; ++j)
                indexData_[j] = (indexData_[j]-s.first) + s.base;
        }
    }
    void gather(Renderer &r, const RenderScene &scene, const RayMaterials &library) {
        size_t used = 0;
        ranges_.clear();
        rangeStreams_.clear();
        streams_.clear();
        surfaces_.clear();
        auto buffer = [&](ResourceHandle handle) {
            const auto *desc = r.resource_description(handle);
            return desc ? std::get_if<BufferDesc>(desc) : nullptr;
        };
        size_t k = 0;
        for (const auto &draw : scene.shadow_meshes()) {
            const auto mat = library.find(scene.shadow_materials().at(k++).id);
            if (mat == library.end() || !draw.indexCount)
                continue;
            const auto &m = mat->second;
            if (!m.visibleInRays)
                continue;
            const auto *vb = buffer(draw.vertexBuffer), *ib = buffer(draw.indexBuffer);
            if (!vb || !ib || !vb->retainCpuCopy || !ib->retainCpuCopy ||
                vb->stride != sizeof(PbrMeshVertex) || (ib->stride != 2 && ib->stride != 4) ||
                vb->initialData.empty() || draw.indexCount % 3 || draw.instanceCount != 1 ||
                size_t(draw.firstIndex) + draw.indexCount > ib->initialData.size() / ib->stride ||
                used + draw.indexCount > UINT32_MAX / sizeof(unsigned))
                throw std::runtime_error("ray lighting needs retained indexed PBR triangle streams");
            rangeStreams_.push_back(stream_for(draw, *vb));
            auto &stream = streams_[rangeStreams_.back()];
            const size_t count = vb->initialData.size() / vb->stride;
            const size_t first = used;
            used += draw.indexCount;
            if (used > indexData_.size()) indexData_.resize(used);
            auto *out = indexData_.data() + first;
            const auto *in = ib->initialData.data() + size_t(draw.firstIndex) * ib->stride;
            const bool u32 = ib->stride == 4;
            unsigned lo = UINT32_MAX, hi = 0;
            for (unsigned j = 0; j < draw.indexCount; j++) {
                unsigned idx = 0;
                if (u32)
                    std::memcpy(&idx, in + j * 4, 4);
                else
                    std::memcpy(&idx, in + j * 2, 2);
                const auto v = std::int64_t(idx) + draw.vertexOffset;
                if (v < 0 || std::uint64_t(v) >= count || v > UINT32_MAX)
                    throw std::runtime_error("ray lighting index out of range");
                lo = std::min(lo,unsigned(v));
                hi = std::max(hi,unsigned(v));
                out[j] = unsigned(v);
            }
            stream.first = std::min(stream.first,lo);
            stream.last = std::max(stream.last,hi);
            ranges_.push_back({unsigned(first/3),unsigned(!m.alphaTest || m.alphaCutoff<=0)});
            surfaces_.push_back({m.baseColorFactor, m.emissiveFactor * m.emissiveStrength,
                                 m.roughness, m.indirectDiffuseScale, page(r, m.baseColorTexture),
                                 m.alphaTest ? m.alphaCutoff : 0.f, m.metallic});
        }
        indexData_.resize(used);
        pack_vertices();
    }
    bool prepare(Renderer &r, const RenderScene &scene, const RayMaterials &library,
                 const RenderView &view, const RayLightingSettings &s, unsigned width,
                 unsigned height) {
        params = {};
        if (!width || !height || !Inverse(view.viewProjection, params.inverseVP))
            throw std::runtime_error("Invalid ray lighting target or view");
        gather(r,scene,library);
        if (indexData_.empty()) return false;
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
                lo=hi=vertexData_.front().position;
                for (const auto &v : vertexData_) {
                    lo.x=std::min(lo.x,v.position.x); hi.x=std::max(hi.x,v.position.x);
                    lo.y=std::min(lo.y,v.position.y); hi.y=std::max(hi.y,v.position.y);
                    lo.z=std::min(lo.z,v.position.z); hi.z=std::max(hi.z,v.position.z);
                }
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
        // Handles alone do not identify a pose. Compare the retained
        // bytes so static worlds can reuse both acceleration structures,
        // while in-place skinning and transform changes invalidate them.
        newIndices = !built_ || !same(previousIndices_, indexData_) ||
                                !same(previousRanges_,ranges_);
        newVertices = !built_ || !same(previousVertices_, vertexData_);
        rebuild = newVertices || newIndices;
        // An in-place BLAS update requires unchanged topology and vertex count.
        // Periodic rebuilds keep the hierarchy tight over large motions.
        refit = !newIndices && previousVertices_.size() == vertexData_.size() &&
                           refits_ < 59;
        if (rebuild)
            built_ = false;
        return true;
    }
    void commit(TextureDesc &output, RayLightingStats &stats, RayExecution execution) {
        dirtyAtlas_ = false;
        if (newIndices) {
            previousIndices_.swap(indexData_);
            previousRanges_.swap(ranges_);
        }
        if (newVertices)
            previousVertices_.swap(vertexData_);
        built_ = true;
        output.width = params.w;
        output.height = params.h;
        output.format = "rgba16f";
        output.hdr = true;
        if (rebuild) refits_ = refit ? refits_ + 1 : 0;
        stats.execution = execution;
        stats.primary = params.w*params.h;
        stats.indirect = params.indirect>0 ? probeCount*64 : 0;
        stats.triangles = unsigned(previousIndices_.size()/3);
    }
};
} // namespace shinkou::render::ray_detail
