#pragma once
#include "shinkou/render/RenderTypes.h"
#include <array>
#include <memory>

namespace shinkou::render {
enum class GpuVendor { Any, Nvidia, AMD, Intel, Microsoft, Other };
GpuVendor gpu_vendor(std::uint32_t pciId) noexcept;
const char *to_string(GpuVendor vendor) noexcept;

// Zero is a wildcard. A LUID identifies an adapter across APIs within this Windows boot.
struct AdapterFilter {
    GpuVendor vendor{GpuVendor::Any};
    std::uint32_t deviceId{};
    std::uint64_t luid{};
    bool specified() const noexcept {
        return vendor != GpuVendor::Any || deviceId || luid;
    }
    bool matches(std::uint32_t vendorId, std::uint32_t device, std::uint64_t id) const noexcept {
        return (vendor == GpuVendor::Any || vendor == gpu_vendor(vendorId)) &&
               (!deviceId || deviceId == device) && (!luid || luid == id);
    }
};
struct GpuAdapter {
    std::string name;
    std::uint32_t vendorId{}, deviceId{};
    std::uint64_t luid{}, dedicatedBytes{}, sharedBytes{};
    bool software{};
    GpuVendor vendor() const noexcept {
        return gpu_vendor(vendorId);
    }
};
std::vector<GpuAdapter> enumerate_windows_adapters();

enum class RayTracingApi { None, DXR11, VulkanRayQuery };
struct HardwareFeatures {
    GpuAdapter adapter;
    unsigned dxrTier{};     // 0, 10, 11
    unsigned shaderModel{}; // D3D12 highest reported model tested, e.g. 65
    bool accelerationStructure{}, inlineRayQuery{}, rayPipeline{}, rayShaderAvailable{};
    RayTracingApi rayApi{RayTracingApi::None};
    std::string rayDiagnostic;
    std::uint32_t colorSamples{1}, depthSamples{1}; // bit masks for RGBA16F and scene depth
    bool fsrRuntime{}, xessRuntime{}; // Installed, pending SDK initialization on this device.
    unsigned maxAnisotropy{1};
    // Supported 2D attachment sample counts. Color requires hardware resolve.
    std::array<unsigned, static_cast<unsigned>(TextureFormat::RG16Float) + 1> sampleMasks{};
    unsigned sample_mask(TextureFormat format) const noexcept {
        const auto i = static_cast<unsigned>(format);
        return i < sampleMasks.size() ? sampleMasks[i] : 0u;
    }
    bool supports_msaa(unsigned count) const noexcept {
        return (count == 2 || count == 4 || count == 8) && (colorSamples & depthSamples & count);
    }
};

enum class AntiAliasing { Default, Off, FXAA, SMAA, MSAA, SSAA, TAA, DLAA, DLSS, TAAU, FSR, XeSS };
enum class UpscaleQuality { NativeAA, Quality, Balanced, Performance, UltraPerformance };
const char *to_string(AntiAliasing mode) noexcept;
struct AntiAliasingSettings {
    AntiAliasing mode{AntiAliasing::Default};
    unsigned samples{4};         // MSAA samples per pixel
    float supersampleScale{2.f}; // SSAA linear scale
    bool allowFallback{true};
    float fxaaThreshold{0.125f};
    float fxaaMinThreshold{0.0312f};
    float smaaThreshold{0.1f};
    UpscaleQuality quality{UpscaleQuality::Quality};
};
struct AntiAliasingSelection {
    AntiAliasing requested{}, active{};
    unsigned samples{1};
    float scale{1.f};
    std::string reason;
};
bool select_anti_aliasing(const AntiAliasingSettings &, const HardwareFeatures &,
                          bool dlssAvailable, float renderScale, AntiAliasingSelection &);

enum class RayPolicy { RequireHardware, PreferHardware, Cpu };
enum class RayExecution { None, Cpu, DXR11, VulkanRayQuery };
struct TraceRay {
    std::array<float, 3> origin{};
    float tMin{0.001f};
    std::array<float, 3> direction{0, 0, 1};
    float tMax{1.e6f};
};
struct RayHit {
    float t{-1}, u{}, v{};
    std::uint32_t triangle{UINT32_MAX};
    bool hit() const noexcept {
        return triangle != UINT32_MAX;
    }
};
struct RayTriangle {
    std::array<float, 3> a{}, b{}, c{};
};
static_assert(sizeof(TraceRay) == 32 && sizeof(RayHit) == 16 && sizeof(RayTriangle) == 36);
struct RayResults {
    RayExecution execution{RayExecution::None};
    std::vector<RayHit> hits;
    std::string diagnostic;
    explicit operator bool() const noexcept {
        return execution != RayExecution::None;
    }
};
// World-space opaque triangles. Immutable snapshots may be shared across renderers.
class RayScene {
    struct Data;
    std::shared_ptr<const Data> data_;

  public:
    bool build(std::vector<RayTriangle> triangles, std::string &error);
    const std::vector<RayTriangle> &triangles() const noexcept;
    std::uint64_t revision() const noexcept;
    RayHit intersect(const TraceRay &) const noexcept;
};
} // namespace shinkou::render
