#include "shinkou/render/RayLighting.h"
#include "shinkou/render/Renderer.h"
#include "backends/DxrLighting.h"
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
    triangles_.clear();
    std::vector<Surface> surfaces;
    size_t meshIndex = 0;
    for (const auto &mesh : scene.shadow_meshes()) {
        auto material = scene.shadow_materials().at(meshIndex++);
        const auto found = materials_.find(material.id);
        if (found != materials_.end() && !found->second.visibleInRays)
            continue;
        const auto buffer = [&](ResourceHandle id) {
            auto desc = renderer.resource_description(id);
            return desc ? std::get_if<BufferDesc>(desc) : nullptr;
        };
        auto vb = buffer(mesh.vertexBuffer), ib = buffer(mesh.indexBuffer);
        if (!vb || !ib || !vb->retainCpuCopy || !ib->retainCpuCopy || vb->stride < 12 ||
            (ib->stride != 2 && ib->stride != 4) || mesh.indexCount % 3 ||
            size_t(mesh.firstIndex) + mesh.indexCount > ib->initialData.size() / ib->stride) {
            error = "ray lighting requires retained indexed triangle lists, float3 positions and "
                    "16/32-bit indices";
            return false;
        }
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
        for (size_t i = 0; i < mesh.indexCount; i += 3) {
            Vec3 p[3];
            for (unsigned j = 0; j < 3; j++) {
                std::uint32_t idx = 0;
                std::memcpy(&idx, ib->initialData.data() + (mesh.firstIndex + i + j) * ib->stride,
                            ib->stride);
                auto v = std::int64_t(idx) + mesh.vertexOffset;
                if (v < 0 || size_t(v) >= vb->initialData.size() / vb->stride) {
                    error = "ray vertex outside CPU buffer";
                    return false;
                }
                Point pos;
                std::memcpy(pos.data(), vb->initialData.data() + v * vb->stride, 12);
                p[j] = TransformPoint(mesh.transform, vec(pos));
            }
            auto a = p[1] - p[0], b = p[2] - p[0];
            auto n = Cross(a, b);
            float magnitude = Length(n);
            if (!std::isfinite(magnitude)) {
                error = "invalid transformed ray triangle";
                return false;
            }
            if (magnitude <= 1.e-7f * Length(a) * Length(b))
                continue;
            surf.normal = n * (1 / magnitude);
            triangles_.push_back({array(p[0]), array(p[1]), array(p[2])});
            surfaces.push_back(surf);
        }
    }
    if (triangles_.empty())
        return true;
    const auto &old = geometry_.triangles();
    if (old.size() != triangles_.size() ||
        std::memcmp(old.data(), triangles_.data(), old.size() * sizeof(RayTriangle)))
        if (!geometry_.build(triangles_, error))
            return false;
    stats_.triangles = unsigned(triangles_.size());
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
        auto results = renderer.trace_rays(geometry_, rays, s.policy);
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
