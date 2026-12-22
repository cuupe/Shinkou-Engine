#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <numeric>

namespace shinkou::render {
GpuVendor gpu_vendor(std::uint32_t id) noexcept {
    switch (id) {
    case 0x10de:
        return GpuVendor::Nvidia;
    case 0x1002:
    case 0x1022:
        return GpuVendor::AMD;
    case 0x8086:
        return GpuVendor::Intel;
    case 0x1414:
        return GpuVendor::Microsoft;
    default:
        return GpuVendor::Other;
    }
}
const char *to_string(GpuVendor vendor) noexcept {
    switch (vendor) {
    case GpuVendor::Nvidia:
        return "NVIDIA";
    case GpuVendor::AMD:
        return "AMD";
    case GpuVendor::Intel:
        return "Intel";
    case GpuVendor::Microsoft:
        return "Microsoft";
    case GpuVendor::Any:
        return "Any";
    default:
        return "Other";
    }
}
const char *to_string(AntiAliasing mode) noexcept {
    constexpr const char *names[]{"default", "off",  "fxaa", "smaa", "msaa", "ssaa",
                                  "taa",     "dlaa", "dlss", "taau", "fsr",  "xess"};
    const auto index = static_cast<unsigned>(mode);
    return index < std::size(names) ? names[index] : "invalid";
}

bool select_anti_aliasing(const AntiAliasingSettings &aa, const HardwareFeatures &caps, bool dlss,
                          float scale, AntiAliasingSelection &out) {
    using Mode = AntiAliasing;
    out = {aa.mode, aa.mode, 1, scale, {}};
    if (aa.mode > Mode::XeSS || aa.quality > UpscaleQuality::UltraPerformance ||
        (aa.mode == Mode::TAAU && scale > 1) || !(scale >= .25f && scale <= 2) ||
        !(aa.fxaaThreshold > 0 && aa.fxaaThreshold <= 1 && aa.fxaaMinThreshold >= 0 &&
          aa.fxaaMinThreshold <= 1 && aa.smaaThreshold > 0 && aa.smaaThreshold <= 1) ||
        !(aa.supersampleScale > 1 && aa.supersampleScale <= 2) ||
        (aa.samples != 2 && aa.samples != 4 && aa.samples != 8 &&
         !(aa.samples == 1 && aa.mode != Mode::MSAA))) {
        out.reason = "invalid anti-aliasing mode, scale, thresholds or sample count";
        return false;
    }
    if (aa.mode == Mode::SSAA)
        out.scale = aa.supersampleScale;
    if (aa.mode == Mode::MSAA) {
        for (unsigned n = aa.samples; n >= 2; n /= 2) {
            if (caps.supports_msaa(n)) {
                out.samples = n;
                return true;
            }
            out.reason = "requested MSAA count unavailable for HDR color and depth";
            if (!aa.allowFallback)
                return false;
        }
        out.active = Mode::SMAA;
    }
    if ((aa.mode == Mode::FSR && !caps.fsrRuntime) ||
        (aa.mode == Mode::XeSS && !caps.xessRuntime)) {
        out.reason = "requested DX12 upscale runtime not installed or unsupported backend";
        if (!aa.allowFallback)
            return false;
        out.active = Mode::TAA;
    }
    if (aa.mode == Mode::DLAA || aa.mode == Mode::DLSS) {
        if (!dlss) {
            out.reason = "NGX unavailable on this device or pipeline";
            if (!aa.allowFallback)
                return false;
            out.active = Mode::TAA;
        }
    }
    return true;
}

namespace {
using Point = std::array<float, 3>;
bool finite(const Point &p) {
    return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]);
}
struct Bounds {
    Point lo{INFINITY, INFINITY, INFINITY}, hi{-INFINITY, -INFINITY, -INFINITY};
    void add(const Point &p) {
        for (unsigned k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], p[k]);
            hi[k] = std::max(hi[k], p[k]);
        }
    }
    bool overlaps(const TraceRay &r, double farT) const {
        double nearT = r.tMin;
        for (unsigned k = 0; k < 3; ++k) {
            if (r.direction[k] == 0) {
                if (r.origin[k] < lo[k] || r.origin[k] > hi[k])
                    return false;
                continue;
            }
            double a = (double(lo[k]) - r.origin[k]) / r.direction[k];
            double b = (double(hi[k]) - r.origin[k]) / r.direction[k];
            nearT = std::max(nearT, std::min(a, b));
            farT = std::min(farT, std::max(a, b));
            if (nearT > farT)
                return false;
        }
        return true;
    }
};
using D = std::array<double, 3>;
D sub(const Point &a, const Point &b) {
    return {double(a[0]) - b[0], double(a[1]) - b[1], double(a[2]) - b[2]};
}
D cross(D a, D b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
double dot(D a, D b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
} // namespace
struct RayScene::Data {
    struct Node {
        Bounds bounds;
        unsigned first{}, count{}, left{}, right{};
    };
    std::uint64_t revision{};
    std::vector<RayTriangle> triangles;
    std::vector<unsigned> indices;
    std::vector<Node> nodes;
    unsigned split(unsigned start, unsigned end) {
        const auto index = static_cast<unsigned>(nodes.size());
        nodes.emplace_back();
        auto &node = nodes[index];
        for (unsigned i = start; i < end; ++i) {
            const auto &t = triangles[indices[i]];
            node.bounds.add(t.a);
            node.bounds.add(t.b);
            node.bounds.add(t.c);
        }
        if (end - start <= 4) {
            node.first = start;
            node.count = end - start;
            return index;
        }
        const auto extent = sub(node.bounds.hi, node.bounds.lo);
        const auto axis = std::max_element(extent.begin(), extent.end()) - extent.begin();
        const auto center = [&](unsigned i) {
            const auto &t = triangles[i];
            return double(t.a[axis]) + t.b[axis] + t.c[axis];
        };
        const auto middle = start + (end - start) / 2;
        std::nth_element(indices.begin() + start, indices.begin() + middle, indices.begin() + end,
                         [&](unsigned a, unsigned b) { return center(a) < center(b); });
        const auto left = split(start, middle), right = split(middle, end);
        nodes[index].left = left;
        nodes[index].right = right;
        return index;
    }
};
bool RayScene::build(std::vector<RayTriangle> triangles, std::string &error) {
    error.clear();
    if (triangles.empty() || triangles.size() > UINT32_MAX / sizeof(RayTriangle)) {
        error = "invalid ray scene triangle count";
        return false;
    }
    for (const auto &t : triangles)
        if (!finite(t.a) || !finite(t.b) || !finite(t.c)) {
            error = "non-finite ray scene position";
            return false;
        }
    static std::atomic<std::uint64_t> next{1};
    auto replacement = std::make_shared<Data>();
    replacement->revision = next++;
    replacement->triangles = std::move(triangles);
    replacement->indices.resize(replacement->triangles.size());
    std::iota(replacement->indices.begin(), replacement->indices.end(), 0u);
    replacement->split(0, static_cast<unsigned>(replacement->triangles.size()));
    data_ = std::move(replacement);
    return true;
}
std::uint64_t RayScene::revision() const noexcept {
    return data_ ? data_->revision : 0;
}
const std::vector<RayTriangle> &RayScene::triangles() const noexcept {
    static const std::vector<RayTriangle> empty;
    return data_ ? data_->triangles : empty;
}
RayHit RayScene::intersect(const TraceRay &ray) const noexcept {
    RayHit result;
    if (!data_)
        return result;
    const D dir{ray.direction[0], ray.direction[1], ray.direction[2]};
    double farT = ray.tMax;
    unsigned stack[64] = {0}, depth = 1; // median split, at most 32 levels
    while (depth) {
        const auto &node = data_->nodes[stack[--depth]];
        if (!node.bounds.overlaps(ray, farT))
            continue;
        if (!node.count) {
            stack[depth++] = node.left;
            stack[depth++] = node.right;
            continue;
        }
        for (unsigned i = 0; i < node.count; ++i) {
            const unsigned id = data_->indices[node.first + i];
            const auto &tri = data_->triangles[id];
            const auto a = sub(tri.b, tri.a), b = sub(tri.c, tri.a), s = sub(ray.origin, tri.a);
            const auto p = cross(dir, b), q = cross(s, a);
            const auto det = dot(a, p);
            if (det == 0)
                continue;
            const auto u = dot(s, p) / det, v = dot(dir, q) / det, t = dot(b, q) / det;
            if (u < 0 || v < 0 || u + v > 1 || t < ray.tMin || t > farT)
                continue;
            farT = t;
            result = {float(t), float(u), float(v), id};
        }
    }
    return result;
}
RayResults Renderer::trace_rays(const RayScene &scene, const std::vector<TraceRay> &rays,
                                RayPolicy policy) {
    RayResults result;
    if (!scene.revision() || rays.empty() || rays.size() > 65535u * 64u ||
        policy > RayPolicy::Cpu) {
        result.diagnostic = "empty scene, invalid batch size or policy";
        return result;
    }
    for (const auto &ray : rays)
        if (!finite(ray.origin) || !finite(ray.direction) || ray.direction == Point{} ||
            !(ray.tMin >= 0 && ray.tMax > ray.tMin && std::isfinite(ray.tMax))) {
            result.diagnostic = "invalid ray direction, origin or interval";
            return result;
        }
    if (policy != RayPolicy::Cpu) {
        const auto caps = capabilities();
        if (initialized_ && caps.supportsRayTracing &&
            backend_->trace_rays(scene, rays, result.hits, result.diagnostic)) {
            result.execution = caps.hardware.rayApi == RayTracingApi::DXR11
                                   ? RayExecution::DXR11
                                   : RayExecution::VulkanRayQuery;
            return result;
        }
        result.hits.clear();
        if (result.diagnostic.empty())
            result.diagnostic =
                !caps.hardware.rayDiagnostic.empty() ? caps.hardware.rayDiagnostic
                : !caps.hardware.inlineRayQuery      ? "adapter or backend lacks inline ray queries"
                : !caps.hardware.rayShaderAvailable  ? "ray query shader not installed"
                                                     : "ray queries disabled at device creation";
        if (policy == RayPolicy::RequireHardware)
            return result;
    }
    result.execution = RayExecution::Cpu;
    result.hits.reserve(rays.size());
    for (const auto &ray : rays)
        result.hits.push_back(scene.intersect(ray));
    return result;
}
} // namespace shinkou::render
