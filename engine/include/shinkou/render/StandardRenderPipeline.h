#pragma once

#include "shinkou/render/BuiltinRenderFeatures.h"
#include "shinkou/render/MotionVectorRenderer.h"
#include "shinkou/render/RayLighting.h"
#include "shinkou/render/SkinningRenderer.h"

namespace shinkou::render {
struct StandardRenderPipelineDesc {
    std::uint32_t width{1280}, height{720};
    std::string presentationFormat{"bgra8"};
    ShadowSettings shadows{};
    bool ssao{true}, ssr{true}, taa{true}, bloom{true}, exposure{true};
    std::vector<PostProcessStageDesc> imageParameters;
    bool depthPrepass{true};
    bool motionVectors{true};
    bool temporalJitter{true};
    bool motionBlur{false};
    ExposureStageParameters exposureParameters{1.0f, 1.5f};
    std::vector<RenderPipelineStage> stages;
    std::vector<RenderFeatureGraphExecutor> executors;
    SkySettings sky;
    float renderScale{1.0f};
    unsigned anisotropy{1};
    DlssMode dlss{DlssMode::Off};
    DisplaySettings display{};
    // Override the swapchain only for explicit FP16 display-test targets.
    std::optional<DisplayEncoding> offscreenEncoding;
    AntiAliasingSettings antiAliasing{};
    RayLightingSettings rayLighting{};
    DynamicResolutionSettings dynamicResolution{};
    // Filter shader and cutout edges in the existing presentation pass.
    bool fxaaAfterMsaa{false};
    bool smaaAfterMsaa{false};
    // Standard opaque graph only. Keep the inline forward path for custom graphs.
    bool halfResolutionFog{false};

    bool valid_dynamic_resolution() const noexcept {
        const auto mode = antiAliasing.mode;
        const bool compatible = mode == AntiAliasing::Off || mode == AntiAliasing::FXAA ||
                                mode == AntiAliasing::SMAA || mode == AntiAliasing::TAA ||
                                mode == AntiAliasing::TAAU ||
                                (mode == AntiAliasing::Default && dlss == DlssMode::Off);
        return dynamicResolution.valid(renderScale) &&
               (!dynamicResolution.enabled || (compatible && stages.empty()));
    }
};

enum class QualityPreset { Low, Medium, High, Ultra };
StandardRenderPipelineDesc quality_preset(QualityPreset preset);

// A complete forward/HDR/image/presentation path. Custom passes can instead
// compose the same libraries directly through RenderFeatureGraphBuilder.
class StandardRenderPipeline {
    StandardRenderPipelineDesc description_;
    PbrMaterialLibrary materials_;
    RayLighting lighting_;
    bool rayLightingActive_{true};
    BuiltinRenderFeatures images_;
    TemporalRenderHistory history_;
    TemporalRenderHistory exposureHistory_;
    ForwardRenderer forward_;
    MotionVectorRenderer motion_;
    SkinningRenderer skinning_;
    RenderScene worldScene_;
    SkyRenderer sky_;
    ResourceHandle color_{}, depth_{}, shadow_{}, motionVectors_{};
    TextureDesc colorDescription_{}, depthDescription_{}, shadowDescription_{},
        motionDescription_{};
    math::Mat4 previousViewProjection_{math::Mat4::Identity()};
    bool pending_{false}, initialized_{false}, discardPendingHistory_{false};
    bool targetsDirty_{false}, previousFrameValid_{false};
    DynamicResolutionController resolution_;
    bool resize_targets(Renderer &, std::uint32_t width, std::uint32_t height, float scale);
    void invalidate_image_history();
    math::Mat4 pendingViewProjection_{math::Mat4::Identity()};
    struct ViewIdentity {
        std::uint64_t world{};
        ObjectId cameraObject{};
        Entity camera{};
        bool available{}, orthographic{};
        bool operator!=(const ViewIdentity &other) const noexcept {
            return world != other.world || cameraObject != other.cameraObject ||
                   camera != other.camera || available != other.available ||
                   orthographic != other.orthographic;
        }
    } previousView_, pendingView_;
    struct ObjectHistory {
        math::Mat4 transform;
        std::uint32_t vertex, index, material, firstIndex, indexCount;
        std::int32_t vertexOffset;
        bool skinned;
        std::uint32_t frame;
    };
    std::unordered_map<Entity, ObjectHistory, EntityHash> previousObjects_, pendingObjects_;
    const math::Mat4 *previous_transform(const MeshRenderItem &) const noexcept;
    void stage_objects(const RenderScene &);
    std::uint32_t jitterFrame_{0};
    math::Vec2 previousJitter_{}, pendingJitter_{};
    DisplayEncoding encoding_{DisplayEncoding::SDR};
    bool dlssActive_{false}, vendorActive_{false};
    bool upscaling() const noexcept { return dlssActive_ || vendorActive_; }
    AntiAliasingSelection aa_;
    ResourceHandle msColor_{}, msDepth_{};
    TextureDesc msColorDesc_{}, msDepthDesc_{};
    std::uint64_t deviceGeneration_{};
    RenderFeatureGraphPlan plan_;
    std::string error_;

  public:
    StandardRenderPipeline() = default;
    StandardRenderPipeline(const StandardRenderPipeline &) = delete;
    StandardRenderPipeline &operator=(const StandardRenderPipeline &) = delete;
    bool initialize(Renderer &renderer, const StandardRenderPipelineDesc &description = {});
    bool resize(Renderer &renderer, std::uint32_t width, std::uint32_t height);
    ResourceHandle create_material(Renderer &renderer, const PbrMaterialDesc &material,
                                   const ForwardMaterialProgram &program = {});
    bool build(Renderer &renderer, const RenderScene &scene, ResourceHandle presentationTarget = {},
               float deltaSeconds = 1.0f / 60.0f);
    SkinningRenderer &skinning() noexcept { return skinning_; }
    bool build_world(Renderer &, const World &, ResourceHandle presentationTarget = {},
                     float deltaSeconds = 1.0f / 60.0f, const RenderView *overrideView = nullptr);
    // Call once after submitting the built graph. Failed frames never enter
    // temporal feedback. Switching world, camera or projection type cuts history.
    // Signal cuts on the same camera (including anonymous views) via invalidate_history().
    void complete_frame(bool submitted);
    void invalidate_history();
    bool set_stages(std::vector<RenderPipelineStage> stages,
                    std::vector<RenderFeatureGraphExecutor> executors = {});
    bool set_sky(const SkySettings &settings);
    // Live intensity changes keep geometry, temporal history and RT structures.
    bool set_bloom_intensity(float intensity);
    bool set_ray_intensities(float reflection, float specular, float indirect);
    void release(Renderer &renderer);
    const AntiAliasingSelection &anti_aliasing() const noexcept { return aa_; }
    const RayLightingStats &ray_lighting_stats() const noexcept { return lighting_.stats(); }
    // Toggle an already configured pass without recreating scene materials.
    void set_ray_lighting_active(bool active) noexcept { rayLightingActive_ = active; }
    bool dlss_active() const noexcept {
        return dlssActive_;
    }
    std::uint32_t render_width() const noexcept {
        return colorDescription_.width;
    }
    std::uint32_t render_height() const noexcept {
        return colorDescription_.height;
    }
    ResourceHandle scene_color() const noexcept {
        return color_;
    }
    ResourceHandle scene_depth() const noexcept {
        return depth_;
    }
    // Empty when the active stage list does not produce motion.
    ResourceHandle motion_vectors() const noexcept {
        return motionVectors_;
    }
    const RenderFeatureGraphPlan &last_plan() const noexcept {
        return plan_;
    }
    const std::string &last_error() const noexcept {
        return error_;
    }
};
} // namespace shinkou::render
