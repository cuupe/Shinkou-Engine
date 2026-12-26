#pragma once

#include "shinkou/render/PbrRenderPipeline.h"

namespace shinkou::render {
// Supply world-space positions and normals. Zero normals use the face normal.
// UV0 on receivers must already be packed into a non-overlapping [0,1] atlas.
// Shadow-only geometry does not need UVs.
struct LightmapTriangle {
    PbrMeshVertex a{}, b{}, c{};
    bool receivesLight{true};
    bool castsShadow{true};
};

struct LightmapBakeSettings {
    std::uint32_t width{256}, height{256}, padding{2};
    float shadowBias{.001f}; // minimum shadow ray distance in world units
    math::Vec3 ambientIrradiance{};
    // Cosine-weighted hemisphere rays per covered sample. Zero disables AO.
    std::uint32_t aoSamples{}; // 1..1024 when enabled
    float aoDistance{1.f}; // world units, greater than shadowBias
    std::uint32_t coverageSamples{1}; // 1 center or 4 subtexels
};

struct LightmapBakeStats {
    std::uint32_t coveredTexels{}, paddedTexels{}, unsampledTriangles{};
    std::uint64_t shadowRays{}, occludedRays{};
    std::uint64_t coveredSamples{}, aoRays{}, occludedAoRays{};
};

// Synchronous CPU direct lighting. Produces linear irradiance / pi in RGBA16F
// for PbrMaterialDesc::lightmap. Failure leaves the previous texture and stats
// untouched. Lights with castsShadow set use opaque two-sided shadow queries.
// Optional AO attenuates ambientIrradiance only, leaving direct light intact.
bool bake_lightmap(const std::vector<LightmapTriangle> &triangles,
                   const std::vector<LightRenderItem> &lights,
                   const LightmapBakeSettings &settings, TextureDesc &output,
                   std::string &error, LightmapBakeStats *stats = nullptr);

// Standalone linear RGBA8 visibility for PbrMaterialDesc::occlusionTexture.
// Requires aoSamples > 0. White is unoccluded, alpha marks chart coverage.
bool bake_occlusion_map(const std::vector<LightmapTriangle> &triangles,
                        const LightmapBakeSettings &settings, TextureDesc &output,
                        std::string &error, LightmapBakeStats *stats = nullptr);
} // namespace shinkou::render
