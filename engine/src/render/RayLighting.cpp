#include "shinkou/render/RayLighting.h"
#include "shinkou/render/OfflineRender.h"
#include "shinkou/render/Renderer.h"
#include "backends/DxrLighting.h"
#include "backends/RayInputSnapshot.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
namespace shinkou::render {
namespace {
using namespace math;
using Point = std::array<float, 3>;
Point array(Vec3 v) {
    return {v.x, v.y, v.z};
}
Vec3 vec(Point v) {
    return {v[0], v[1], v[2]};
}
// Both CPU paths must emit triangles and their surfaces in lockstep. Decode
// the retained bytes directly, including unaligned 16-bit index ranges.
template <class Emit>
bool visit_triangles(const Renderer &renderer, const MeshDraw &mesh, std::string &error, Emit emit) {
    const auto buffer = [&](ResourceHandle id) {
        const auto *desc = renderer.resource_description(id);
        return desc ? std::get_if<BufferDesc>(desc) : nullptr;
    };
    const auto *vb = buffer(mesh.vertexBuffer), *ib = buffer(mesh.indexBuffer);
    if (!vb || !ib || !vb->retainCpuCopy || !ib->retainCpuCopy || vb->stride < sizeof(Point) ||
        (ib->stride != 2 && ib->stride != 4) || mesh.indexCount % 3) {
        error = "ray lighting requires retained indexed triangle lists, float3 positions and "
                "16/32-bit indices";
        return false;
    }
    const auto indices = std::min(ib->size, ib->initialData.size()) / ib->stride;
    const auto vertices = std::min(vb->size, vb->initialData.size()) / vb->stride;
    if (mesh.firstIndex > indices || mesh.indexCount > indices - mesh.firstIndex) {
        error = "ray index range outside retained CPU buffer";
        return false;
    }
    for (std::size_t i = 0; i < mesh.indexCount; i += 3) {
        Vec3 p[3];
        for (unsigned j = 0; j < 3; ++j) {
            const auto *src = ib->initialData.data() + (mesh.firstIndex + i + j) * ib->stride;
            std::uint32_t index;
            if (ib->stride == 2) {
                std::uint16_t narrow;
                std::memcpy(&narrow, src, sizeof(narrow));
                index = narrow;
            } else {
                std::memcpy(&index, src, sizeof(index));
            }
            const auto v = std::int64_t(index) + mesh.vertexOffset;
            if (v < 0 || std::uint64_t(v) >= vertices) {
                error = "ray vertex outside CPU buffer";
                return false;
            }
            Point pos;
            std::memcpy(pos.data(), vb->initialData.data() + std::size_t(v) * vb->stride, sizeof(pos));
            p[j] = TransformPoint(mesh.transform, vec(pos));
        }
        const auto a = p[1] - p[0], b = p[2] - p[0], n = Cross(a, b);
        const float magnitude = Length(n);
        if (!std::isfinite(magnitude)) {
            error = "invalid transformed ray triangle";
            return false;
        }
        if (magnitude <= 1.e-7f * Length(a) * Length(b))
            continue;
        if (!emit(RayTriangle{array(p[0]), array(p[1]), array(p[2])}, n, magnitude))
            return false;
    }
    return true;
}

bool offline_surface(const PbrMaterialDesc &m, OfflineSurface &out, std::string &error) {
    if (m.alphaTest || m.blend != SurfaceBlend::Opaque || m.transmission != 0) {
        error = "offline surfaces require opaque materials without alpha testing or transmission";
        return false;
    }
    const auto c = m.baseColorFactor;
    out.albedo = Vec3{c.x, c.y, c.z} * (1.f - m.metallic);
    out.emission = m.emissiveFactor * m.emissiveStrength;
    const auto valid = [](Vec3 v, float limit) {
        return v.x >= 0 && v.y >= 0 && v.z >= 0 && v.x <= limit && v.y <= limit && v.z <= limit;
    };
    constexpr auto max = std::numeric_limits<float>::max();
    if (!(m.metallic >= 0 && m.metallic <= 1) || !valid({c.x, c.y, c.z}, max) ||
        !valid(out.albedo, 1) || !(m.emissiveStrength >= 0) ||
        !valid(m.emissiveFactor, max) || !valid(out.emission, max)) {
        error = "offline material requires finite albedo and metallic in [0,1] and finite non-negative emission";
        return false;
    }
    return true;
}

struct Surface {
    Vec3 color{.5f, .5f, .5f}, emission{}, normal{};
    float metallic{}, roughness{.5f}, indirectScale{1.f};
};
struct Pixel {
    Vec3 color{}, normal{}, position{};
    float depth{};
};
Vec3 face(Vec3 n, Vec3 dir) {
    return Dot(n, dir) > 0 ? -n : n;
}
float random01(unsigned &seed) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return float(seed >> 8) * (1.f / 16777216.f);
}
Vec3 hemisphere(Vec3 n, unsigned &seed) {
    float phi = 2 * Pi * random01(seed), u = random01(seed);
    Vec3 tangent = Normalize(Cross(n, std::abs(n.z) < .9f ? Vec3{0, 0, 1} : Vec3{1, 0, 0}));
    return n * std::sqrt(1 - u) +
           (tangent * std::cos(phi) + Cross(n, tangent) * std::sin(phi)) * std::sqrt(u);
}
// Round non-negative radiance to binary16, saturating at the largest finite value.
std::uint16_t half(float v) {
    if (!(v > 0))
        return 0;
    if (v >= 65504)
        return 0x7bff;
    if (v < 0x1p-14f)
        return std::uint16_t(v * 16777216.f + .5f);
    std::uint32_t bits;
    std::memcpy(&bits, &v, 4);
    return std::uint16_t((bits - 0x38000000u + 4095u + ((bits >> 13) & 1u)) >> 13);
}
Vec3 outgoing(const Surface &surface, Vec3 point, Vec3 direction,
              const std::vector<GpuLightData> &lights) {
    Vec3 radiance = surface.emission;
    const auto n = face(surface.normal, direction);
    for (const auto &light : lights) {
        Vec3 axis{light.direction[0], light.direction[1], light.direction[2]};
        Vec3 l = -axis;
        float attenuation = 1;
        if (light.position[3] != 0) {
            l = Vec3{light.position[0], light.position[1], light.position[2]} - point;
            const float d = Length(l);
            if (d >= light.parameters[0] || d <= Epsilon)
                continue;
            l = l / d;
            attenuation = (1 - d / light.parameters[0]) / std::max(.01f, d * d);
            if (light.position[3] == float(LightType::Spot)) {
                const float limit = std::cos(light.direction[3]);
                attenuation *= Clamp01((Dot(-l, axis) - limit) /
                                       std::max(1e-5f, std::cos(light.parameters[1]) - limit));
            }
        }
        const auto &c = light.colorIntensity;
        radiance += surface.color * Vec3{c[0], c[1], c[2]} *
                    (c[3] * attenuation * std::max(0.f, Dot(n, l)) * (1 - surface.metallic) / Pi);
    }
    return radiance;
}
void bilateral(std::vector<Pixel> &pixels, unsigned w, unsigned h) {
    std::vector<Vec3> temp(pixels.size());
    for (unsigned step : {1u, 2u}) {
        for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
                unsigned i = y * w + x;
                const auto &p = pixels[i];
                if (!p.depth)
                    continue;
                Vec3 sum{};
                float weight = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int xx = int(x) + int(step) * dx, yy = int(y) + int(step) * dy;
                        if (xx < 0 || yy < 0 || xx >= int(w) || yy >= int(h))
                            continue;
                        const auto &q = pixels[yy * w + xx];
                        if (!q.depth)
                            continue;
                        float k = std::max(0.f, Dot(p.normal, q.normal));
                        k *= k;
                        k *= k;
                        k *= k;
                        k *= std::max(0.f, 1.f - std::abs(q.depth - p.depth) /
                                                     std::max(1e-5f, p.depth * .035f));
                        k *= (dx ? 1 : 2) * (dy ? 1 : 2);
                        sum += q.color * k;
                        weight += k;
                    }
                temp[i] = weight > 0 ? sum / weight : p.color;
            }
        for (size_t i = 0; i < pixels.size(); i++)
            pixels[i].color = temp[i];
    }
}
} // namespace
struct RayLighting::ReferenceScene {
    ray_detail::RayInputSnapshot inputs;
    RayScene geometry;
    std::vector<RayTriangle> triangles;
    std::vector<Surface> surfaces;
};

bool RayLighting::snapshot_offline(const Renderer &renderer, const RenderScene &scene,
                                   RayScene &geometry, std::vector<OfflineSurface> &surfaces,
                                   std::string &error) const {
    error.clear();
    if (scene.is_raster_only()) {
        error = "offline capture needs RenderScene::extract or the independent RasterExtraction::rayScene";
        return false;
    }
    // Share the caller's last BVH, or the CPU lighting BVH on first capture.
    // Check actual positions, not just draw IDs. Material-only edits therefore
    // require no triangle allocation and never trigger a new acceleration build.
    const auto &candidate = geometry.revision() || !reference_ ? geometry : reference_->geometry;
    const auto &old = candidate.triangles();
    std::vector<RayTriangle> triangles;
    std::vector<OfflineSurface> next;
    bool matching = true;
    const auto &draws = scene.shadow_meshes();
    const auto &ids = scene.shadow_materials();
    if (draws.size() != ids.size()) {
        error = "offline capture found an incomplete draw/material list";
        return false;
    }
    for (std::size_t i = 0; i < draws.size(); ++i) {
        const auto &mesh = draws[i];
        const auto id = ids[i];
        const auto fail = [&](const std::string &reason) {
            error = "offline draw " + std::to_string(i) + ", material " + std::to_string(id.id) +
                    ": " + reason;
            return false;
        };
        const auto found = materials_.find(id.id);
        if (found == materials_.end())
            return fail("unregistered PBR material. Call set_material or enable retainOfflineMaterials");
        if (!found->second.visibleInRays)
            continue;
        const auto *resource = renderer.resource_description(id);
        const auto *live = resource ? std::get_if<MaterialDesc>(resource) : nullptr;
        if (!live || live->blend != SurfaceBlend::Opaque)
            return fail("material was removed or changed to transparent. Extract the scene again");
        if (renderer.last_gpu_write(mesh.vertexBuffer) || renderer.last_gpu_write(mesh.indexBuffer))
            return fail("GPU-written geometry has no synchronized CPU copy");
        OfflineSurface surface;
        if (!offline_surface(found->second, surface, error))
            return fail(error);
        const auto append = [&](const RayTriangle &triangle, Vec3, float) {
            const auto index = next.size();
            if (index >= UINT32_MAX / sizeof(RayTriangle)) {
                error = "too many triangles for RayScene";
                return false;
            }
            if (matching && (index >= old.size() ||
                             std::memcmp(&old[index], &triangle, sizeof(triangle)))) {
                matching = false;
                if (index) triangles.assign(old.begin(), old.begin() + index);
            }
            if (!matching) triangles.push_back(triangle);
            next.push_back(surface);
            return true;
        };
        if (!visit_triangles(renderer, mesh, error, append))
            return fail(error);
    }
    if (next.empty()) {
        error = "offline scene has no visible, non-degenerate opaque triangles";
        return false;
    }
    if (triangles.empty() && old.size() != next.size())
        triangles.assign(old.begin(), old.begin() + next.size());
    if (triangles.empty())
        geometry = candidate;
    else if (!geometry.build(std::move(triangles), error))
        return false;
    surfaces.swap(next);
    return true;
}

const RayLightingStats &RayLighting::stats() const noexcept {
    if (realtime_ && stats_.gpuTransfer)
        realtime_->resolve_counters(stats_);
    return stats_;
}
bool RayLighting::prepare_hardware(Renderer &renderer, std::string &error) {
    realtime_.reset();
    error.clear();
    const auto caps = renderer.capabilities();
    if (caps.api == BackendApi::DirectX11) {
        realtime_ = create_dxr_lighting(renderer, error);
        return bool(realtime_);
    }
    auto *provider = dynamic_cast<NativeRayProvider *>(renderer.backend_.get());
    if (!caps.deviceReady || !caps.supportsRayTracing || !provider) {
        error = caps.hardware.rayDiagnostic.empty()
            ? "Real-time lighting requires an enabled hardware ray query device"
            : caps.hardware.rayDiagnostic;
        return false;
    }
    try {
        realtime_ = provider->create_ray_lighting();
    } catch (const std::exception &e) {
        error = e.what();
    }
    if (!realtime_ && error.empty()) error = "Native ray lighting kernel unavailable";
    return bool(realtime_);
}

bool RayLighting::validate(const RayLightingSettings &s, std::string &error) {
    if (s.uses_realtime() && (s.policy != RayPolicy::RequireHardware || !s.enabled() ||
                          s.samples > 4 ||
                          !(s.localSpecularStrength >= 0 && s.localSpecularStrength <= 16))) {
        error = "real-time ray lighting requires hardware, reflections or diffuse GI, and 1-4 samples";
        return false;
    }
    if (s.uses_realtime() && s.globalIllumination) {
        const auto h=s.probeHalfExtent, c=s.probeCenter;
        if (!std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z) ||
            !std::isfinite(h.x) || !std::isfinite(h.y) || !std::isfinite(h.z) ||
            ((h.x!=0 || h.y!=0 || h.z!=0) && !(h.x>0 && h.y>0 && h.z>0))) {
            error="invalid ray lighting probe volume";
            return false;
        }
    }
    if (s.policy > RayPolicy::Cpu || !s.maxDimension ||
        s.maxDimension > (s.uses_realtime() ? 2560u : 1024u) || !s.samples ||
        s.samples > 16 ||
        !(s.bias >= 1e-7f && s.bias <= 100 && s.maxDistance > s.bias && s.maxDistance <= 1e6f) ||
        !(s.reflectionStrength >= 0 && s.reflectionStrength <= 16 && s.indirectStrength >= 0 &&
          s.indirectStrength <= 16)) {
        error = "invalid ray lighting budget, policy, intensity or distance";
        return false;
    }
    for (float c : array(s.environment))
        if (!(c >= 0 && c <= 65504)) {
            error = "invalid ray environment radiance";
            return false;
        }
    return true;
}
bool RayLighting::render(Renderer &renderer, const RenderScene &scene, const RenderView &view,
                         const RayLightingSettings &s, unsigned width, unsigned height,
                         unsigned frame, TextureDesc &output, std::string &error,
                         std::shared_ptr<DxrLighting> *graphTransfer) {
    if (graphTransfer) graphTransfer->reset();
    error.clear();
    stats_ = {};
    output = {};
    if (!validate(s, error))
        return false;
    if (!s.enabled() || scene.shadow_meshes().empty())
        return true;
    if (s.uses_realtime()) {
        if ((!realtime_ || !renderer.backend_ || !realtime_->belongs_to(*renderer.backend_)) &&
            !prepare_hardware(renderer, error))
            return false;
        if (!realtime_->render(renderer, scene, materials_, view, s, width, height, output, stats_,
                               error, graphTransfer != nullptr))
            return false;
        if (graphTransfer && stats_.gpuTransfer)
            *graphTransfer = realtime_;
        stats_.filtered = graphTransfer && s.denoise && stats_.primary>0;
        return true;
    }
    math::Mat4 inv;
    if (!width || !height || !math::Inverse(view.viewProjection, inv)) {
        error = "invalid ray lighting viewport or camera";
        return false;
    }
    if (!reference_ || !reference_.unique())
        reference_ = std::make_shared<ReferenceScene>();
    auto &cache = *reference_;
    auto &surfaces = cache.surfaces;
    stats_.reusedGeometry = cache.inputs.matches(renderer, scene, materials_);
    if (!stats_.reusedGeometry) {
        cache.inputs.begin(renderer, scene);
        cache.triangles.clear();
        surfaces.clear();
        size_t meshIndex = 0;
        for (const auto &mesh : scene.shadow_meshes()) {
            auto material = scene.shadow_materials().at(meshIndex++);
            cache.inputs.observe(renderer, materials_, mesh, material);
            const auto found = materials_.find(material.id);
            if (found != materials_.end() && !found->second.visibleInRays)
                continue;
            Surface surf;
            if (found != materials_.end()) {
                const auto &m = found->second;
                auto c = m.baseColorFactor;
                surf.color = {c.x, c.y, c.z};
                surf.indirectScale = m.indirectDiffuseScale;
                surf.metallic = m.metallic;
                surf.roughness = m.roughness;
                surf.emission = m.emissiveFactor * m.emissiveStrength;
            }
            if (!visit_triangles(renderer, mesh, error, [&](const RayTriangle &t, Vec3 n, float length) {
                    surf.normal = n * (1 / length);
                    cache.triangles.push_back(t);
                    surfaces.push_back(surf);
                    return true;
                }))
                return false;
        }
        const auto &old = cache.geometry.triangles();
        if (!cache.triangles.empty() &&
            (old.size() != cache.triangles.size() ||
             std::memcmp(old.data(), cache.triangles.data(), old.size() * sizeof(RayTriangle))) &&
            !cache.geometry.build(cache.triangles, error))
            return false;
        cache.inputs.finish(scene);
    }
    if (cache.triangles.empty())
        return true;
    stats_.triangles = unsigned(cache.triangles.size());
    const auto lights = make_gpu_light_data(scene.lights());
    const float scale = std::min(1.f, float(s.maxDimension) / std::max(width, height));
    const auto w = std::max(1u, unsigned(width * scale + .5f)),
               h = std::max(1u, unsigned(height * scale + .5f));
    std::vector<TraceRay> rays;
    rays.reserve(w * h);
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            const float u = 2 * (x + .5f) / w - 1, v = 1 - 2 * (y + .5f) / h;
            Vec3 start = TransformPoint(inv, {u, v, 0});
            auto dir = Normalize(TransformPoint(inv, {u, v, .5f}) - start);
            const auto dz = std::abs(TransformVector(view.viewMatrix, dir).z);
            rays.push_back(
                {array(start), 0, array(dir),
                 (view.projection.farPlane - view.projection.nearPlane) / std::max(dz, 1e-6f)});
        }
    auto trace = [&]() {
        auto results = renderer.trace_rays(cache.geometry, rays, s.policy);
        stats_.execution = results.execution;
        if (!results.diagnostic.empty())
            stats_.diagnostic = results.diagnostic;
        if (!results)
            error = results.diagnostic;
        return results;
    };
    auto primary = trace();
    if (!primary)
        return false;
    stats_.primary = w * h;
    std::vector<Pixel> pixels(w * h);
    std::vector<unsigned> visible;
    for (unsigned i = 0; i < w * h; i++) {
        const auto &hit = primary.hits[i];
        if (!hit.hit())
            continue;
        const auto dir = vec(rays[i].direction);
        auto &p = pixels[i];
        p.position = vec(rays[i].origin) + dir * hit.t;
        p.normal = face(surfaces[hit.triangle].normal, dir);
        p.depth = std::abs(TransformPoint(view.viewMatrix, p.position).z);
        visible.push_back(i);
    }
    stats_.hits = unsigned(visible.size());
    if (visible.empty())
        return true;
    const auto cameraRays = std::move(rays);
    rays.reserve(visible.size());
    std::vector<Vec3> weights(visible.size());
    for (bool specular : {false, true}) {
        if (specular ? !s.reflections : !s.globalIllumination)
            continue;
        for (unsigned sample = 0; sample < s.samples; sample++) {
            rays.clear();
            for (unsigned i : visible) {
                auto &p = pixels[i];
                const auto &m = surfaces[primary.hits[i].triangle];
                unsigned seed = (i + 1) * 0x9e3779b9u ^ (frame * 31337u + sample + 1) * 0x85ebca6bu;
                seed ^= seed >> 16;
                seed *= 0x7feb352du;
                seed ^= seed >> 15;
                auto dir = hemisphere(p.normal, seed);
                auto weight = m.color * ((1 - m.metallic) * s.indirectStrength * m.indirectScale);
                if (specular) {
                    auto incident = vec(cameraRays[i].direction);
                    const float cosine = Clamp01(-Dot(incident, p.normal));
                    auto mirror = incident + p.normal * (2 * cosine);
                    dir = Normalize(Lerp(mirror, dir, m.roughness * m.roughness));
                    auto f0 = Lerp({.04f, .04f, .04f}, m.color, m.metallic);
                    weight = Lerp(f0, {1, 1, 1}, std::pow(1 - cosine, 5.f)) * s.reflectionStrength;
                }
                weights[rays.size()] = weight / float(s.samples);
                const float bias = std::max(s.bias, 4 * std::numeric_limits<float>::epsilon() *
                                                        Length(p.position));
                rays.push_back({array(p.position + p.normal * bias), 0, array(dir), s.maxDistance});
            }
            (specular ? stats_.reflections : stats_.indirect) += unsigned(rays.size());
            auto secondary = trace();
            if (!secondary)
                return false;
            for (size_t j = 0; j < visible.size(); j++) {
                const auto &hit = secondary.hits[j];
                auto dir = vec(rays[j].direction);
                Vec3 incident = s.environment;
                if (hit.hit())
                    incident = outgoing(surfaces[hit.triangle], vec(rays[j].origin) + dir * hit.t,
                                        dir, lights);
                pixels[visible[j]].color += incident * weights[j];
            }
        }
    }
    if (s.denoise) {
        bilateral(pixels, w, h);
        stats_.filtered = true;
    }
    output.width = w;
    output.height = h;
    output.format = "rgba16f";
    output.hdr = true;
    output.initialData.resize(w * h * 8);
    for (size_t i = 0; i < pixels.size(); i++) {
        const auto &p = pixels[i];
        std::uint16_t data[] = {half(p.color.x), half(p.color.y), half(p.color.z), half(p.depth)};
        std::memcpy(output.initialData.data() + 8 * i, data, 8);
    }
    return true;
}
} // namespace shinkou::render
