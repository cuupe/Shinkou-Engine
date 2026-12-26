#pragma once
#include "shinkou/render/GpuFeatures.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <memory>

namespace shinkou::render {
class DxrLighting;
struct OfflineSurface;
struct RayLightingSettings {
    bool reflections{}, globalIllumination{}, denoise{true};
    RayPolicy policy{RayPolicy::RequireHardware};
    unsigned maxDimension{256}, samples{1};
    float maxDistance{100.f}, bias{0.001f};
    float reflectionStrength{1.f}, indirectStrength{1.f};
    math::Vec3 environment{0.12f, 0.16f, 0.24f};
    // Legacy spelling retained for callers using DXR. Both switches select
    // the native inline ray kernel of the current backend.
    bool realtimeDxr{};
    float localSpecularStrength{.5f};
    // A positive half extent fixes the irradiance field in world space.
    // Zero fits it to the ray-visible geometry.
    math::Vec3 probeCenter{}, probeHalfExtent{};
    bool realtimeHardware{};
    bool uses_realtime() const noexcept { return realtimeHardware || realtimeDxr; }
    bool enabled() const noexcept {
        return reflections || globalIllumination;
    }
};
struct RayLightingStats {
    RayExecution execution{};
    unsigned primary{}, reflections{}, indirect{}, hits{}, triangles{};
    bool filtered{};
    std::string diagnostic;
    unsigned visibility{};
    bool gpuTransfer{};
    bool reusedGeometry{}; // Retained ray inputs skipped triangle extraction and packing.
    bool reusedIrradiance{}; // Retained world-space probes. indirect counts only new rays.
    unsigned dynamicTriangles{};
    bool reusedStaticBlas{}; // Updated only the moving part of a split scene.
};
// The reference integrator shares a shading model across CPU, DXR and Vulkan.
// Both paths output linear HDR with camera depth in A.
class RayLighting {
    std::shared_ptr<DxrLighting> realtime_;
    struct ReferenceScene;
    std::shared_ptr<ReferenceScene> reference_;
    std::unordered_map<std::uint64_t, PbrMaterialDesc> materials_;
    mutable RayLightingStats stats_;

  public:
    bool prepare_hardware(Renderer &, std::string &error);
    bool prepare_dxr(Renderer &r, std::string &error) { return prepare_hardware(r, error); }
    static bool validate(const RayLightingSettings &s, std::string &error);
    void set_material(ResourceHandle id, const PbrMaterialDesc &material) {
        materials_[id.id] = material;
    }
    // Explicit CPU capture from extract() or RasterExtraction::rayScene.
    // Uses registered opaque material factors only, without texture sampling.
    // Reuse geometry to retain an unchanged BVH. Failure preserves both outputs.
    bool snapshot_offline(const Renderer &, const RenderScene &, RayScene &geometry,
                          std::vector<OfflineSurface> &surfaces, std::string &error) const;
    const RayLightingStats &stats() const noexcept;
    bool render(Renderer &, const RenderScene &, const RenderView &, const RayLightingSettings &,
                unsigned width, unsigned height, unsigned frame, TextureDesc &output,
                std::string &error, std::shared_ptr<DxrLighting> *graphTransfer = nullptr);
};
} // namespace shinkou::render
