#pragma once
#include "shinkou/render/ValidationResult.h"

#include "shinkou/render/PostProcess.h"
#include "shinkou/render/RenderScene.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace shinkou::render {

using RenderDescriptorValidationResult = ValidationResult<struct RenderDescriptorValidationTag>;

struct IblParameters {
    ResourceHandle irradianceTexture{};
    ResourceHandle prefilteredEnvironment{};
    ResourceHandle brdfLut{};
    float intensity{1.0f};
    float rotation{0.0f};
};

// Common prefix of MaterialParameters (b4) in ForwardCommon.hlsli.
struct alignas(16) ForwardMaterialParameters {
    math::Vec4 baseColor{}, emissiveMetallic{}, surface{}, ibl{}, flags{};
};
static_assert(sizeof(ForwardMaterialParameters) == 80);

// The factory supplies an opaque fragment shader for the active API and
// alpha coverage mode. It must follow the shared depth, fog and binding
// contract. Constants append whole float4 registers after the prefix.
struct ForwardMaterialProgram {
    using Factory = ShaderDesc (*)(BackendApi api, bool coverage);
    Factory fragment{};
    std::vector<math::Vec4> constants;
    // Opt in only when unmasked fragments always preserve rasterized depth
    // and coverage (no discard, sample mask or depth override).
    bool opaqueDepthCompatible{false};
    // Opt in to the private tile masks in ForwardCommon.hlsli. Other
    // programs retain the original structured buffer with just lights.
    bool tiledLights{false};
};

// The PBR model deliberately contains only shader-facing values and resource
// handles. It does not depend on a backend material object or a game scene.
struct BoxReflectionProbe {
    math::Vec3 center{};
    math::Vec3 halfSize{1,1,1};
    float blendDistance{.5f};
};
struct PbrMaterialDesc {
    std::string name;
    math::Vec4 baseColorFactor{1.0f, 1.0f, 1.0f, 1.0f};
    float metallic{0.0f};
    float roughness{1.0f};
    float normalScale{1.0f};
    float occlusionStrength{1.0f};
    math::Vec3 emissiveFactor{};
    float emissiveStrength{1.0f};
    float alphaCutoff{0.5f};
    bool alphaTest{false};
    bool doubleSided{false};
    ResourceHandle baseColorTexture{};
    ResourceHandle metallicRoughnessTexture{};
    ResourceHandle normalTexture{};
    ResourceHandle occlusionTexture{};
    ResourceHandle emissiveTexture{};
    IblParameters ibl{};
    bool castsShadow{true};
    bool visibleInRays{true};
    float indirectDiffuseScale{1.0f};
    // Read object transforms from a structured buffer for repeated geometry
    // in the forward and shadow passes. Motion vectors retain individual poses.
    bool instanced{false};
    // Extra layers opt into a separate shader. Zero weights keep the original fast path.
    float clearCoat{}, clearCoatRoughness{.1f};
    float anisotropy{}; // [-1,1], negative swaps the tangent and bitangent
    float subsurface{};
    math::Vec3 scatterColor{1,.36f,.18f};
    float thickness{.5f}; // [0, 1], world units normal to a transmitting sheet
    SurfaceBlend blend{SurfaceBlend::Opaque};
    float transmission{}, indexOfRefraction{1.5f};
    // Baked linear irradiance / pi. UV0 must have non-overlapping charts.
    ResourceHandle lightmap{};
    math::Vec4 lightmapScaleOffset{1,1,0,0};
    // Equirectangular specular atlas, equal-width horizontal cells.
    std::vector<BoxReflectionProbe> reflectionProbes;
    // Optional fabric lobe above the coat. RGB values are linear reflectances.
    float sheen{}, sheenRoughness{.5f};
    math::Vec3 sheenColor{1,1,1};
    // Beer-Lambert absorption coefficients per world unit, applied to transmission.
    math::Vec3 absorption{};
};

PbrMaterialDesc make_pbr_material(const struct PbrLightingParameters &parameters);
RenderDescriptorValidationResult validate_pbr_material(const PbrMaterialDesc &material);
RenderDescriptorValidationResult validate_light_component(const LightComponent &light);

struct PbrMeshVertex {
    math::Vec3 position{};
    math::Vec2 uv{};
    math::Vec3 normal{};
};

// Native programs and renderer resources for the shared metallic/roughness
// material model. Environment maps use equirectangular 2D textures, with
// prefiltered specular mip levels and a two-channel BRDF integration LUT.
class PbrMaterialLibrary {
    std::vector<ResourceHandle> owned_;
    ResourceHandle vertex_{}, fragment_{}, sampler_{}, white_{}, normal_{}, black_{};
    ResourceHandle instancedVertex_{}, instanceIdentity_{}, translationVertex_{};
    ResourceHandle scene_{}, object_{}, lights_{}, shadowFrame_{}, shadowPipeline_{};
    std::unordered_map<ForwardMaterialProgram::Factory, std::array<ResourceHandle, 2>> programs_;
    ResourceHandle maskedFragment_{}, coverageFragment_{};
    std::array<ResourceHandle, 4> depthPipelines_{};
    std::array<ResourceHandle, 4> instancedDepth_{}, translationDepth_{};
    std::array<ResourceHandle, 2> msaaDepthPipelines_{};
    std::array<ResourceHandle, 2> instancedMsaaDepth_{}, translationMsaaDepth_{};
    std::unordered_map<std::uint32_t, ResourceHandle> translatedPipelines_;
    std::unordered_map<std::uint32_t, unsigned> depthVariants_;
    std::unordered_map<std::uint32_t, ResourceHandle> surfacePipelines_;
    std::array<ResourceHandle, 3> surfaceFragments_{};
    std::string colorFormat_;
    unsigned samples_{1};
    std::string error_;

  public:
    bool initialize(Renderer &renderer, std::string colorFormat = "rgba16f",
                    unsigned anisotropy = 1, unsigned samples = 1);
    ResourceHandle create_material(Renderer &renderer, const PbrMaterialDesc &material,
                                   const ForwardMaterialProgram &program = {});
    void release(Renderer &renderer);
    const std::string &last_error() const noexcept {
        return error_;
    }
    // Single-sample opaque PBR only. Unrecognized programs use the depth-only SSR fallback.
    bool prepare_surface(Renderer &, ResourceHandle material);
    ResourceHandle surface_pipeline(ResourceHandle pipeline) const noexcept {
        const auto it = surfacePipelines_.find(pipeline.id);
        return it == surfacePipelines_.end() ? ResourceHandle{} : it->second;
    }
    ResourceHandle shadow_pipeline() const noexcept {
        return shadowPipeline_;
    }
    // An empty result leaves non-PBR materials on the caller's depth pipeline.
    ResourceHandle depth_pipeline(ResourceHandle material, bool &alphaTest) const noexcept;
    ResourceHandle instanced_depth_pipeline(ResourceHandle surface) const noexcept;
    ResourceHandle translation_depth_pipeline(ResourceHandle surface) const noexcept;
    ResourceHandle translated_pipeline(ResourceHandle pipeline) const noexcept {
        const auto it = translatedPipelines_.find(pipeline.id);
        return it == translatedPipelines_.end() ? ResourceHandle{} : it->second;
    }
    ResourceHandle instanced_prepass_pipeline(ResourceHandle material, unsigned samples) const noexcept;
    ResourceHandle msaa_depth_pipeline(ResourceHandle material, unsigned samples) const noexcept;
    bool casts_shadow(ResourceHandle material) const noexcept {
        const auto it = depthVariants_.find(material.id);
        return it==depthVariants_.end() || (it->second & 4u)==0;
    }
};

struct LightClusterDesc {
    std::uint32_t viewportWidth{1};
    std::uint32_t viewportHeight{1};
    std::uint32_t tileSize{16};
    std::uint32_t depthSlices{24};
    std::uint32_t maxLightsPerCluster{64};
    float nearPlane{0.05f};
    float farPlane{1000.0f};
    bool logarithmicDepth{true};
};

struct LightClusterGrid {
    std::uint32_t tilesX{0};
    std::uint32_t tilesY{0};
    std::uint32_t slices{0};
    std::uint64_t clusterCount{0};
};

RenderDescriptorValidationResult validate_light_cluster_desc(const LightClusterDesc &description);
LightClusterGrid make_light_cluster_grid(const LightClusterDesc &description);

struct LightClusterBuildResult {
    LightClusterGrid grid{};
    std::vector<std::uint32_t> directionalLightIndices;
    std::vector<std::uint32_t> clusterLightCounts;
    std::vector<std::uint32_t> clusterLightIndices;
    std::size_t pointLightCount{0};
    std::size_t spotLightCount{0};
    std::size_t rejectedLightCount{0};
    std::size_t overflowLightCount{0};
    RenderDescriptorValidationResult validation;

    bool valid() const noexcept {
        return validation.valid();
    }
};

// Produces a deterministic CPU-side cluster layout for validation, tooling,
// and upload preparation. A backend may replace the actual culling work with
// the scheduled compute pass without changing this data contract.
LightClusterBuildResult build_light_clusters(const LightClusterDesc &description,
                                             const RenderView &view,
                                             const std::vector<LightRenderItem> &lights);

struct ClusteredLightingDesc {
    LightClusterDesc grid{};
    ResourceHandle lightBuffer{};
    BufferDesc lightBufferDescription{};
    ResourceHandle depthTexture{};
    TextureDesc depthDescription{};
    ResourceHandle cullingPipeline{};
    PipelineDesc cullingPipelineDescription{};
    std::uint32_t lightSlot{0};
    std::uint32_t depthSlot{1};
    std::uint32_t clusterSlot{2};
    std::uint32_t indexSlot{3};
    std::uint32_t parameterSlot{4};
};

struct ClusteredLightingPlan {
    bool scheduled{false};
    std::size_t passIndex{static_cast<std::size_t>(-1)};
    ResourceHandle clusterBuffer{};
    ResourceHandle clusterIndexBuffer{};
    ResourceHandle parameterBuffer{};
    LightClusterBuildResult build;
    RenderDescriptorValidationResult validation;

    bool valid() const noexcept {
        return scheduled && validation.valid() && build.valid();
    }
};

class ClusteredForwardScheduler {
  public:
    static ClusteredLightingPlan schedule(RenderGraph &graph, const RenderScene &scene,
                                          const ClusteredLightingDesc &description);
};

} // namespace shinkou::render
