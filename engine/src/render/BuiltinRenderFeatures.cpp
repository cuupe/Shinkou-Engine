#include "shinkou/render/BuiltinRenderFeatures.h"
#include "../../shaders/third_party/smaa/AreaTex.h"
#include "../../shaders/third_party/smaa/SearchTex.h"
#include "BuiltinShaderSources.h"
#include "backends/DxrLighting.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

namespace shinkou::render {
namespace {
using Stage = RenderFeatureGraphStage;
constexpr Stage imageStages[]{Stage::SSAO,     Stage::SSR,     Stage::TAA,     Stage::Bloom,
                              Stage::Exposure, Stage::ToneMap, Stage::Present, Stage::MotionBlur};
constexpr const char *imageDefines[]{"SSAO",     "SSR",      "TAA",     "BLOOM",
                                     "EXPOSURE", "TONE_MAP", "PRESENT", "MOTION_BLUR"};
constexpr const char *expandedDefines[]{"BLOOM_PREFILTER",    "BLOOM_DOWN",
                                        "BLOOM_UP",           "EXPOSURE_TEMPORAL",
                                        "EXPOSURE_HISTOGRAM", "EXPOSURE_HISTOGRAM_TEMPORAL"};
struct alignas(16) ImageParameters {
    math::Vec4 settings{1, 0, 0, 0};
    math::Vec4 viewport{};
    math::Mat4 inverseProjection{math::Mat4::Identity()};
    math::Mat4 projection{math::Mat4::Identity()};
    math::Mat4 reprojection{math::Mat4::Identity()};
    math::Vec4 tuning{};
    math::Vec4 temporal{};
    math::Vec4 metering{};
};
static_assert(sizeof(ImageParameters) == 272);
ShaderDesc image_shader(BackendApi api, ShaderStage stage, const char *define) {
    ShaderDesc shader;
    shader.stage = stage;
    shader.name = std::string("builtin_") + define;
    shader.profile = stage == ShaderStage::Compute  ? "cs_5_0"
                     : stage == ShaderStage::Vertex ? "vs_5_0"
                                                    : "ps_5_0";
    if (api == BackendApi::Vulkan) {
        std::ifstream stream(std::string(SHINKOU_BUILTIN_SHADER_OUTPUT_DIR) + "/" + define + ".spv",
                             std::ios::binary);
        shader.bytecode.assign(std::istreambuf_iterator<char>(stream), {});
        shader.sourceKind = ShaderSourceKind::SpirV;
    } else
        shader.source = std::string("#define SHINKOU_") + define + " 1\n" +
                        std::string((std::string_view(define) == "FXAA" ||
                                     std::string_view(define).substr(0, 5) == "SMAA_")
                                        ? detail::aaSource
                                    : std::string_view(define).substr(0, 7) == "SCREEN_" ? detail::screenSource
                                   : stage == ShaderStage::Compute ? detail::histogramSource
                                                                    : detail::postSource);
    return shader;
}
BufferDesc uniform(const ImageParameters &values) {
    BufferDesc buffer;
    buffer.size = sizeof(values);
    buffer.stride = 16;
    buffer.uniformBuffer = true;
    buffer.initialData.resize(sizeof(values));
    std::memcpy(buffer.initialData.data(), &values, sizeof(values));
    return buffer;
}
void append(std::vector<ResourceAccess> &accesses, ResourceHandle handle, ResourceUsage usage) {
    if (std::none_of(accesses.begin(), accesses.end(),
                     [&](const auto &value) { return value.resource.id == handle.id; }))
        accesses.push_back({handle, usage});
}
} // namespace
ShaderDesc builtin_fullscreen_vertex_shader(BackendApi api) {
    return image_shader(api, ShaderStage::Vertex, "VERTEX");
}

bool BuiltinRenderFeatures::initialize(Renderer &renderer, std::string presentationFormat,
                                       DisplayEncoding encoding, AntiAliasingSettings aa) {
    release(renderer);
    error_.clear();
    const auto own = [&](ResourceHandle handle) {
        if (handle)
            owned_.push_back(handle);
        else if (error_.empty())
            error_ = renderer.last_error();
        return handle;
    };
    aa_ = aa;
    auto layouts = std::make_shared<ProgramLayouts>();
    samplerDescription_.addressU = samplerDescription_.addressV = samplerDescription_.addressW =
        "clamp";
    sampler_ = own(renderer.create_sampler(samplerDescription_));
    blackDescription_.initialData = {0, 0, 0, 255};
    whiteDescription_.initialData = {255, 255, 255, 255};
    black_ = own(renderer.create_texture(blackDescription_));
    white_ = own(renderer.create_texture(whiteDescription_));
    const auto vertex = own(renderer.acquire_shader(
        image_shader(renderer.capabilities().api, ShaderStage::Vertex, "VERTEX")));
    const auto program = [&](const char *define, PipelineDesc &desc, bool mrt) {
        const auto fragment = own(renderer.acquire_shader(
            image_shader(renderer.capabilities().api, ShaderStage::Fragment, define)));
        desc.name = std::string("builtin_") + define;
        desc.vertexShader = vertex.id;
        desc.fragmentShader = fragment.id;
        desc.depthFormat = "none";
        desc.depthTest = desc.depthWrite = desc.vertexInput = false;
        desc.cullMode = "none";
        if (mrt)
            desc.colorFormats = {"rgba16f", "rgba16f"};
        return fragment ? own(renderer.acquire_pipeline(desc)) : ResourceHandle{};
    };
    if (!vertex || !sampler_ || !black_ || !white_) {
        release(renderer);
        return false;
    }
    for (std::size_t i = 0; i < pipelines_.size(); ++i) {
        auto &desc = layouts->base[i];
        desc = {};
        desc.colorFormat = imageStages[i] == Stage::SSAO || (imageStages[i] == Stage::ToneMap &&
                                                             encoding == DisplayEncoding::SDR)
                               ? "rgba8"
                               : "rgba16f";
        if (imageStages[i] == Stage::Present)
            desc.colorFormat = presentationFormat;
        const char *variant = imageDefines[i];
        if (imageStages[i] == Stage::Present) {
            if (aa.mode == AntiAliasing::FXAA)
                variant = "FXAA";
            if (aa.mode == AntiAliasing::SMAA)
                variant = "SMAA_BLEND";
        }
        pipelines_[i] = program(variant, desc, imageStages[i] == Stage::TAA);
        if (!pipelines_[i]) {
            release(renderer);
            return false;
        }
    }
    if (aa.mode == AntiAliasing::SMAA) {
        for (unsigned i = 0; i < 2; ++i) {
            auto &layout = layouts->lookup[i];
            layout.width = i ? SEARCHTEX_WIDTH : AREATEX_WIDTH;
            layout.height = i ? SEARCHTEX_HEIGHT : AREATEX_HEIGHT;
            layout.initialData.resize(layout.width * layout.height * 4, 0);
            for (unsigned j = 0; j < layout.width * layout.height; ++j) {
                layout.initialData[j * 4] = i ? searchTexBytes[j] : areaTexBytes[j * 2];
                if (!i)
                    layout.initialData[j * 4 + 1] = areaTexBytes[j * 2 + 1];
            }
            lookup_[i] = own(renderer.create_texture(layout));
            // Initial data belongs to the persistent resource, not every frame graph.
            layout = texture_metadata(layout);
            layouts->aa[i].colorFormat = "rgba8";
            aaPipelines_[i] = program(i ? "SMAA_WEIGHTS" : "SMAA_EDGES", layouts->aa[i], false);
            if (!aaPipelines_[i] || !lookup_[i]) {
                release(renderer);
                return false;
            }
        }
    }
    if (renderer.capabilities().supportsDlss || aa.mode == AntiAliasing::FSR ||
        aa.mode == AntiAliasing::XeSS) {
        motionPackDesc_ = layouts->base[6];
        motionPackDesc_.colorFormat = "rg16f";
        motionPackDesc_.name = "upscale_pack_motion";
        motionPack_ = own(renderer.acquire_pipeline(motionPackDesc_));
        if (!motionPack_) {
            release(renderer);
            return false;
        }
    }
    for (std::size_t i = 0; i < expandedPipelines_.size(); ++i) {
        auto &desc = layouts->expanded[i];
        desc = {};
        desc.colorFormat = "rgba16f";
        expandedPipelines_[i] = program(expandedDefines[i], desc, i == 3 || i == 5);
        if (!expandedPipelines_[i]) {
            release(renderer);
            return false;
        }
    }
    if (renderer.capabilities().supportsCompute)
        for (std::size_t i = 0; i < histogramPipelines_.size(); ++i) {
            auto &desc = layouts->histogram[i];
            desc = {};
            desc.name = i == 0 ? "HISTOGRAM_CLEAR" : "HISTOGRAM_BUILD";
            const auto compute = own(renderer.acquire_shader(image_shader(
                renderer.capabilities().api, ShaderStage::Compute, desc.name.c_str())));
            desc.computeShader = compute.id;
            desc.depthTest = desc.depthWrite = false;
            desc.depthFormat = "none";
            histogramPipelines_[i] =
                compute ? own(renderer.acquire_pipeline(desc)) : ResourceHandle{};
            if (!histogramPipelines_[i]) {
                release(renderer);
                return false;
            }
        }
    layouts_ = std::move(layouts);
    return true;
}
void BuiltinRenderFeatures::release(Renderer &renderer) {
    layouts_.reset();
    for (const auto kind : {ResourceKind::Material, ResourceKind::Pipeline, ResourceKind::Texture2D,
                            ResourceKind::Sampler, ResourceKind::Shader})
        for (auto it = owned_.rbegin(); it != owned_.rend(); ++it)
            if (it->kind == kind)
                renderer.release_resource(*it);
    owned_.clear();
    pipelines_ = {};
    expandedPipelines_ = {};
    histogramPipelines_ = {};
    rayComposite_ = {};
    screen_ = {};
    copy_ = resolveOit_ = film_ = {};
    fogIntegral_ = fogResolve_ = sampler_ = black_ = white_ = motionPack_ = {};
    aaPipelines_ = {};
    lookup_ = {};
}

ResourceHandle BuiltinRenderFeatures::pack_motion(RenderGraph &graph, ResourceHandle motion,
                                                  std::uint32_t width, std::uint32_t height) const {
    // TAA needs Z/W for disocclusion. NGX accepts only RG velocity.
    if (!motionPack_)
        return {};
    graph.import_resource(motionPack_, motionPackDesc_);
    graph.import_resource(sampler_, samplerDescription_);
    TextureDesc desc;
    desc.width = width;
    desc.height = height;
    desc.format = "rg16f";
    desc.renderTarget = true;
    const auto target = graph.create_texture(desc);
    const auto material =
        graph.create_material({"upscale_motion",
                               motionPack_,
                               {{"Source", motion, DescriptorType::Texture, 0},
                                {"LinearClamp", sampler_, DescriptorType::Sampler, 1}},
                               false});
    const char *name = aa_.mode == AntiAliasing::FSR    ? "fsr/pack_motion"
                       : aa_.mode == AntiAliasing::XeSS ? "xess/pack_motion"
                                                        : "dlss/pack_motion";
    graph.add_pass(name,
                   {{target, ResourceUsage::ColorAttachment},
                    {motion, ResourceUsage::ShaderRead},
                    {motionPack_, ResourceUsage::ShaderRead},
                    {material, ResourceUsage::ShaderRead},
                    {sampler_, ResourceUsage::ShaderRead}},
                   [material](auto &backend, const auto &) {
                       backend.bind_material(material);
                       backend.draw_sprite({});
                   });
    return target;
}

bool BuiltinRenderFeatures::install_fog(Renderer &renderer, RenderFeatureGraphDesc &frame,
                                        const ForwardRenderer &forward, std::size_t lightCount,
                                        bool halfResolution) {
    if (!layouts_) return false;
    auto program = [&](ResourceHandle &handle, ShaderDesc shader) {
        const auto fragment = renderer.acquire_shader(shader);
        if (!fragment) return false;
        owned_.push_back(fragment);
        auto desc = layouts_->base[1];
        desc.name = shader.name;
        desc.fragmentShader = fragment.id;
        handle = renderer.acquire_pipeline(desc);
        if (handle) owned_.push_back(handle);
        return bool(handle);
    };
    const auto api = renderer.capabilities().api;
    if (!fogIntegral_ && !program(fogIntegral_, builtin_fog_shader(api))) return false;
    if (halfResolution && !fogResolve_ &&
        !program(fogResolve_, image_shader(api, ShaderStage::Fragment, "FOG_RESOLVE"))) return false;

    const auto integralDesc = std::get<PipelineDesc>(*renderer.resource_description(fogIntegral_));
    PipelineDesc resolveDesc;
    if (halfResolution)
        resolveDesc = std::get<PipelineDesc>(*renderer.resource_description(fogResolve_));
    const auto &view = frame.view;
    ImageParameters values;
    struct alignas(16) FogCamera {
        math::Mat4 inverseVP;
        math::Vec4 grid{};
    } fogCamera{};
    static_assert(sizeof(FogCamera) == 80);
    fogCamera.grid.x = halfResolution ? 2.f : 1.f;
    if (!math::Inverse(view.viewProjection, fogCamera.inverseVP) ||
        (halfResolution && !math::Inverse(view.projectionMatrix, values.inverseProjection)))
        return false;
    values.viewport = {1.f/frame.width,1.f/frame.height,float(frame.width),float(frame.height)};
    const auto eye = view.transform.position;
    SceneFrameData camera;
    camera.viewProjection = view.viewProjection;
    camera.cameraPositionAndFlags[0] = eye.x;
    camera.cameraPositionAndFlags[1] = eye.y;
    camera.cameraPositionAndFlags[2] = eye.z;
    camera.cameraPositionAndFlags[3] = 1;
    camera.lightingParameters[0] = float(lightCount);
    camera.lightingParameters[2] = view.fog.density;
    camera.lightingParameters[3] = std::isfinite(view.fog.timeSeconds) ? view.fog.timeSeconds : 0.f;

    RenderPipelineStage stage;
    stage.name = halfResolution ? "fog_resolve" : "fog_full";
    stage.inputs.push_back({"depth", "depth"});
    frame.stages.insert(std::find_if(frame.stages.begin(),frame.stages.end(),
                                    [](const auto &s) { return s.stage == Stage::SSAO; }),stage);
    RenderFeatureGraphExecutor executor;
    executor.stage = Stage::Custom;
    executor.name = stage.name;
    executor.prepare = [this, &forward, camera, fogCamera, halfResolution, values, integralDesc, resolveDesc,
                        atlas = frame.shadowTarget](RenderGraph &graph,
                                                 const RenderFeatureGraphStageDesc &contract) {
        const auto constants = [&](const auto &v) {
            BufferDesc buffer;
            buffer.size = sizeof(v);
            buffer.stride = 16;
            buffer.uniformBuffer = true;
            buffer.initialData.resize(sizeof(v));
            std::memcpy(buffer.initialData.data(), &v, sizeof(v));
            return graph.create_buffer(buffer);
        };
        const auto depth = contract.inputs.at(1).handle;
        const bool tiled = forward.tiledLights_ && forward.tiledGeneration_ == graph.generation() &&
                           graph.contains_resource(forward.tiledLights_);
        const auto lights = tiled ? forward.tiledLights_ : forward.light_buffer();
        const auto scene = constants(camera);
        const auto world = constants(fogCamera);
        auto shadow = forward.shadow_frame(graph);
        auto map = atlas;
        if (!shadow || !map) {
            shadow = constants(ShadowFrameData{});
            graph.import_texture(white_,whiteDescription_);
            map = white_;
        }
        graph.import_resource(sampler_,samplerDescription_);
        graph.import_resource(fogIntegral_,integralDesc);
        const auto source = contract.inputs.at(0).handle;
        const auto material = graph.create_material(
            {halfResolution ? "fog_integrate" : "fog_full", fogIntegral_,
             {{"BaseColor", depth, DescriptorType::Texture, 0},
              {"MaterialSampler", sampler_, DescriptorType::Sampler, 1},
              {"SceneFrame", scene, DescriptorType::UniformBuffer, 2},
              {"FogCamera", world, DescriptorType::UniformBuffer, 3},
              {"lights", lights, DescriptorType::StructuredBuffer, 5},
              {"FogColor", source, DescriptorType::Texture, 6},
              {"ShadowFrame", shadow, DescriptorType::UniformBuffer, 13},
              {"ShadowAtlas", map, DescriptorType::Texture, 14}}, false});
        RenderFeatureGraphCommands result;
        result.accesses = {{map, ResourceUsage::ShaderRead}, {lights, ResourceUsage::ShaderRead},
                           {sampler_, ResourceUsage::ShaderRead}, {scene, ResourceUsage::UniformBuffer},
                           {world, ResourceUsage::UniformBuffer}, {shadow, ResourceUsage::UniformBuffer},
                           {fogIntegral_, ResourceUsage::ShaderRead}, {material, ResourceUsage::ShaderRead}};
        if (!halfResolution) {
            // The stage contract already declares the source, depth and output.
            result.record = [material](auto &backend, const auto &) {
                backend.bind_material(material);
                backend.draw_sprite({});
            };
            return result;
        }

        graph.import_resource(fogResolve_, resolveDesc);
        TextureDesc field;
        field.width = (unsigned(values.viewport.z)+1)/2;
        field.height = (unsigned(values.viewport.w)+1)/2;
        field.format = "rgba16f";
        field.renderTarget = field.hdr = true;
        const auto grid = graph.create_texture(field);
        result.accesses.push_back({grid, ResourceUsage::ColorAttachment});
        result.accesses.push_back({depth, ResourceUsage::ShaderRead});
        result.accesses.push_back({source, ResourceUsage::ShaderRead});
        const auto index = graph.add_pass("fog_integrate", std::move(result.accesses), {},
                                          RenderQueue::Graphics, false);
        graph.set_command_recorder(index, [material](auto &cmd, const auto &) {
            cmd.bind_material(material);
            cmd.draw_sprite({});
        });
        const auto params = graph.create_buffer(uniform(values));
        const auto resolve = graph.create_material(
            {"fog_resolve",fogResolve_,
             {{"Source",contract.inputs.at(0).handle,DescriptorType::Texture,0},
              {"Depth",depth,DescriptorType::Texture,2},
              {"Secondary",grid,DescriptorType::Texture,3},
              {"Parameters",params,DescriptorType::UniformBuffer,4}},false});
        result.expandedPasses.push_back(index);
        result.accesses = {{params,ResourceUsage::UniformBuffer},{grid,ResourceUsage::ShaderRead},
                           {fogResolve_,ResourceUsage::ShaderRead},{resolve,ResourceUsage::ShaderRead}};
        result.record = [resolve](auto &backend,const auto &) {
            backend.bind_material(resolve);
            backend.draw_sprite({});
        };
        return result;
    };
    frame.executors.push_back(std::move(executor));
    return true;
}

bool BuiltinRenderFeatures::install_ray_lighting(Renderer &renderer, RenderFeatureGraphDesc &frame,
                                                 TextureDesc lighting, bool spatialFilter,
                                                 std::shared_ptr<DxrLighting> transfer) {
    if (!layouts_)
        return false;
    const unsigned pitch = transfer ? transfer->output_pitch_pixels() : 0;
    const unsigned variant = pitch ? 1 : 0;
    auto &program = rayComposite_[variant];
    if (!program) {
        auto shader = renderer.acquire_shader(
            image_shader(renderer.capabilities().api, ShaderStage::Fragment,
                         pitch ? "RAY_COMPOSITE_BUFFER" : "RAY_COMPOSITE"));
        if (!shader)
            return false;
        owned_.push_back(shader);
        auto &desc = rayCompositeDesc_[variant];
        desc = layouts_->base[1];
        desc.name = pitch ? "builtin_ray_composite_buffer" : "builtin_ray_composite";
        desc.fragmentShader = shader.id;
        program = renderer.acquire_pipeline(desc);
        if (!program)
            return false;
        owned_.push_back(program);
    }
    RenderPipelineStage stage;
    stage.name = "ray_lighting";
    stage.inputs.push_back({"depth", "depth"});
    frame.stages.insert(std::find_if(frame.stages.begin(), frame.stages.end(),
                                     [](const auto &s) { return s.stage == Stage::SSAO; }),
                        stage);
    ImageParameters values;
    if (!math::Inverse(frame.view.projectionMatrix, values.inverseProjection))
        return false;
    const bool native = lighting.width==frame.width && lighting.height==frame.height;
    values.settings = {float(lighting.width),float(lighting.height),spatialFilter ? 1.f : 0.f,
                       native ? 1.f : 0.f};
    values.viewport.x = float(pitch);
    RenderFeatureGraphExecutor executor;
    executor.stage = Stage::Custom;
    executor.name = stage.name;
    executor.prepare = [this, values, data = std::move(lighting), transfer, pitch, variant, program](
                           RenderGraph &graph, const RenderFeatureGraphStageDesc &contract) {
        graph.import_resource(program, rayCompositeDesc_[variant]);
        graph.import_resource(sampler_, samplerDescription_);
        auto params = graph.create_buffer(uniform(values));
        ResourceHandle indirect;
        if (pitch) {
            BufferDesc pixels;
            pixels.size = std::size_t(pitch) * data.height * 8;
            pixels.stride = 8;
            pixels.structuredBuffer = true;
            pixels.retainCpuCopy = false;
            indirect = graph.create_buffer_view(pixels, [transfer](auto &backend, auto handle,
                                                                  const auto &desc) {
                return transfer->create_output_view(backend, handle, desc);
            });
        } else
            indirect = graph.create_texture(data);
        auto material = graph.create_material(
            {"ray_composite",
             program,
             {{"Source", contract.inputs.at(0).handle, DescriptorType::Texture, 0},
              {"LinearClamp", sampler_, DescriptorType::Sampler, 1},
              {"Depth", contract.inputs.at(1).handle, DescriptorType::Texture, 2},
              {"Secondary", indirect, pitch ? DescriptorType::StructuredBuffer : DescriptorType::Texture, 3},
              {"Parameters", params, DescriptorType::UniformBuffer, 4}},
             false});
        RenderFeatureGraphCommands commands;
        commands.accesses = {{params, ResourceUsage::UniformBuffer},
                             {indirect, ResourceUsage::ShaderRead},
                             {program, ResourceUsage::ShaderRead},
                             {sampler_, ResourceUsage::ShaderRead},
                             {material, ResourceUsage::ShaderRead}};
        commands.record = [material, transfer = pitch ? nullptr : transfer, indirect](auto &backend, const auto &) {
            if (transfer)
                transfer->copy_to(backend,indirect);
            backend.bind_material(material);
            backend.draw_sprite({});
        };
        return commands;
    };
    frame.executors.push_back(std::move(executor));
    return true;
}

bool FilmSettings::valid() const noexcept {
    const auto between=[](float x,float a,float b){ return x>=a && x<=b; };
    return std::isfinite(focusDistance) && focusDistance>0 &&
           std::isfinite(focusHalfRange) && focusHalfRange>=0 &&
           between(maxBlurPixels,0,64) && between(aperture,0,64) &&
           samples>=1 && samples<=64 && between(vignette,0,1) &&
           between(chromaticAberrationPixels,0,32) && between(gradingStrength,0,1) &&
           (gradingStrength==0 || (gradingLut && gradingLut.kind==ResourceKind::Texture2D)) &&
           std::isfinite(lutDomain) && lutDomain>0;
}

bool BuiltinRenderFeatures::image_program(Renderer &renderer, ResourceHandle &handle, const char *name,
                                           const char *format, bool dual) {
    if (handle) return true;
    if (!layouts_) return false;
    const auto shader=renderer.acquire_shader(image_shader(renderer.capabilities().api,ShaderStage::Fragment,name));
    if (!shader) return false;
    owned_.push_back(shader);
    auto desc=layouts_->base[1];
    desc.colorFormat = format;
    if (dual) desc.colorFormats = {format, format};
    desc.name=std::string("builtin_")+name;
    desc.fragmentShader=shader.id;
    handle=renderer.acquire_pipeline(desc);
    if (handle) owned_.push_back(handle);
    return bool(handle);
}

bool BuiltinRenderFeatures::prepare_transparency(Renderer &renderer, bool oit) {
    return image_program(renderer,copy_,"POST_COPY") &&
           (!oit || image_program(renderer,resolveOit_,"OIT_RESOLVE"));
}

void BuiltinRenderFeatures::composite(Renderer &renderer, RenderGraph &graph,
        ResourceHandle source, ResourceHandle target, ResourceHandle accumulated, bool clear) const {
    const auto program=accumulated ? resolveOit_ : copy_;
    graph.import_resource(program,*renderer.resource_description(program));
    graph.import_resource(sampler_,samplerDescription_);
    MaterialDesc material{"transparent_composite",program,
        {{"Source",source,DescriptorType::Texture,0},{"LinearClamp",sampler_,DescriptorType::Sampler,1}},false};
    std::vector<ResourceAccess> uses{{source,ResourceUsage::ShaderRead},{program,ResourceUsage::ShaderRead},
        {sampler_,ResourceUsage::ShaderRead},{target,ResourceUsage::ColorAttachment}};
    if (accumulated) {
        material.bindings.push_back({"Secondary",accumulated,DescriptorType::Texture,3});
        uses.push_back({accumulated,ResourceUsage::ShaderRead});
    } else {
        ImageParameters values;
        values.settings.x=clear ? 0.f : 1.f;
        auto params=graph.create_buffer(uniform(values));
        material.bindings.push_back({"Parameters",params,DescriptorType::UniformBuffer,4});
        uses.push_back({params,ResourceUsage::UniformBuffer});
    }
    const auto handle=graph.create_material(std::move(material));
    uses.push_back({handle,ResourceUsage::ShaderRead});
    graph.add_pass(clear ? "oit_zero" : accumulated ? "oit_resolve" : "transparent_background",
        std::move(uses),[handle](auto &backend,const auto &){
            backend.bind_material(handle);
            backend.draw_sprite({});
        },RenderQueue::Graphics,true,false);
}

bool BuiltinRenderFeatures::install_film(Renderer &renderer, RenderFeatureGraphDesc &frame,
                                          const FilmSettings &p) {
    if (!p.valid()) return false;
    if (!p.enabled()) return true;
    if (p.layeredDof && p.maxBlurPixels > 0) {
        if (p.aperture > 0 && !install_layered_dof(renderer, frame, p)) return false;
        auto film = p;
        film.maxBlurPixels = 0;
        return install_film(renderer, frame, film);
    }
    if (!image_program(renderer,film_,"FILM")) return false;
    const auto lut=p.gradingStrength>0 ? p.gradingLut : black_;
    const auto *resource=renderer.resource_description(lut);
    const auto *layout=resource ? std::get_if<TextureDesc>(resource) : nullptr;
    if (!layout || (p.gradingStrength>0 && (layout->height<2 || layout->height>128 ||
        layout->width!=layout->height*layout->height || layout->sampleCount!=1 ||
        layout->colorSpace=="srgb" || layout->colorSpace=="sRGB"))) return false;
    ImageParameters values;
    if (p.maxBlurPixels>0 && !math::Inverse(frame.view.projectionMatrix,values.inverseProjection))
        return false;
    values.settings={p.focusDistance,p.focusHalfRange,p.maxBlurPixels,float(p.samples)};
    values.viewport={1.f/frame.width,1.f/frame.height,0,0};
    values.tuning={p.vignette,p.chromaticAberrationPixels,p.gradingStrength,p.aperture};
    values.metering={float(layout->height),p.lutDomain,0,0};
    RenderPipelineStage stage;
    stage.name="film";
    stage.inputs.push_back({"depth","depth"});
    frame.stages.insert(std::find_if(frame.stages.begin(),frame.stages.end(),
        [&](const auto &s){return (!p.layeredDof && s.stage==Stage::SSAO) || s.stage==Stage::TAA ||
                                s.stage==Stage::Bloom || s.stage==Stage::Exposure || s.stage==Stage::MotionBlur ||
            s.stage==Stage::Upscale || s.stage==Stage::Dlss || s.stage==Stage::ToneMap;}),stage);
    RenderFeatureGraphExecutor executor;
    executor.name=stage.name;
    executor.stage=Stage::Custom;
    executor.prepare=[this,&renderer,lut,values](RenderGraph &graph,const auto &contract) {
        graph.import_resource(film_,*renderer.resource_description(film_));
        graph.import_resource(lut,*renderer.resource_description(lut));
        graph.import_resource(sampler_,samplerDescription_);
        auto params=graph.create_buffer(uniform(values));
        auto mat=graph.create_material({"film",film_,{
            {"Source",contract.inputs.at(0).handle,DescriptorType::Texture,0},
            {"LinearClamp",sampler_,DescriptorType::Sampler,1},
            {"Depth",contract.inputs.at(1).handle,DescriptorType::Texture,2},
            {"Secondary",lut,DescriptorType::Texture,3},
            {"Parameters",params,DescriptorType::UniformBuffer,4}},false});
        RenderFeatureGraphCommands cmd;
        cmd.accesses={{params,ResourceUsage::UniformBuffer},{lut,ResourceUsage::ShaderRead},
            {film_,ResourceUsage::ShaderRead},{sampler_,ResourceUsage::ShaderRead},{mat,ResourceUsage::ShaderRead}};
        cmd.record=[mat](auto &backend,const auto &){backend.bind_material(mat); backend.draw_sprite({});};
        return cmd;
    };
    frame.executors.push_back(std::move(executor));
    return true;
}

bool BuiltinRenderFeatures::install(RenderFeatureGraphDesc &description) const {
    if (!pipelines_[6] || !layouts_)
        return false;
    description.preferComputePostProcess = false;
    ImageParameters frame;
    frame.projection = description.view.projectionMatrix;
    math::Mat4 inverseViewProjection;
    const bool validCamera = math::Inverse(frame.projection, frame.inverseProjection) &&
                             math::Inverse(description.view.viewProjection, inverseViewProjection);
    if (validCamera)
        frame.reprojection = math::Multiply(description.previousViewProjection, inverseViewProjection);
    frame.temporal.x = description.deltaSeconds;
    description.executors.reserve(description.executors.size() + pipelines_.size());
    for (std::size_t i = 0; i < pipelines_.size(); ++i) {
        if (std::any_of(description.executors.begin(), description.executors.end(),
                        [&](const auto &existing) {
                            return existing.stage == imageStages[i] && existing.name.empty();
                        }))
            continue;
        RenderFeatureGraphExecutor executor;
        executor.stage = imageStages[i];
        executor.prepare = [stage = imageStages[i], basePipeline = pipelines_[i],
                            layouts = layouts_, i, extra = expandedPipelines_, sampler = sampler_,
                            samplerDescription = samplerDescription_, histograms = histogramPipelines_,
                            black = black_,
                            blackDescription = blackDescription_, white = white_,
                            whiteDescription = whiteDescription_, frame, validCamera,
                            historyValid = description.historyValid,
                            exposureValid = description.exposureHistoryValid,
                            display = description.display, encoding = description.encoding,
                            jitter = description.jitterUV, aa = aa_, aaPrograms = aaPipelines_,
                            tables = lookup_](
                               RenderGraph &graph, const RenderFeatureGraphStageDesc &contract) {
            RenderFeatureGraphCommands commands;
            if (contract.inputs.empty()) {
                commands.error = "image stage has no source";
                return commands;
            }
            const auto &config = contract.postProcess;
            if (!validate_post_process_parameters(config, commands.error))
                return commands;
            if (!graph.contains_resource(sampler))
                graph.import_resource(sampler, samplerDescription);
            if (!graph.contains_resource(black))
                graph.import_texture(black, blackDescription);
            if (!graph.contains_resource(white))
                graph.import_texture(white, whiteDescription);
            auto pipeline = basePipeline;
            const auto *pipelineDescription = &layouts->base[i];
            auto source = contract.inputs.front().handle;
            auto sourceDesc = std::get<TextureDesc>(contract.inputs.front().description);
            auto values = frame;
            ResourceHandle histogram;
            values.viewport = {1.0f / sourceDesc.width, 1.0f / sourceDesc.height,
                               historyValid ? 1.0f : 0.0f, 0};
            if (!validCamera) {
                commands.error = "image stage camera matrices are singular";
                return commands;
            }
            const auto input = [&](const char *name, ResourceHandle fallback) {
                const auto found =
                    std::find_if(contract.inputs.begin(), contract.inputs.end(),
                                 [&](const auto &item) { return item.name == name; });
                return found == contract.inputs.end() ? fallback : found->handle;
            };
            const auto motion = input("motion_vectors", {});
            values.temporal.z = motion ? 1.0f : 0.0f;
            if (stage == Stage::SSAO) {
                const auto *configured = std::get_if<SsaoStageParameters>(&config.parameters);
                const auto p = configured ? *configured : SsaoStageParameters{};
                if (p.sampleCount > 64) {
                    commands.error = "built-in SSAO supports at most 64 samples";
                    return commands;
                }
                values.settings = {p.radius, p.power, p.bias, static_cast<float>(p.sampleCount)};
            } else if (stage == Stage::SSR) {
                const auto *configured = std::get_if<SsrStageParameters>(&config.parameters);
                const auto p = configured ? *configured : SsrStageParameters{};
                if (p.maxSteps > 256) {
                    commands.error = "built-in SSR supports at most 256 steps";
                    return commands;
                }
                values.settings = {p.maxDistance, p.thickness, p.stride,
                                   static_cast<float>(p.maxSteps)};
            } else if (stage == Stage::TAA) {
                const auto *configured = std::get_if<TaaStageParameters>(&config.parameters);
                const auto p = configured ? *configured : TaaStageParameters{};
                values.tuning = jitter;
                values.settings = {p.feedback, p.sharpness, p.motionRejection, p.depthRejection};
            } else if (stage == Stage::MotionBlur) {
                const auto *configured = std::get_if<MotionBlurStageParameters>(&config.parameters);
                const auto p = configured ? *configured : MotionBlurStageParameters{};
                if (!motion) {
                    commands.error = "motion blur requires motion vectors";
                    return commands;
                }
                values.settings = {p.shutterFraction, p.maxRadiusPixels, p.depthRejection,
                                   static_cast<float>(p.sampleCount)};
            } else if (stage == Stage::Exposure) {
                const auto *configured = std::get_if<ExposureStageParameters>(&config.parameters);
                const auto p =
                    configured ? *configured : ExposureStageParameters{config.exposure, 0};
                values.settings = {p.exposure, p.adaptationRate, p.darkAdaptationRate,
                                   p.compensation};
                values.tuning = {p.minExposure, p.maxExposure, p.middleGray, 0};
                values.viewport.z = exposureValid ? 1.0f : 0.0f;
                if (p.adaptationRate > 0) {
                    pipeline = extra[3];
                    pipelineDescription = &layouts->expanded[3];
                }
                if (p.metering == ExposureMetering::Histogram) {
                    if (!histograms[0] || !histograms[1]) {
                        commands.error = "histogram exposure requires compute support";
                        return commands;
                    }
                    values.metering = {p.minLogLuminance, p.maxLogLuminance, p.lowPercentile,
                                       p.highPercentile};
                    BufferDesc bins;
                    bins.size = 256 * 4;
                    bins.stride = 4;
                    bins.structuredBuffer = bins.storageBuffer = true;
                    histogram = graph.create_buffer(bins);
                    const auto parameters = graph.create_buffer(uniform(values));
                    for (std::size_t step = 0; step < 2; ++step) {
                        graph.import_resource(histograms[step], layouts->histogram[step]);
                        std::vector<DescriptorBinding> bindings{
                            {"HistogramOutput", histogram, DescriptorType::StorageBuffer, 0}};
                        std::vector<ResourceAccess> accesses{
                            {histogram, ResourceUsage::StorageWrite},
                            {histograms[step], ResourceUsage::ShaderRead}};
                        if (step) {
                            bindings.push_back({"SourceImage", source, DescriptorType::Texture, 1});
                            bindings.push_back(
                                {"Parameters", parameters, DescriptorType::UniformBuffer, 4});
                            accesses.push_back({source, ResourceUsage::ShaderRead});
                            accesses.push_back({parameters, ResourceUsage::UniformBuffer});
                        }
                        const auto name =
                            contract.name + (step ? "/histogram_build" : "/histogram_clear");
                        const auto material = graph.create_material(
                            {name, histograms[step], std::move(bindings), false});
                        accesses.push_back({material, ResourceUsage::ShaderRead});
                        const auto pass = graph.add_pass(name, std::move(accesses), {},
                                                         RenderQueue::Compute, false);
                        const DispatchDesc dispatch{step ? (sourceDesc.width + 15) / 16 : 1u,
                                                    step ? (sourceDesc.height + 15) / 16 : 1u, 1};
                        graph.set_command_recorder(pass,
                                                   [material, dispatch](auto &list, const auto &) {
                                                       list.bind_material(material);
                                                       list.dispatch(dispatch);
                                                   });
                        commands.expandedPasses.push_back(pass);
                    }
                    const auto index = p.adaptationRate > 0 ? 5u : 4u;
                    pipeline = extra[index];
                    pipelineDescription = &layouts->expanded[index];
                }
            } else if (stage == Stage::ToneMap) {
                if (aa.mode == AntiAliasing::SSAA) {
                    const auto &target = std::get<TextureDesc>(contract.outputs.at(0).description);
                    values.metering = {float(sourceDesc.width) / target.width,
                                       float(sourceDesc.height) / target.height, 0, 0};
                }
                values.settings = {config.exposure, static_cast<float>(display.toneMapper),
                                   display.contrast, display.saturation};
                values.tuning = {static_cast<float>(encoding), display.paperWhiteNits,
                                 display.peakNits, display.sharpness};
            } else if (stage == Stage::Bloom) {
                const auto *configured = std::get_if<BloomStageParameters>(&config.parameters);
                const auto p = configured ? *configured : BloomStageParameters{};
                values.settings = {p.threshold, p.knee, p.intensity,
                                   static_cast<float>(p.mipLevels)};
                values.tuning.x = p.scatter;
                std::vector<ResourceHandle> levels;
                std::vector<TextureDesc> bloomLayouts;
                levels.reserve(p.mipLevels);
                bloomLayouts.reserve(p.mipLevels);
                const auto add_bloom_pass = [&](const std::string &name, ResourceHandle target,
                                                ResourceHandle high, ResourceHandle low,
                                                std::size_t program,
                                                const TextureDesc &inputLayout) {
                    graph.import_resource(extra[program], layouts->expanded[program]);
                    auto params = values;
                    params.viewport.x = 1.0f / inputLayout.width;
                    params.viewport.y = 1.0f / inputLayout.height;
                    const auto buffer = graph.create_buffer(uniform(params));
                    std::vector<DescriptorBinding> bindings{
                        {"Source", high, DescriptorType::Texture, 0},
                        {"LinearClamp", sampler, DescriptorType::Sampler, 1},
                        {"Parameters", buffer, DescriptorType::UniformBuffer, 4}};
                    std::vector<ResourceAccess> accesses{
                        {target, ResourceUsage::ColorAttachment},
                        {high, ResourceUsage::ShaderRead},
                        {sampler, ResourceUsage::ShaderRead},
                        {buffer, ResourceUsage::UniformBuffer},
                        {extra[program], ResourceUsage::ShaderRead}};
                    if (low) {
                        bindings.push_back({"Secondary", low, DescriptorType::Texture, 3});
                        append(accesses, low, ResourceUsage::ShaderRead);
                    }
                    const auto material =
                        graph.create_material({name, extra[program], std::move(bindings), false});
                    accesses.push_back({material, ResourceUsage::ShaderRead});
                    const auto index =
                        graph.add_pass(name, std::move(accesses), {}, RenderQueue::Graphics, false);
                    graph.set_command_recorder(index, [material](auto &list, const auto &) {
                        list.bind_material(material);
                        list.draw_sprite({});
                    });
                    commands.expandedPasses.push_back(index);
                };
                auto inputLayout = sourceDesc;
                auto high = source;
                for (std::uint32_t level = 0; level < p.mipLevels; ++level) {
                    auto layout = inputLayout;
                    layout.width = std::max(1u, inputLayout.width / 2);
                    layout.height = std::max(1u, inputLayout.height / 2);
                    layout.format = "rgba16f";
                    layout.formatKind = TextureFormat::Unknown;
                    layout.hdr = true;
                    layout.renderTarget = true;
                    layout.storage = false;
                    layout.initialData.clear();
                    layout.initialSubresources.clear();
                    layout.mipLevels = 1;
                    const auto target = graph.create_texture(layout);
                    add_bloom_pass(contract.name + "/down_" + std::to_string(level), target, high,
                                   {}, level == 0 ? 0 : 1, inputLayout);
                    levels.push_back(target);
                    bloomLayouts.push_back(layout);
                    high = target;
                    inputLayout = layout;
                    if (layout.width == 1 && layout.height == 1)
                        break;
                }
                for (std::size_t level = levels.size(); level > 1; --level) {
                    const auto target = graph.create_texture(bloomLayouts[level - 2]);
                    add_bloom_pass(contract.name + "/up_" + std::to_string(level - 2), target,
                                   levels[level - 2], high, 2, inputLayout);
                    high = target;
                    inputLayout = bloomLayouts[level - 2];
                }
                source = high;
                sourceDesc = inputLayout;
                values.viewport.x = 1.0f / sourceDesc.width;
                values.viewport.y = 1.0f / sourceDesc.height;
            }
            for (const auto &output : contract.outputs) {
                const auto *texture = std::get_if<TextureDesc>(&output.description);
                if (!texture) {
                    commands.error = "built-in image stages require texture outputs";
                    return commands;
                }
                const auto attachment = static_cast<unsigned>(output.usage) -
                                        static_cast<unsigned>(ResourceUsage::ColorAttachment);
                const auto &formats = pipelineDescription->colorFormats;
                const auto expected = attachment < formats.size() ? formats[attachment]
                                                                  : pipelineDescription->colorFormat;
                if (texture->format != expected ||
                    (stage == Stage::Exposure && (texture->width != 1 || texture->height != 1))) {
                    commands.error =
                        "built-in image output format/dimensions do not match its native pipeline";
                    return commands;
                }
            }
            graph.import_resource(pipeline, *pipelineDescription);
            commands.accesses = {{pipeline, ResourceUsage::ShaderRead},
                                 {sampler, ResourceUsage::ShaderRead}};
            const auto declare = [&](ResourceHandle handle, ResourceUsage usage) {
                if (std::none_of(contract.inputs.begin(), contract.inputs.end(),
                                 [&](const auto &item) { return item.handle.id == handle.id; }))
                    append(commands.accesses, handle, usage);
            };
            declare(source, ResourceUsage::ShaderRead);
            std::vector<DescriptorBinding> bindings;
            if (!histogram)
                bindings = {{"Source", source, DescriptorType::Texture, 0},
                            {"LinearClamp", sampler, DescriptorType::Sampler, 1}};
            else {
                bindings.push_back(
                    {"LuminanceHistogram", histogram, DescriptorType::StructuredBuffer, 9});
                commands.accesses.push_back({histogram, ResourceUsage::ShaderRead});
                if (pipeline.id == extra[5].id)
                    bindings.push_back({"LinearClamp", sampler, DescriptorType::Sampler, 1});
            }
            const auto texture = [&](const char *name, ResourceHandle handle, unsigned slot) {
                bindings.push_back({name, handle, DescriptorType::Texture, slot});
                declare(handle, ResourceUsage::ShaderRead);
            };
            if (stage == Stage::SSR || stage == Stage::TAA || stage == Stage::MotionBlur)
                texture("Depth", input("depth", white), 2);
            if (stage == Stage::TAA) {
                texture("History", input("taa_history", black), 3);
                texture("MotionVectors", motion ? motion : black, 8);
            }
            if (stage == Stage::MotionBlur)
                texture("MotionVectors", motion, 8);
            if (stage == Stage::Exposure &&
                (pipeline.id == extra[3].id || pipeline.id == extra[5].id))
                texture("History", input("exposure_history", black), 3);
            if (stage == Stage::ToneMap) {
                texture("Bloom", input("bloom", black), 5);
                texture("Exposure", input("exposure", white), 6);
                texture("AmbientOcclusion", input("ssao", white), 7);
            }
            if (stage == Stage::Present &&
                (aa.mode == AntiAliasing::FXAA || aa.mode == AntiAliasing::SMAA)) {
                values.settings = {aa.fxaaThreshold, aa.fxaaMinThreshold, aa.smaaThreshold, 0};
                values.viewport.z = float(sourceDesc.width);
                values.viewport.w = float(sourceDesc.height);
                if (aa.mode == AntiAliasing::SMAA) {
                    const auto params = graph.create_buffer(uniform(values));
                    ResourceHandle previousImage = source;
                    for (unsigned j = 0; j < 2; ++j) {
                        graph.import_resource(aaPrograms[j], layouts->aa[j]);
                        TextureDesc layout;
                        layout.width = sourceDesc.width;
                        layout.height = sourceDesc.height;
                        layout.renderTarget = true;
                        const auto target = graph.create_texture(layout);
                        std::vector<DescriptorBinding> inputs{
                            {"Source", previousImage, DescriptorType::Texture, 0},
                            {"LinearClamp", sampler, DescriptorType::Sampler, 1},
                            {"Parameters", params, DescriptorType::UniformBuffer, 4}};
                        std::vector<ResourceAccess> reads{
                            {target, ResourceUsage::ColorAttachment},
                            {previousImage, ResourceUsage::ShaderRead},
                            {sampler, ResourceUsage::ShaderRead},
                            {params, ResourceUsage::UniformBuffer},
                            {aaPrograms[j], ResourceUsage::ShaderRead}};
                        if (j) {
                            for (unsigned k = 0; k < 2; ++k) {
                                graph.import_texture(tables[k], layouts->lookup[k]);
                                inputs.push_back({k ? "Search" : "Area", tables[k],
                                                  DescriptorType::Texture, 2 + k});
                                reads.push_back({tables[k], ResourceUsage::ShaderRead});
                            }
                        }
                        const auto name = contract.name + (j ? "/smaa_weights" : "/smaa_edges");
                        const auto mat =
                            graph.create_material({name, aaPrograms[j], std::move(inputs), false});
                        reads.push_back({mat, ResourceUsage::ShaderRead});
                        const auto index = graph.add_pass(name, std::move(reads), {},
                                                          RenderQueue::Graphics, false);
                        graph.set_command_recorder(index, [mat](auto &list, const auto &) {
                            list.bind_material(mat);
                            list.draw_sprite({});
                        });
                        commands.expandedPasses.push_back(index);
                        previousImage = target;
                    }
                    texture("Weights", previousImage, 2);
                }
            }
            if (stage != Stage::Present || aa.mode == AntiAliasing::FXAA ||
                aa.mode == AntiAliasing::SMAA) {
                const auto buffer = graph.create_buffer(uniform(values));
                bindings.push_back({"Parameters", buffer, DescriptorType::UniformBuffer, 4});
                commands.accesses.push_back({buffer, ResourceUsage::UniformBuffer});
            }
            const auto material = graph.create_material(
                {"builtin_" + contract.name, pipeline, std::move(bindings), false});
            commands.accesses.push_back({material, ResourceUsage::ShaderRead});
            const bool backbuffer = stage == Stage::Present && contract.outputs.empty();
            commands.record = [material, backbuffer](auto &backend, const auto &) {
                if (backbuffer)
                    backend.set_render_targets(ResourceHandle{}, ResourceHandle{}, false);
                backend.bind_material(material);
                backend.draw_sprite({});
            };
            commands.recordCommands = [material, backbuffer](auto &list, const auto &) {
                if (backbuffer)
                    list.set_render_targets({});
                list.bind_material(material);
                list.draw_sprite({});
            };
            return commands;
        };
        description.executors.push_back(std::move(executor));
    }
    return true;
}

bool TemporalRenderHistory::resize(Renderer &renderer, std::uint32_t width, std::uint32_t height) {
    if (!width || !height || width > 16384 || height > 16384)
        return false;
    if (textures_[0] && description_.width == width && description_.height == height)
        return true;
    TextureDesc description;
    description.width = width;
    description.height = height;
    description.format = "rgba16f";
    description.hdr = true;
    description.renderTarget = true;
    const auto first = renderer.create_texture(description);
    const auto second = renderer.create_texture(description);
    if (!first || !second) {
        if (first)
            renderer.release_resource(first);
        if (second)
            renderer.release_resource(second);
        return false;
    }
    release(renderer);
    textures_ = {first, second};
    description_ = description;
    return true;
}
void TemporalRenderHistory::release(Renderer &renderer) {
    for (const auto texture : textures_)
        if (texture)
            renderer.release_resource(texture);
    textures_ = {};
    valid_ = false;
    readIndex_ = 0;
}
void TemporalRenderHistory::configure(PostProcessStageDesc &stage,
                                      PostProcessStageKind kind) const {
    stage.kind = kind;
    stage.historyTexture = input();
    stage.historyOutput = output();
    stage.historyDescription = stage.historyOutputDescription = description_;
}
} // namespace shinkou::render
