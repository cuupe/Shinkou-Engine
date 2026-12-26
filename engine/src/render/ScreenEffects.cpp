#include "shinkou/render/BuiltinRenderFeatures.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace shinkou::render {
namespace {
using Stage = RenderFeatureGraphStage;
using Handle = ResourceHandle;
struct alignas(16) ScreenParameters {
    math::Vec4 viewport, settings{};
    math::Mat4 inverseProjection{}, projection{}, view{};
    math::Vec4 options{};
};
static_assert(sizeof(ScreenParameters) == 240);

Handle parameters(RenderGraph &graph, const ScreenParameters &p) {
    BufferDesc desc;
    desc.size = sizeof(p);
    desc.stride = 16;
    desc.uniformBuffer = true;
    desc.initialData.resize(sizeof(p));
    std::memcpy(desc.initialData.data(), &p, sizeof(p));
    return graph.create_buffer(std::move(desc));
}

struct Input {
    const char *name;
    Handle handle;
    unsigned slot;
};
const RenderFeatureGraphResourceContract &input(const RenderFeatureGraphStageDesc &contract,
                                                const char *name) {
    for (const auto &entry : contract.inputs)
        if (entry.name == name) return entry;
    throw std::runtime_error(std::string("screen effect requires ") + name);
}

Handle target(RenderGraph &graph, unsigned w, unsigned h, const char *format = "rgba16f") {
    TextureDesc desc;
    desc.width = w;
    desc.height = h;
    desc.renderTarget = true;
    desc.format = format;
    desc.hdr = std::string_view(format) == "rgba16f";
    return graph.create_texture(std::move(desc));
}

// All intermediate images belong to the graph. The executor only retains
// immutable programs. A failed build cannot leave stale render targets.
struct ScreenPasses {
    Renderer &renderer;
    RenderGraph &graph;
    Handle sampler;
    void draw(const std::string &name, Handle pipeline, Handle out, Handle params,
              std::initializer_list<Input> textures, bool filter, Handle second = {}) const {
        std::vector<ResourceAccess> accesses;
        std::vector<DescriptorBinding> bindings;
        accesses.reserve(textures.size() + 6);
        bindings.reserve(textures.size() + 2);
        accesses.push_back({out, ResourceUsage::ColorAttachment});
        if (second) accesses.push_back({second, ResourceUsage::ColorAttachment1});
        if (!graph.contains_resource(pipeline))
            graph.import_resource(pipeline, *renderer.resource_description(pipeline));
        accesses.push_back({pipeline, ResourceUsage::ShaderRead});
        for (const auto &tex : textures) {
            bindings.push_back({tex.name, tex.handle, DescriptorType::Texture, tex.slot});
            accesses.push_back({tex.handle, ResourceUsage::ShaderRead});
        }
        if (filter) {
            if (!graph.contains_resource(sampler))
                graph.import_resource(sampler, *renderer.resource_description(sampler));
            bindings.push_back({"LinearClamp", sampler, DescriptorType::Sampler, 1});
            accesses.push_back({sampler, ResourceUsage::ShaderRead});
        }
        if (params) {
            bindings.push_back({"ScreenParameters", params, DescriptorType::UniformBuffer, 4});
            accesses.push_back({params, ResourceUsage::UniformBuffer});
        }
        const auto material = graph.create_material({name, pipeline, std::move(bindings), false});
        accesses.push_back({material, ResourceUsage::ShaderRead});
        graph.add_pass(name, std::move(accesses), [material](auto &backend, const auto &) {
            backend.bind_material(material);
            backend.draw_sprite({});
        });
    }
};

math::Vec4 extent(const TextureDesc &d) {
    return {float(d.width), float(d.height), 1.f / d.width, 1.f / d.height};
}
} // namespace

bool BuiltinRenderFeatures::install_screen(Renderer &renderer, RenderFeatureGraphDesc &frame,
                                           bool tileMotion) {
    const auto requested = [&](Stage stage) {
        return std::any_of(frame.stages.begin(), frame.stages.end(), [&](const auto &s) {
            return s.enabled && s.stage == stage;
        }) && std::none_of(frame.executors.begin(), frame.executors.end(), [&](const auto &e) {
            return e.stage == stage;
        });
    };
    if (frame.surfaceData && requested(Stage::SSR)) {
        if (!image_program(renderer, screen_.reduce, "SCREEN_MIN", "r32f") ||
            !image_program(renderer, screen_.trace, "SCREEN_TRACE")) return false;
        RenderFeatureGraphExecutor effect;
        effect.stage = Stage::SSR;
        effect.prepare = [&renderer, screen = screen_, sampler = sampler_, view = frame.view](
                              RenderGraph &graph, const RenderFeatureGraphStageDesc &stage) {
            RenderFeatureGraphCommands result;
            const auto &config = stage.postProcess;
            if (!validate_post_process_parameters(config, result.error)) return result;
            const auto *p = std::get_if<SsrStageParameters>(&config.parameters);
            const auto settings = p ? *p : SsrStageParameters{};
            if (settings.maxSteps > 256)
                throw std::runtime_error("hierarchical SSR supports at most 256 steps");
            const auto &source = stage.inputs.at(0);
            const auto &depth = input(stage, "depth");
            const auto &surface = input(stage, "surface_data");
            const auto &layout = std::get<TextureDesc>(source.description);
            ScreenParameters data;
            data.projection = view.projectionMatrix;
            data.view = view.viewMatrix;
            if (!math::Inverse(data.projection, data.inverseProjection))
                throw std::runtime_error("singular screen projection");
            data.viewport = extent(layout);
            data.settings = {settings.maxDistance, settings.thickness, settings.stride,
                             float(settings.maxSteps)};
            const ScreenPasses pass{renderer, graph, sampler};
            auto w = layout.width, h = layout.height;
            Handle prev = depth.handle;
            std::array<Handle, 4> levels;
            for (unsigned i = 0; i < levels.size(); ++i) {
                w = (w + 1) / 2;
                h = (h + 1) / 2;
                levels[i] = target(graph, w, h, "r32f");
                pass.draw(stage.name + "/hiz_" + std::to_string(i + 1), screen.reduce, levels[i],
                          {}, {{"Source", prev, 0}}, false);
                prev = levels[i];
            }
            pass.draw(stage.name, screen.trace, stage.outputs.at(0).handle, parameters(graph, data),
                      {{"Source", source.handle, 0}, {"Depth", depth.handle, 2},
                       {"Aux", surface.handle, 3}, {"Extra", levels[0], 5},
                       {"Level4", levels[1], 6}, {"Level8", levels[2], 7},
                       {"Level16", levels[3], 8}}, true);
            return result;
        };
        frame.executors.push_back(std::move(effect));
    }
    if (tileMotion && requested(Stage::MotionBlur)) {
        if (!image_program(renderer, screen_.velocity, "SCREEN_VELOCITY", "rg16f") ||
            !image_program(renderer, screen_.neighbor, "SCREEN_NEIGHBOR", "rg16f") ||
            !image_program(renderer, screen_.blur, "SCREEN_BLUR")) return false;
        RenderFeatureGraphExecutor effect;
        effect.stage = Stage::MotionBlur;
        effect.prepare = [&renderer, screen = screen_, sampler = sampler_](
                              RenderGraph &graph, const RenderFeatureGraphStageDesc &stage) {
            RenderFeatureGraphCommands result;
            const auto &config = stage.postProcess;
            if (!validate_post_process_parameters(config, result.error)) return result;
            const auto *p = std::get_if<MotionBlurStageParameters>(&config.parameters);
            const auto settings = p ? *p : MotionBlurStageParameters{};
            const auto &motion = input(stage, "motion_vectors");
            const auto &depth = input(stage, "depth");
            const auto &layout = std::get<TextureDesc>(motion.description);
            const auto &z = std::get<TextureDesc>(depth.description);
            if (z.width != layout.width || z.height != layout.height)
                throw std::runtime_error("motion and depth dimensions differ");
            ScreenParameters data;
            data.viewport = extent(layout);
            data.settings = {settings.shutterFraction, settings.maxRadiusPixels,
                             settings.depthRejection, float(settings.sampleCount)};
            const auto params = parameters(graph, data);
            const auto w = (layout.width + 15) / 16, h = (layout.height + 15) / 16;
            const auto tile = target(graph, w, h, "rg16f"), nearby = target(graph, w, h, "rg16f");
            const ScreenPasses pass{renderer, graph, sampler};
            pass.draw(stage.name + "/tile_max", screen.velocity, tile, {},
                      {{"Source", motion.handle, 0}}, false);
            pass.draw(stage.name + "/neighbor_max", screen.neighbor, nearby, params,
                      {{"Source", tile, 0}}, false);
            pass.draw(stage.name, screen.blur, stage.outputs.at(0).handle, params,
                      {{"Source", stage.inputs.at(0).handle, 0}, {"Depth", depth.handle, 2},
                       {"Aux", motion.handle, 3}, {"Extra", nearby, 5}}, true);
            return result;
        };
        frame.executors.push_back(std::move(effect));
    }
    return true;
}

bool BuiltinRenderFeatures::install_layered_dof(Renderer &renderer, RenderFeatureGraphDesc &frame,
                                                const FilmSettings &lens) {
    if (!image_program(renderer, screen_.split, "SCREEN_SPLIT", "rgba16f", true) ||
        !image_program(renderer, screen_.gather, "SCREEN_GATHER", "rgba16f", true) ||
        !image_program(renderer, screen_.merge, "SCREEN_MERGE")) return false;
    ScreenParameters data;
    if (!math::Inverse(frame.view.projectionMatrix, data.inverseProjection)) return false;
    data.settings = {lens.focusDistance, lens.focusHalfRange, lens.aperture, lens.maxBlurPixels};
    data.options.x = float(lens.samples);
    RenderPipelineStage stage;
    stage.name = "depth_of_field";
    stage.inputs.push_back({"depth", "depth"});
    // Operate on scene-linear pixels at the same resolution as scene depth.
    frame.stages.insert(std::find_if(frame.stages.begin(), frame.stages.end(), [](const auto &node) {
        return node.stage == Stage::TAA || node.stage == Stage::Dlss || node.stage == Stage::Upscale ||
               node.stage == Stage::MotionBlur || node.stage == Stage::Bloom ||
               node.stage == Stage::Exposure || node.stage == Stage::ToneMap || node.name == "film";
    }), stage);
    RenderFeatureGraphExecutor effect;
    effect.name = stage.name;
    effect.stage = Stage::Custom;
    effect.prepare = [&renderer, screen = screen_, sampler = sampler_, data](
                          RenderGraph &graph, const RenderFeatureGraphStageDesc &stage) {
        const auto &source = stage.inputs.at(0);
        const auto &depth = input(stage, "depth");
        const auto &layout = std::get<TextureDesc>(source.description);
        const auto &z = std::get<TextureDesc>(depth.description);
        if (z.width != layout.width || z.height != layout.height)
            throw std::runtime_error("DOF requires matching color and depth dimensions");
        auto values = data;
        values.viewport = extent(layout);
        const auto params = parameters(graph, values);
        const auto w = (layout.width + 1) / 2, h = (layout.height + 1) / 2;
        const auto front = target(graph, w, h), back = target(graph, w, h);
        const auto nearBlur = target(graph, w, h), farBlur = target(graph, w, h);
        const ScreenPasses pass{renderer, graph, sampler};
        pass.draw(stage.name + "/split", screen.split, front, params,
                  {{"Source", source.handle, 0}, {"Depth", depth.handle, 2}}, false, back);
        pass.draw(stage.name + "/gather", screen.gather, nearBlur, params,
                  {{"Source", front, 0}, {"Aux", back, 3}}, true, farBlur);
        pass.draw(stage.name, screen.merge, stage.outputs.at(0).handle, params,
                  {{"Source", source.handle, 0}, {"Depth", depth.handle, 2},
                   {"Aux", nearBlur, 3}, {"Extra", farBlur, 5}}, true);
        return RenderFeatureGraphCommands{};
    };
    frame.executors.push_back(std::move(effect));
    return true;
}
} // namespace shinkou::render
