#include "shinkou/render/StandardRenderPipeline.h"
#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>

namespace shinkou::render {
namespace {
using Stage = RenderFeatureGraphStage;
float halton(std::uint32_t index, std::uint32_t base) {
    float value = 0, fraction = 1;
    while (index) {
        fraction /= base;
        value += fraction * (index % base);
        index /= base;
    }
    return value;
}
bool contains(const std::vector<RenderPipelineStage> &stages, Stage kind) {
    return std::any_of(stages.begin(), stages.end(),
                       [&](const auto &node) { return node.stage == kind && node.enabled; });
}
PostProcessStageDesc &configure(std::vector<PostProcessStageDesc> &stages,
                                PostProcessStageKind kind) {
    auto found = std::find_if(stages.begin(), stages.end(),
                              [&](const auto &value) { return value.kind == kind; });
    if (found == stages.end()) {
        stages.emplace_back();
        found = std::prev(stages.end());
        found->kind = kind;
    }
    return *found;
}
} // namespace

StandardRenderPipelineDesc quality_preset(QualityPreset preset) {
    StandardRenderPipelineDesc result;
    result.anisotropy = preset == QualityPreset::Ultra    ? 16
                        : preset == QualityPreset::High   ? 8
                        : preset == QualityPreset::Medium ? 4
                                                          : 1;
    const auto add = [&](PostProcessStageKind kind, PostProcessStageParameters parameters) {
        auto &stage = configure(result.imageParameters, kind);
        stage.parameters = parameters;
    };
    if (preset == QualityPreset::Low) {
        result.renderScale = 0.7f;
        result.ssao = result.ssr = result.bloom = result.shadows.enabled = false;
        result.depthPrepass = false;
        result.display.sharpness = 0.3f;
    } else if (preset == QualityPreset::Medium) {
        result.renderScale = 0.85f;
        result.ssr = false;
        result.shadows.atlasSize = 1024;
        result.shadows.cascadeCount = 2;
        result.display.sharpness = 0.2f;
        add(PostProcessStageKind::SSAO, SsaoStageParameters{0.5f, 1, 0.025f, 8});
        add(PostProcessStageKind::Bloom, BloomStageParameters{1, 0.5f, 0.8f, 3});
    } else if (preset == QualityPreset::Ultra) {
        result.shadows.atlasSize = 4096;
        add(PostProcessStageKind::SSAO, SsaoStageParameters{0.5f, 1, 0.025f, 32});
        add(PostProcessStageKind::SSR, SsrStageParameters{75, 0.1f, 0.75f, 128});
        add(PostProcessStageKind::Bloom, BloomStageParameters{1, 0.5f, 0.8f, 6});
    }
    return result;
}

bool StandardRenderPipeline::initialize(Renderer &renderer,
                                        const StandardRenderPipelineDesc &description) {
    release(renderer);
    error_.clear();
    description_ = description;
    rayLightingActive_ = true;
    if (!description.valid_dynamic_resolution()) {
        error_ = "invalid dynamic resolution settings or incompatible AA/stages";
        return false;
    }
    if (description.stages.empty() && description.motionBlur && !description.motionVectors) {
        error_ = "standard motion blur requires motion vectors";
        return false;
    }
    if (!RayLighting::validate(description.rayLighting, error_))
        return false;
    if (description.rayLighting.enabled() && !description.stages.empty()) {
        error_ = "use RayLighting::render to integrate ray lighting in custom stages";
        return false;
    }
    if (description.rayLighting.enabled() && description.rayLighting.uses_realtime()) {
        if (!lighting_.prepare_hardware(renderer, error_))
            return false;
    } else if (description.rayLighting.enabled() &&
        description.rayLighting.policy == RayPolicy::RequireHardware &&
        !renderer.capabilities().supportsRayTracing) {
        error_ = "ray lighting requires an enabled hardware ray query device";
        return false;
    }
    const auto caps = renderer.capabilities();
    encoding_ = description.offscreenEncoding.value_or(caps.displayEncoding);
    if (encoding_ == DisplayEncoding::HDR10 && !description.offscreenEncoding)
        description_.presentationFormat = "rgb10a2";
    else if (encoding_ != DisplayEncoding::SDR)
        description_.presentationFormat = "rgba16f";
    else if (!description.offscreenEncoding && caps.rgbaPresentation &&
             description_.presentationFormat == "bgra8")
        description_.presentationFormat = "rgba8";
    if (!(description.renderScale >= 0.25f && description.renderScale <= 2.0f) ||
        static_cast<unsigned>(description.dlss) > static_cast<unsigned>(DlssMode::DLSS5Reserved)) {
        error_ = "invalid render scale or DLSS mode";
        return false;
    }
    if (!caps.supportsCompute) {
        description_.exposureParameters.metering = ExposureMetering::LogAverage;
        for (auto &stage : description_.imageParameters)
            if (auto *exposure = std::get_if<ExposureStageParameters>(&stage.parameters))
                exposure->metering = ExposureMetering::LogAverage;
    }
    if (!validate_sky_settings(description.sky, error_))
        return false;
    const auto &shadows = description.shadows;
    if (shadows.enabled &&
        (!shadows.atlasSize || shadows.cascadeCount < 1 || shadows.cascadeCount > 8 ||
         !std::isfinite(shadows.maxDistance) || shadows.maxDistance <= 0 ||
         !std::isfinite(shadows.bias) || shadows.bias < 0)) {
        error_ = "invalid standard pipeline shadow settings";
        return false;
    }
    auto aa = description.antiAliasing;
    using Mode = AntiAliasing;
    const bool legacy = aa.mode == Mode::Default;
    if (legacy)
        aa.mode = description.dlss == DlssMode::DLAA ? Mode::DLAA
                  : description.dlss >= DlssMode::Quality &&
                          description.dlss <= DlssMode::UltraPerformance
                      ? Mode::DLSS
                  : description.taa ? Mode::TAA
                                    : Mode::Off;
    if (!select_anti_aliasing(aa, caps.hardware,
                              caps.supportsDlss && description.motionVectors &&
                                  description.stages.empty(),
                              description.renderScale, aa_)) {
        error_ = aa_.reason;
        return false;
    }
    if (aa_.active == Mode::MSAA && !description.stages.empty()) {
        error_ = "custom MSAA graphs must supply their own resolve";
        return false;
    }
    if (!legacy) {
        description_.taa = aa.mode == Mode::TAA || aa.mode == Mode::TAAU || aa.mode == Mode::DLAA ||
                           aa.mode == Mode::DLSS || aa.mode == Mode::FSR || aa.mode == Mode::XeSS;
        description_.dlss = aa.mode == Mode::DLAA ? DlssMode::DLAA
                            : aa.mode == Mode::DLSS
                                ? (description.dlss >= DlssMode::Quality &&
                                           description.dlss <= DlssMode::UltraPerformance
                                       ? description.dlss
                                       : DlssMode::Quality)
                                : DlssMode::Off;
    }
    description_.renderScale = aa_.scale;
    aa.mode = aa_.active;
    if (aa_.active == Mode::MSAA) {
        if (description_.smaaAfterMsaa) aa.mode = Mode::SMAA;
        else if (description_.fxaaAfterMsaa) aa.mode = Mode::FXAA;
    }
    if (!materials_.initialize(renderer, "rgba16f", description.anisotropy, aa_.samples) ||
        !images_.initialize(renderer, description_.presentationFormat, encoding_, aa) ||
        !motion_.initialize(renderer) || !sky_.initialize(renderer, "rgba16f", aa_.samples)) {
        error_ = materials_.last_error() + images_.last_error() + motion_.last_error() +
                 sky_.last_error();
        release(renderer);
        return false;
    }
    if (!resize(renderer, description.width, description.height)) {
        if (error_.empty())
            error_ = renderer.last_error();
        release(renderer);
        return false;
    }
    // RayLighting currently consumes retained triangle data before graph execution.
    skinning_.requireCpuVertices_ = description_.rayLighting.enabled();
    initialized_ = true;
    return true;
}

bool StandardRenderPipeline::resize(Renderer &renderer, std::uint32_t width, std::uint32_t height) {
    const bool changed = width != description_.width || height != description_.height ||
                         deviceGeneration_ != renderer.device_generation();
    const float scale =
        description_.dynamicResolution.enabled && !changed ? aa_.scale : description_.renderScale;
    if (!resize_targets(renderer, width, height, scale))
        return false;
    if (changed)
        resolution_ = {};
    return true;
}

bool StandardRenderPipeline::resize_targets(Renderer &renderer, std::uint32_t width,
                                            std::uint32_t height, float scale) {
    error_.clear();
    if (pending_) {
        error_ = "complete the pending frame before resizing";
        return false;
    }
    if (!width || !height || width > 16384 || height > 16384) {
        error_ = "invalid standard pipeline viewport";
        return false;
    }
    if (color_ && !targetsDirty_ && width == description_.width && height == description_.height &&
        (!description_.dynamicResolution.enabled || scale == aa_.scale) &&
        deviceGeneration_ == renderer.device_generation() &&
        (!dlssActive_ || renderer.capabilities().supportsDlss))
        return true;
    const auto scaled = [&](std::uint32_t pixels) {
        return std::max(1u, static_cast<std::uint32_t>(std::round(pixels * scale)));
    };
    std::uint32_t w = 0, h = 0;
    const bool dlss = description_.dlss != DlssMode::Off &&
                      description_.dlss != DlssMode::DLSS5Reserved && description_.stages.empty() &&
                      description_.motionVectors && renderer.capabilities().supportsDlss &&
                      renderer.dlss_resolution(description_.dlss, width, height, w, h) && w && h &&
                      w <= width && h <= height;
    if (!dlss && (aa_.requested == AntiAliasing::DLSS || aa_.requested == AntiAliasing::DLAA) &&
        !description_.antiAliasing.allowFallback) {
        error_ = "requested NGX mode or resolution unavailable";
        return false;
    }
    const bool external = aa_.requested == AntiAliasing::FSR || aa_.requested == AntiAliasing::XeSS;
    std::string diagnostic;
    const bool vendor = external && description_.stages.empty() && description_.motionVectors &&
                        renderer.prepare_upscaler(aa_.requested, description_.antiAliasing.quality,
                                                  width, height, w, h, diagnostic) &&
                        w && h && w <= width && h <= height;
    if (external && !vendor) {
        if (diagnostic.empty())
            diagnostic =
                "vendor upscaling requires standard stages, valid dimensions and motion vectors";
        if (!description_.antiAliasing.allowFallback) {
            error_ = diagnostic;
            return false;
        }
    }
    if (!dlss && !vendor) {
        w = scaled(width);
        h = scaled(height);
    }
    if (w > 16384 || h > 16384) {
        error_ = "scaled scene exceeds maximum texture size";
        return false;
    }
    TextureDesc color;
    color.width = w;
    color.height = h;
    color.format = "rgba16f";
    color.hdr = true;
    color.renderTarget = true;
    TextureDesc depth;
    depth.width = w;
    depth.height = h;
    depth.format = "d24s8";
    TextureDesc shadow = depth;
    shadow.width = shadow.height = description_.shadows.atlasSize;
    const bool standard = description_.stages.empty();
    const bool needShadow = description_.shadows.enabled &&
                            (standard || contains(description_.stages, Stage::ShadowCascades));
    const bool needHistory = !dlss && !vendor && description_.taa &&
                             (standard || contains(description_.stages, Stage::TAA));
    const bool needMotion = standard
                                ? description_.motionVectors &&
                                      (needHistory || dlss || vendor || description_.motionBlur)
                                : contains(description_.stages, Stage::MotionVectors);
    const bool sameSize = color_ && w == colorDescription_.width && h == colorDescription_.height;
    const auto nextColor = sameSize ? color_ : renderer.create_texture(color);
    const auto nextDepth = sameSize ? depth_ : renderer.create_depth_stencil(depth);
    const auto nextShadow = !needShadow ? ResourceHandle{}
                            : shadow_   ? shadow_
                                        : renderer.create_depth_stencil(shadow);
    const bool taau = aa_.active == AntiAliasing::TAAU;
    const auto nextMotion = !needMotion                  ? ResourceHandle{}
                            : sameSize && motionVectors_ ? motionVectors_
                                                         : renderer.create_texture(color);
    auto mc = color, md = depth;
    mc.sampleCount = md.sampleCount = aa_.samples;
    const auto nextMsColor = sameSize          ? msColor_
                             : aa_.samples > 1 ? renderer.create_texture(mc)
                                               : ResourceHandle{};
    const auto nextMsDepth = sameSize          ? msDepth_
                             : aa_.samples > 1 ? renderer.create_depth_stencil(md)
                                               : ResourceHandle{};
    // Destroy only the replaced side. An unchanged atlas or an existing target
    // reused during stage reconfiguration must survive both commit and rollback.
    const auto retire = [&](bool commit) {
        const auto replace = [&](ResourceHandle old, ResourceHandle next) {
            const auto discarded = commit ? old : next;
            if (discarded && old.id != next.id)
                renderer.destroy_resource(discarded);
        };
        replace(color_, nextColor);
        replace(depth_, nextDepth);
        replace(shadow_, nextShadow);
        replace(motionVectors_, nextMotion);
        replace(msColor_, nextMsColor);
        replace(msDepth_, nextMsDepth);
    };
    if (!nextColor || !nextDepth || (needMotion && !nextMotion) || (needShadow && !nextShadow) ||
        (aa_.samples > 1 && (!nextMsColor || !nextMsDepth)) ||
        (needHistory && !history_.resize(renderer, taau ? width : w, taau ? height : h))) {
        error_ = "standard pipeline target allocation failed: " + renderer.last_error();
        retire(false);
        return false;
    }
    retire(true);
    if (!needHistory)
        history_.release(renderer);
    if (!description_.exposure || (!standard && !contains(description_.stages, Stage::Exposure)))
        exposureHistory_.release(renderer);
    const bool scaleOnly = description_.dynamicResolution.enabled && color_ && !targetsDirty_ &&
                           width == description_.width && height == description_.height &&
                           deviceGeneration_ == renderer.device_generation();
    targetsDirty_ = false;
    if (description_.dynamicResolution.enabled)
        aa_.scale = scale;
    deviceGeneration_ = renderer.device_generation();
    msColor_ = nextMsColor;
    msDepth_ = nextMsDepth;
    msColorDesc_ = mc;
    msDepthDesc_ = md;
    dlssActive_ = dlss;
    vendorActive_ = vendor;
    if (external) {
        aa_.scale = float(w) / width;
        aa_.active = vendor ? aa_.requested : AntiAliasing::TAA;
        aa_.reason = diagnostic;
    }
    if (aa_.requested == AntiAliasing::DLSS || aa_.requested == AntiAliasing::DLAA) {
        aa_.scale = float(w) / width;
        aa_.active = dlss               ? aa_.requested
                     : description_.taa ? AntiAliasing::TAA
                                        : AntiAliasing::Off;
        aa_.reason = dlss ? "" : "NGX unavailable for the requested device, stages or dimensions";
    }
    color_ = nextColor;
    depth_ = nextDepth;
    shadow_ = nextShadow;
    motionVectors_ = nextMotion;
    colorDescription_ = motionDescription_ = color;
    depthDescription_ = depth;
    shadowDescription_ = shadow;
    description_.width = width;
    description_.height = height;
    // Adapted exposure is one scalar, independent of internal target dimensions.
    if (!scaleOnly)
        invalidate_history();
    else if (!sameSize)
        invalidate_image_history();
    return true;
}
bool StandardRenderPipeline::set_bloom_intensity(float intensity) {
    if (!initialized_ || pending_ || !description_.bloom || !std::isfinite(intensity) || intensity < 0)
        return false;
    auto &stage = configure(description_.imageParameters, PostProcessStageKind::Bloom);
    if (std::holds_alternative<std::monostate>(stage.parameters))
        stage.parameters = BloomStageParameters{};
    auto *bloom = std::get_if<BloomStageParameters>(&stage.parameters);
    if (!bloom) return false;
    bloom->intensity = intensity;
    return true;
}

bool StandardRenderPipeline::set_ray_intensities(float reflection, float specular, float indirect) {
    if (!initialized_ || pending_ || !description_.rayLighting.enabled()) return false;
    for (float v : {reflection, specular, indirect})
        if (!std::isfinite(v) || v < 0) return false;
    auto &rt = description_.rayLighting;
    rt.reflectionStrength = reflection;
    rt.localSpecularStrength = specular;
    rt.indirectStrength = indirect;
    return true;
}

ResourceHandle StandardRenderPipeline::create_material(Renderer &renderer,
                                                       const PbrMaterialDesc &material,
                                                       const ForwardMaterialProgram &program) {
    const auto handle = materials_.create_material(renderer, material, program);
    error_ = materials_.last_error();
    if (handle && description_.rayLighting.enabled())
        lighting_.set_material(handle, material);
    return handle;
}

bool StandardRenderPipeline::build_world(Renderer &renderer, const World &world,
                                        ResourceHandle presentationTarget, float deltaSeconds,
                                        const RenderView *overrideView) {
    if (!initialized_ || pending_) {
        error_ = "initialize the pipeline and complete any pending frame before building a world";
        return false;
    }
    const float aspect = static_cast<float>(description_.width) / description_.height;
    // Custom stages and ray lighting may consume geometry outside the camera.
    const bool includeOffscreen = description_.shadows.enabled || description_.rayLighting.enabled() ||
                                  !description_.stages.empty();
    if (!skinning_.extract(renderer, world, worldScene_, aspect, overrideView, includeOffscreen)) {
        error_ = skinning_.last_error();
        return false;
    }
    if (build(renderer, worldScene_, presentationTarget, deltaSeconds))
        return true;
    skinning_.complete_frame(false);
    return false;
}

const math::Mat4 *StandardRenderPipeline::previous_transform(const MeshRenderItem &mesh) const noexcept {
    const auto found = previousObjects_.find(mesh.entity);
    if (found == previousObjects_.end())
        return nullptr;
    const auto &last = found->second;
    // A skinned mesh can rotate between output buffers. Its previous stream must
    // be the one submitted by this view, not just another buffer of the same size.
    const auto vertex = (mesh.skinned || mesh.previousVertexBuffer)
                            ? mesh.previousVertexBuffer : mesh.vertexBuffer;
    if (last.skinned != mesh.skinned || last.vertex != vertex.id ||
        last.index != mesh.indexBuffer.id || last.material != mesh.material.id ||
        last.firstIndex != mesh.firstIndex || last.indexCount != mesh.indexCount ||
        last.vertexOffset != mesh.vertexOffset)
        return nullptr;
    return &last.transform;
}

void StandardRenderPipeline::stage_objects(const RenderScene &scene) {
    if (!motionVectors_) {
        pendingObjects_.clear();
        return;
    }
    // Reuse nodes on alternating frames instead of reallocating a hash table per draw.
    if (scene.meshes().size() > pendingObjects_.bucket_count())
        pendingObjects_.reserve(scene.meshes().size());
    for (const auto &mesh : scene.meshes()) {
        pendingObjects_.insert_or_assign(
            mesh.entity, ObjectHistory{mesh.transform, mesh.vertexBuffer.id, mesh.indexBuffer.id,
                                       mesh.material.id, mesh.firstIndex, mesh.indexCount,
                                       mesh.vertexOffset, mesh.skinned, jitterFrame_});
    }
    // Extraction emits at most one mesh per entity. Only scan for disappeared
    // objects when the table contains more entries than this frame.
    if (pendingObjects_.size() > scene.meshes().size()) {
        for (auto it = pendingObjects_.begin(); it != pendingObjects_.end();) {
            if (it->second.frame != jitterFrame_)
                it = pendingObjects_.erase(it);
            else
                ++it;
        }
    }
}

bool StandardRenderPipeline::build(Renderer &renderer, const RenderScene &scene,
                                   ResourceHandle presentationTarget, float deltaSeconds) {
    error_.clear();
    if (!initialized_ || pending_) {
        error_ = pending_ ? "complete the previous standard pipeline frame before building another"
                          : "standard pipeline is not initialized";
        return false;
    }
    auto caps = renderer.capabilities();
    if (!presentationTarget &&
        (description_.offscreenEncoding || caps.displayEncoding != encoding_)) {
        error_ = "display encoding changed or offscreen target missing";
        return false;
    }
    if ((targetsDirty_ || deviceGeneration_ != renderer.device_generation() ||
         (dlssActive_ && !caps.supportsDlss)) &&
        !resize(renderer, description_.width, description_.height))
        return false;
    TextureDesc presentation;
    if (presentationTarget) {
        const auto *resource = renderer.resource_description(presentationTarget);
        const auto *texture = resource ? std::get_if<TextureDesc>(resource) : nullptr;
        if (!texture || !texture->renderTarget || texture->width != description_.width ||
            texture->height != description_.height ||
            texture->format != description_.presentationFormat) {
            error_ = "standard presentation target does not match its viewport/format";
            return false;
        }
        presentation = texture_metadata(*texture);
    }
    const auto &camera = scene.view();
    pendingView_ = {scene.world_id(), camera.cameraObject, camera.camera, camera.has_camera(),
                    camera.projection.orthographic};
    if (previousFrameValid_ && previousView_ != pendingView_)
        invalidate_history();
    std::string resolutionWarning;
    if (description_.dynamicResolution.enabled && previousFrameValid_) {
        const auto scale = resolution_.observe(renderer.gpu_time_sample(),
                                               description_.dynamicResolution, aa_.scale,
                                               description_.renderScale);
        if (scale != aa_.scale &&
            !resize_targets(renderer, description_.width, description_.height, scale)) {
            if (renderer.capabilities().deviceState != RenderDeviceState::Ready)
                return false;
            resolutionWarning = "using previous render scale: " + error_;
            error_.clear();
        }
    }
    auto stages = description_.stages;
    if (stages.empty()) {
        stages = RenderFeatureGraphBuilder::default_stages();
        for (auto &node : stages) {
            if (node.stage == Stage::TAA && upscaling()) {
                node.name = dlssActive_ ? "dlss" : to_string(aa_.active);
                node.stage = dlssActive_ ? Stage::Dlss : Stage::Upscale;
            }
            if (node.stage == Stage::DepthPrepass)
                node.enabled = description_.depthPrepass && aa_.samples == 1;
            if (node.stage == Stage::ClusterCulling)
                node.enabled = false;
        }
        if (description_.sky.enabled && aa_.samples == 1) {
            const auto opaque = std::find_if(stages.begin(), stages.end(), [](const auto &node) {
                return node.stage == Stage::Opaque;
            });
            RenderPipelineStage sky;
            sky.name = "sky";
            sky.stage = Stage::Sky;
            stages.insert(std::next(opaque), std::move(sky));
        }
        const auto position = std::find_if(stages.begin(), stages.end(), [](const auto &node) {
            return node.stage == Stage::SSAO;
        });
        if (description_.motionVectors &&
            (description_.taa || upscaling() || description_.motionBlur)) {
            RenderPipelineStage motion;
            motion.name = "motion_vectors";
            motion.stage = Stage::MotionVectors;
            stages.insert(position, std::move(motion));
        }
        if (description_.motionBlur) {
            const auto bloom = std::find_if(stages.begin(), stages.end(), [](const auto &node) {
                return node.stage == Stage::Bloom;
            });
            RenderPipelineStage blur;
            blur.name = "motion_blur";
            blur.stage = Stage::MotionBlur;
            stages.insert(bloom, std::move(blur));
        }
    }
    const bool temporalAA = description_.taa && contains(stages, Stage::TAA);
    RenderView view = scene.view();
    float jitterX = 0, jitterY = 0;
    if ((description_.temporalJitter && temporalAA) || upscaling()) {
        const float ratio = static_cast<float>(description_.width) / colorDescription_.width;
        const auto phases = (upscaling() || aa_.active == AntiAliasing::TAAU)
                                ? static_cast<unsigned>(std::clamp(8 * ratio * ratio, 8.f, 128.f))
                                : 8u;
        const auto sample = (jitterFrame_ % phases) + 1;
        jitterX = halton(sample, 2) - 0.5f;
        jitterY = halton(sample, 3) - 0.5f;
        const auto x = jitterX * 2 / colorDescription_.width;
        const auto y = -jitterY * 2 / colorDescription_.height;
        for (unsigned column = 0; column < 4; ++column) {
            view.projectionMatrix.m[column * 4] += x * view.projectionMatrix.m[column * 4 + 3];
            view.projectionMatrix.m[column * 4 + 1] += y * view.projectionMatrix.m[column * 4 + 3];
        }
        view.viewProjection = math::Multiply(view.projectionMatrix, view.viewMatrix);
    }
    RenderFeatureGraphDesc frame;
    frame.capabilities = std::move(caps);
    frame.width = colorDescription_.width;
    frame.height = colorDescription_.height;
    frame.outputWidth = description_.width;
    frame.outputHeight = description_.height;
    frame.encoding = encoding_;
    frame.display = description_.display;
    frame.temporalUpscale = aa_.active == AntiAliasing::TAAU;
    pendingJitter_ = {jitterX / frame.width, jitterY / frame.height};
    frame.jitterUV = {pendingJitter_.x, pendingJitter_.y, previousJitter_.x, previousJitter_.y};
    frame.sceneColor = color_;
    frame.sceneColorDescription = colorDescription_;
    frame.recordSceneColor = true;
    frame.depthTarget = depth_;
    frame.depthDescription = depthDescription_;
    frame.shadowTarget = shadow_;
    frame.shadowDescription = shadowDescription_;
    frame.shadows = description_.shadows;
    frame.motionVectorTarget = motionVectors_;
    frame.motionVectorDescription = motionDescription_;
    frame.presentTarget = presentationTarget;
    frame.presentDescription = presentation;
    frame.view = view;
    // Moving fog to the visible surface is safe only when the standard opaque
    // pass owns all material programs. External shaders may interpret the fog
    // constants themselves, and sprites do not share the opaque depth contract.
    bool screenFog = false;
    if (view.has_camera() && view.fog.density > 0 && std::isfinite(view.fog.density) &&
        description_.stages.empty() && description_.executors.empty() &&
        scene.sprites().empty() && !scene.meshes().empty() &&
        std::all_of(scene.meshes().begin(), scene.meshes().end(), [&](const auto &mesh) {
            bool masked = false;
            return bool(materials_.depth_pipeline(mesh.material, masked));
        })) {
        // frame.view retains the real density for the composite. Skip both
        // paths if the scene has no contributing local lights.
        view.fog.density = 0;
        screenFog = std::any_of(scene.lights().begin(), scene.lights().end(), [](const auto &item) {
            const auto &light = item.light;
            return light.type != LightType::Directional && light.range > .0001f && light.intensity > 0;
        });
    }
    // The built-in forward shader reads the scene light buffer directly.
    // Keep tile diagnostics only for authored pipelines.
    if (!description_.stages.empty())
        frame.lights = scene.lights();
    frame.previousViewProjection = previousViewProjection_;
    frame.historyValid = upscaling() ? previousFrameValid_ : history_.valid();
    frame.exposureHistoryValid = exposureHistory_.valid();
    frame.deltaSeconds = deltaSeconds;
    frame.lighting.binning.mode =
        description_.stages.empty() ? LightBinningMode::Disabled : LightBinningMode::Tiles;
    frame.stages = std::move(stages);
    frame.sky = description_.sky;
    frame.featureRequests = {{RenderFeature::DepthPrepass, false, true},
                             {RenderFeature::CascadedShadows, false, description_.shadows.enabled},
                             {RenderFeature::ScreenSpaceAmbientOcclusion, false, description_.ssao},
                             {RenderFeature::ScreenSpaceReflections, false,
                              description_.ssr && !(rayLightingActive_ && description_.rayLighting.reflections)},
                             {RenderFeature::TemporalAntiAliasing, false, temporalAA},
                             {RenderFeature::Bloom, false, description_.bloom},
                             {RenderFeature::Exposure, false, description_.exposure}};
    frame.postProcessStages = description_.imageParameters;
    // The standard owner has one TAA and exposure history. Additional named
    // temporal instances can be composed directly through the graph builder.
    if (temporalAA) {
        if (std::count_if(frame.stages.begin(), frame.stages.end(), [](const auto &node) {
                return node.enabled && node.stage == Stage::TAA;
            }) > 1) {
            error_ = "standard pipeline owns one TAA history; provide independent histories "
                     "through the feature graph for multiple instances";
            return false;
        }
        history_.configure(configure(frame.postProcessStages, PostProcessStageKind::TAA));
    }
    if (description_.exposure && contains(frame.stages, Stage::Exposure)) {
        if (std::count_if(frame.stages.begin(), frame.stages.end(), [](const auto &node) {
                return node.enabled && node.stage == Stage::Exposure;
            }) > 1) {
            error_ = "standard pipeline owns one exposure history; provide independent histories "
                     "through the feature graph for multiple instances";
            return false;
        }
        auto &config = configure(frame.postProcessStages, PostProcessStageKind::Exposure);
        if (std::holds_alternative<std::monostate>(config.parameters))
            config.parameters = description_.exposureParameters;
        const auto *params = std::get_if<ExposureStageParameters>(&config.parameters);
        if (params && params->adaptationRate > 0) {
            if (!exposureHistory_.resize(renderer, 1, 1)) {
                error_ = "exposure history allocation failed: " + renderer.last_error();
                return false;
            }
            exposureHistory_.configure(config, PostProcessStageKind::Exposure);
        }
    }
    frame.executors = description_.executors;
    const auto scene_executor = [&](Stage kind, auto prepare) {
        if (std::any_of(frame.executors.begin(), frame.executors.end(), [&](const auto &executor) {
                return executor.stage == kind && executor.name.empty();
            }))
            return;
        RenderFeatureGraphExecutor executor;
        executor.stage = kind;
        executor.prepare = prepare;
        frame.executors.push_back(std::move(executor));
    };
    const bool preserveDepth =
        std::any_of(frame.stages.begin(), frame.stages.end(), [](const auto &node) {
            return node.enabled && node.stage == Stage::DepthPrepass;
        });
    const float materialMipBias =
        upscaling() ? std::log2(static_cast<float>(frame.width) / frame.outputWidth) - 0.99f : 0.0f;
    scene_executor(
        Stage::DepthPrepass, [&, view, materialMipBias](RenderGraph &graph, const auto &) {
            forward_.build_depth(renderer, graph, scene, view, materials_.shadow_pipeline(), depth_,
                                 depthDescription_, &materials_, materialMipBias);
            return RenderFeatureGraphCommands{};
        });
    scene_executor(Stage::ShadowCascades, [&](RenderGraph &graph, const auto &) {
        const auto before = graph.passes().size();
        forward_.build_shadows(renderer, scene, description_.shadows, materials_.shadow_pipeline(),
                               shadow_, shadowDescription_, &graph, &materials_);
        if (before == graph.passes().size())
            graph.add_pass("empty_shadow_clear", {{shadow_, ResourceUsage::DepthStencil}}, {});
        return RenderFeatureGraphCommands{};
    });
    scene_executor(Stage::Opaque, [&, view, preserveDepth, materialMipBias](RenderGraph &graph,
                                                                            const auto &) {
        if (aa_.samples > 1) {
            // Keep a single-sample depth surface for post effects and motion.
            forward_.build_depth(renderer, graph, scene, view, materials_.shadow_pipeline(), depth_,
                                 depthDescription_, &materials_);
            forward_.build(renderer, scene, msColor_, msColorDesc_, msDepth_, msDepthDesc_, {},
                           &graph, &view, false);
            if (description_.sky.enabled &&
                !sky_.record(renderer, graph, view, description_.sky, msColor_, msDepth_))
                throw std::runtime_error(sky_.last_error());
            graph.add_pass(
                "msaa_resolve",
                {{msColor_, ResourceUsage::CopySource}, {color_, ResourceUsage::CopyDestination}},
                [src = msColor_, dst = color_](auto &backend, const auto &) {
                    if (!backend.resolve_texture(dst, src))
                        throw std::runtime_error("MSAA resolve failed: " + backend.last_error());
                });
            return RenderFeatureGraphCommands{};
        }
        forward_.build(renderer, scene, color_, colorDescription_, depth_, depthDescription_, {},
                       &graph, &view, preserveDepth, materialMipBias);
        return RenderFeatureGraphCommands{};
    });
    scene_executor(Stage::MotionVectors, [&, view](RenderGraph &graph, const auto &) {
        RenderFeatureGraphCommands result;
        const auto lookup = [this](const MeshRenderItem &mesh) { return previous_transform(mesh); };
        if (!motion_.record_with_lookup(renderer, graph, scene, view, previousViewProjection_,
                                        lookup, previousFrameValid_, motionVectors_, depth_))
            result.error = motion_.last_error();
        return result;
    });
    scene_executor(Stage::Sky, [&, view](RenderGraph &graph, const auto &contract) {
        RenderFeatureGraphCommands result;
        const auto color =
            std::find_if(contract.outputs.begin(), contract.outputs.end(), [](const auto &output) {
                return output.usage == ResourceUsage::ColorAttachment;
            });
        if (color == contract.outputs.end() ||
            !sky_.record(renderer, graph, view, description_.sky, color->handle, depth_))
            result.error = sky_.last_error();
        return result;
    });
    if (upscaling()) {
        UpscaleFrame upscale;
        upscale.provider = aa_.active;
        upscale.cameraNear = view.projection.nearPlane;
        upscale.cameraFar = view.projection.farPlane;
        upscale.verticalFov = view.projection.verticalFieldOfView;
        upscale.width = frame.width;
        upscale.height = frame.height;
        upscale.outputWidth = frame.outputWidth;
        upscale.outputHeight = frame.outputHeight;
        upscale.mode = description_.dlss;
        upscale.reset = !frame.historyValid;
        upscale.jitterX = jitterX;
        upscale.jitterY = jitterY;
        upscale.deltaSeconds = deltaSeconds;
        scene_executor(dlssActive_ ? Stage::Dlss : Stage::Upscale,
                       [this, upscale](RenderGraph &graph, const auto &contract) mutable {
                           RenderFeatureGraphCommands result;
                           upscale.color = contract.inputs.at(0).handle;
                           upscale.depth = contract.inputs.at(1).handle;
                           upscale.motion = images_.pack_motion(graph, contract.inputs.at(2).handle,
                                                                upscale.width, upscale.height);
                           if (!upscale.motion) {
                               result.error = "upscaler velocity conversion unavailable";
                               return result;
                           }
                           result.accesses.push_back({upscale.motion, ResourceUsage::ShaderRead});
                           upscale.output = contract.outputs.at(0).handle;
                           result.record = [upscale](IRenderBackend &backend, const auto &) {
                               const bool vendor = upscale.provider == AntiAliasing::FSR ||
                                                   upscale.provider == AntiAliasing::XeSS;
                               if (!(vendor ? backend.evaluate_upscaler(upscale)
                                            : backend.evaluate_dlss(upscale)))
                                   throw std::runtime_error(
                                       std::string(to_string(upscale.provider)) +
                                       " evaluation failed: " + backend.last_error());
                           };
                           return result;
                       });
    }
    if (rayLightingActive_ && description_.rayLighting.enabled()) {
        TextureDesc lighting;
        std::shared_ptr<DxrLighting> transfer;
        if (!lighting_.render(renderer, scene, view, description_.rayLighting, frame.width,
                              frame.height, jitterFrame_, lighting, error_, &transfer))
            return false;
        if ((transfer || !lighting.initialData.empty()) &&
            !images_.install_ray_lighting(renderer, frame, std::move(lighting),
                                          description_.rayLighting.uses_realtime() &&
                                          description_.rayLighting.denoise, std::move(transfer))) {
            error_ = "ray lighting composite failed: " + renderer.last_error();
            return false;
        }
    }
    if (screenFog && !images_.install_fog(renderer, frame, forward_, scene.lights().size(),
                                         description_.halfResolutionFog)) {
        error_="volumetric fog pipeline: "+renderer.last_error();
        return false;
    }
    if (!images_.install(frame)) {
        error_ = "standard image programs are unavailable";
        return false;
    }
    plan_ = RenderFeatureGraphBuilder::build(renderer.graph(), frame);
    if (!resolutionWarning.empty())
        plan_.diagnostics.push_back(std::move(resolutionWarning));
    if (!plan_.valid) {
        error_ = plan_.error;
        return false;
    }
    pendingViewProjection_ = view.viewProjection;
    stage_objects(scene);
    pending_ = true;
    discardPendingHistory_ = false;
    return true;
}
void StandardRenderPipeline::complete_frame(bool submitted) {
    if (!pending_)
        return;
    skinning_.complete_frame(submitted);
    if (submitted && !discardPendingHistory_) {
        previousFrameValid_ = true;
        history_.advance();
        exposureHistory_.advance();
        previousViewProjection_ = pendingViewProjection_;
        previousView_ = pendingView_;
        previousObjects_.swap(pendingObjects_);
        previousJitter_ = pendingJitter_;
        ++jitterFrame_;
    } else
        invalidate_history();
    pending_ = false;
}
void StandardRenderPipeline::invalidate_history() {
    // If the cut arrived after recording, that graph still belongs to the old view.
    discardPendingHistory_ = pending_;
    exposureHistory_.invalidate();
    invalidate_image_history();
}
void StandardRenderPipeline::invalidate_image_history() {
    previousFrameValid_ = false;
    history_.invalidate();
    previousObjects_.clear();
    pendingObjects_.clear();
    previousJitter_ = {};
    jitterFrame_ = 0;
}
bool StandardRenderPipeline::set_stages(std::vector<RenderPipelineStage> stages,
                                        std::vector<RenderFeatureGraphExecutor> executors) {
    if (description_.dynamicResolution.enabled && !stages.empty()) {
        error_ = "dynamic resolution requires standard stages";
        return false;
    }
    if (description_.rayLighting.enabled() && !stages.empty()) {
        error_ = "automatic ray lighting requires standard stages";
        return false;
    }
    if (aa_.samples > 1 && !stages.empty()) {
        error_ = "custom MSAA graphs must supply their own resolve";
        return false;
    }
    if (upscaling() && !stages.empty()) {
        error_ = "custom stage lists require reinitialization without automatic vendor upscaling";
        return false;
    }
    if (pending_) {
        error_ = "complete the pending frame before reconfiguring stages";
        return false;
    }
    std::set<std::string> names;
    for (const auto &stage : stages)
        if (stage.name.empty() || !names.insert(stage.name).second) {
            error_ = "stage names must be non-empty and unique";
            return false;
        }
    description_.stages = std::move(stages);
    description_.executors = std::move(executors);
    targetsDirty_ = true;
    invalidate_history();
    error_.clear();
    return true;
}
bool StandardRenderPipeline::set_sky(const SkySettings &settings) {
    if (pending_) {
        error_ = "complete the pending frame before reconfiguring sky";
        return false;
    }
    if (!validate_sky_settings(settings, error_))
        return false;
    description_.sky = settings;
    invalidate_history();
    return true;
}
void StandardRenderPipeline::release(Renderer &renderer) {
    skinning_.release(renderer);
    worldScene_ = {};
    forward_.release(renderer);
    motion_.release(renderer);
    sky_.release(renderer);
    history_.release(renderer);
    exposureHistory_.release(renderer);
    images_.release(renderer);
    materials_.release(renderer);
    lighting_ = {};
    for (const auto handle : {color_, depth_, shadow_, motionVectors_, msColor_, msDepth_})
        if (handle)
            renderer.destroy_resource(handle);
    color_ = depth_ = shadow_ = motionVectors_ = msColor_ = msDepth_ = {};
    vendorActive_ = dlssActive_ = pending_ = initialized_ = false;
    resolution_ = {};
    targetsDirty_ = false;
    plan_ = {};
    previousViewProjection_ = pendingViewProjection_ = math::Mat4::Identity();
    invalidate_history();
}
} // namespace shinkou::render
