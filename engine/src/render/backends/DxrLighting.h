#pragma once
#include "shinkou/render/RayLighting.h"

namespace shinkou::render {
using RayMaterials = std::unordered_map<std::uint64_t, PbrMaterialDesc>;
class DxrLighting {
  public:
    virtual ~DxrLighting() = default;
    virtual bool belongs_to(const IRenderBackend &) const noexcept = 0;
    // Same-device producers can expose the padded RGBA16F pixel prefix as
    // uint2 elements. The trailer with counters and probes stays private.
    virtual unsigned output_pitch_pixels() const noexcept { return 0; }
    virtual bool create_output_view(IRenderBackend &, ResourceHandle, const BufferDesc &) {
        return false;
    }
    virtual void copy_to(IRenderBackend &, ResourceHandle) = 0;
    virtual void resolve_counters(RayLightingStats &) noexcept = 0;
    virtual bool render(Renderer &, const RenderScene &, const RayMaterials &, const RenderView &,
                        const RayLightingSettings &, unsigned width, unsigned height, TextureDesc &,
                        RayLightingStats &, std::string &, bool allowTransfer) = 0;
};
// Only backends that own a ray-capable graphics queue implement this seam.
struct NativeRayProvider {
    virtual ~NativeRayProvider() = default;
    virtual std::shared_ptr<DxrLighting> create_ray_lighting() = 0;
};
std::shared_ptr<DxrLighting> create_dxr_lighting(Renderer &, std::string &error);
} // namespace shinkou::render
