#pragma once

#include "shinkou/render/GpuFeatures.h"
#include "shinkou/render/RenderScene.h"
#include <iosfwd>

namespace shinkou::jobs { class JobSystem; }

namespace shinkou::render {
// Two-sided, opaque Lambertian materials in scene-linear RGB.
struct OfflineSurface {
    math::Vec3 albedo{.8f, .8f, .8f};
    math::Vec3 emission{};
};

struct OfflineRenderSettings {
    unsigned width{640}, height{360}, samplesPerPixel{8};
    unsigned diffuseBounces{1}; // 0 evaluates only visible emitters and analytical lights
    std::uint32_t seed{1};
    math::Vec3 environment{}; // uniform radiance on ray misses
    float rayBias{.0001f}; // minimum secondary ray distance in world units
    bool denoise{true};
    // Perspective thin lens, in world units. Radius zero keeps pinhole rays.
    float apertureRadius{};
    float focusDistance{1.f}; // positive distance from the eye along the optical axis
};

struct OfflineFrame {
    unsigned width{}, height{};
    // Top-left first. Radiance has no exposure, display transform or clipping.
    std::vector<math::Vec3> radiance;
    // Guides from the nearest primary hit. Background pixels have depth zero.
    std::vector<math::Vec3> normal;
    std::vector<float> depth;
};

struct OfflineRenderStats {
    std::uint64_t primaryRays{}, secondaryRays{}, shadowRays{}, occludedRays{};
    std::uint64_t filteredPixels{};
};

// Synchronous CPU snapshot. Provide one material, one per triangle in RayScene
// order, or none for the default. Workers are optional and never retained.
// Failure leaves frame and stats unchanged.
bool render_offline(const RayScene &, const RenderView &, const std::vector<OfflineSurface> &,
                    const std::vector<LightRenderItem> &, const OfflineRenderSettings &,
                    OfflineFrame &frame, std::string &error, OfflineRenderStats *stats = nullptr,
                    jobs::JobSystem *workers = nullptr);

// Portable FloatMap, RGB float32. Open file streams in binary mode.
bool write_offline_pfm(std::ostream &, const OfflineFrame &, std::string &error);
} // namespace shinkou::render
