#include "shinkou/render/MotionVectorRenderer.h"
#include "BuiltinShaderSources.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include <cstring>
#include <fstream>
#include <unordered_set>
#include <utility>

namespace shinkou::render {
namespace {
ShaderDesc shader(BackendApi api, ShaderStage stage, const char *variant = nullptr) {
    if (!variant)
        variant = stage == ShaderStage::Vertex ? "MOTION_VERTEX" : "MOTION_FRAGMENT";
    ShaderDesc desc;
    desc.name = variant;
    desc.stage = stage;
    desc.profile = stage == ShaderStage::Vertex ? "vs_5_0" : "ps_5_0";
    if (api == BackendApi::Vulkan) {
        std::ifstream stream(std::string(SHINKOU_BUILTIN_SHADER_OUTPUT_DIR) + "/" + variant +
                                 ".spv",
                             std::ios::binary);
        desc.bytecode.assign(std::istreambuf_iterator<char>(stream), {});
        desc.sourceKind = ShaderSourceKind::SpirV;
    } else
        desc.source =
            std::string("#define SHINKOU_") + variant + " 1\n" + std::string(detail::motionSource);
    return desc;
}
PipelineDesc motion_pipeline(ResourceHandle vertex, ResourceHandle fragment, bool skinned) {
    static_assert(sizeof(PbrMeshVertex) == 32, "motion streams use the PBR vertex layout");
    PipelineDesc pipeline;
    pipeline.name = skinned ? "skinned_motion_vectors" : "rigid_motion_vectors";
    pipeline.vertexShader = vertex.id;
    pipeline.fragmentShader = fragment.id;
    pipeline.colorFormat = "rgba16f";
    pipeline.cullMode = "none";
    pipeline.depthWrite = false;
    // Match only surfaces that survived scene culling and alpha testing.
    pipeline.depthStencilState = DepthStencilState{true, false, CompareOp::Equal};
    pipeline.vertexLayout.bindings = {{0, sizeof(PbrMeshVertex), false, 1}};
    pipeline.vertexLayout.attributes = {{"POSITION", 0, 0, 0, VertexFormat::Float3, 0}};
    if (skinned) {
        pipeline.vertexLayout.bindings.push_back({1, sizeof(PbrMeshVertex), false, 1});
        pipeline.vertexLayout.attributes.push_back({"POSITION", 1, 1, 1, VertexFormat::Float3, 0});
    }
    return pipeline;
}
template <class T> ResourceHandle uniform(RenderGraph &graph, const T &value) {
    BufferDesc desc;
    desc.size = sizeof(value);
    desc.stride = 16;
    desc.uniformBuffer = true;
    desc.initialData.resize(sizeof(value));
    std::memcpy(desc.initialData.data(), &value, sizeof(value));
    return graph.create_buffer(desc);
}
} // namespace
bool MotionVectorRenderer::initialize(Renderer &renderer) {
    release(renderer);
    error_.clear();
    vertex_ = renderer.acquire_shader(shader(renderer.capabilities().api, ShaderStage::Vertex));
    if (!vertex_) {
        error_ = renderer.last_error();
        return false;
    }
    fragment_ = renderer.acquire_shader(shader(renderer.capabilities().api, ShaderStage::Fragment));
    if (!fragment_) {
        error_ = renderer.last_error();
        release(renderer);
        return false;
    }
    pipeline_ = renderer.acquire_pipeline(motion_pipeline(vertex_, fragment_, false));
    if (!pipeline_) {
        error_ = renderer.last_error();
        release(renderer);
        return false;
    }
    backgroundVertex_ = renderer.acquire_shader(
        shader(renderer.capabilities().api, ShaderStage::Vertex, "MOTION_BACKGROUND_VERTEX"));
    backgroundFragment_ =
        backgroundVertex_
            ? renderer.acquire_shader(shader(renderer.capabilities().api, ShaderStage::Fragment,
                                            "MOTION_BACKGROUND_FRAGMENT"))
            : ResourceHandle{};
    PipelineDesc background;
    background.name = "background_motion_vectors";
    background.vertexShader = backgroundVertex_.id;
    background.fragmentShader = backgroundFragment_.id;
    background.colorFormat = "rgba16f";
    background.depthFormat = "none";
    background.depthTest = background.depthWrite = false;
    background.cullMode = "none";
    backgroundPipeline_ =
        backgroundFragment_ ? renderer.acquire_pipeline(background) : ResourceHandle{};
    SamplerDesc point;
    point.filter = "nearest";
    point.addressU = point.addressV = point.addressW = "clamp";
    sampler_ = backgroundPipeline_ ? renderer.create_sampler(point) : ResourceHandle{};
    if (!sampler_) {
        error_ = renderer.last_error();
        release(renderer);
        return false;
    }
    return true;
}
bool MotionVectorRenderer::ensure_skinned_pipeline(Renderer &renderer) {
    if (skinnedPipeline_)
        return true;
    const auto vertex = renderer.acquire_shader(
        shader(renderer.capabilities().api, ShaderStage::Vertex, "MOTION_SKINNED_VERTEX"));
    if (vertex)
        skinnedPipeline_ = renderer.acquire_pipeline(motion_pipeline(vertex, fragment_, true));
    if (!skinnedPipeline_) {
        error_ = "skinned motion pipeline creation failed: " + renderer.last_error();
        if (vertex)
            renderer.release_resource(vertex);
        return false;
    }
    skinnedVertex_ = vertex;
    return true;
}
bool MotionVectorRenderer::record(Renderer &renderer, RenderGraph &graph, const RenderScene &scene,
                                  const RenderView &currentView,
                                  const math::Mat4 &previousViewProjection,
                                  const PreviousObjectTransforms &previousObjects,
                                  bool historyValid, ResourceHandle target, ResourceHandle depth) {
    const auto lookup = [&](const MeshRenderItem &mesh) {
        const auto found = previousObjects.find(mesh.entity);
        return found == previousObjects.end() ? nullptr : &found->second;
    };
    return record_with_lookup(renderer, graph, scene, currentView, previousViewProjection, lookup,
                              historyValid, target, depth);
}
bool MotionVectorRenderer::record_with_lookup(
    Renderer &renderer, RenderGraph &graph, const RenderScene &scene, const RenderView &currentView,
    const math::Mat4 &previousViewProjection, const PreviousTransform &lookup, bool historyValid,
    ResourceHandle target, ResourceHandle depth) {
    error_.clear();
    if (!pipeline_ || !graph.contains_resource(target) || !graph.contains_resource(depth)) {
        error_ = "motion renderer or targets are unavailable";
        return false;
    }
    const auto *pipeline = renderer.resource_description(pipeline_);
    if (!pipeline) {
        error_ = "motion pipeline was released";
        return false;
    }
    graph.import_resource(pipeline_, *pipeline);
    struct Camera {
        math::Mat4 current, previous, inverseCurrent;
        math::Vec4 position, flags;
    } camera{};
    camera.current = currentView.viewProjection;
    camera.previous = previousViewProjection;
    camera.position = {currentView.transform.position.x, currentView.transform.position.y,
                       currentView.transform.position.z, 0};
    camera.flags = {historyValid ? 1.0f : 0.0f, currentView.projection.orthographic ? 1.0f : 0.0f,
                    0, 0};
    if (!math::Inverse(currentView.viewProjection, camera.inverseCurrent)) {
        error_ = "motion camera matrix is singular";
        return false;
    }
    const auto frame = uniform(graph, camera);
    for (auto handle : {backgroundPipeline_, sampler_}) {
        const auto *description = renderer.resource_description(handle);
        if (!description) {
            error_ = "background motion resources were released";
            return false;
        }
        graph.import_resource(handle, *description);
    }
    const auto background =
        graph.create_material({"background_motion",
                               backgroundPipeline_,
                               {{"SceneDepth", depth, DescriptorType::Texture, 0},
                                {"DepthSampler", sampler_, DescriptorType::Sampler, 1},
                                {"MotionCamera", frame, DescriptorType::UniformBuffer, 2}},
                               false});
    const auto backgroundPass = graph.add_pass("motion_vectors_background",
                                               {{target, ResourceUsage::ColorAttachment},
                                                {depth, ResourceUsage::ShaderRead},
                                                {frame, ResourceUsage::UniformBuffer},
                                                {backgroundPipeline_, ResourceUsage::ShaderRead},
                                                {sampler_, ResourceUsage::ShaderRead},
                                                {background, ResourceUsage::ShaderRead}},
                                               {});
    graph.set_command_recorder(backgroundPass, [background](auto &commands, const auto &) {
        commands.bind_material(background);
        commands.draw_sprite({});
    });
    struct Draw {
        MeshDraw mesh;
        ResourceHandle material;
    };
    std::vector<Draw> draws;
    draws.reserve(scene.meshes().size());
    std::vector<ResourceAccess> accesses{{target, ResourceUsage::ColorAttachment},
                                         {depth, ResourceUsage::DepthStencil},
                                         {frame, ResourceUsage::UniformBuffer},
                                         {pipeline_, ResourceUsage::ShaderRead}};
    accesses.reserve(accesses.size() + 4 * scene.meshes().size());
    std::unordered_set<std::uint32_t> geometry;
    geometry.reserve(scene.meshes().size());
    const auto appendGeometry = [&](ResourceHandle handle, const ResourceDesc &layout,
                                    ResourceUsage usage) {
        if (geometry.insert(handle.id).second) {
            if (!graph.contains_resource(handle))
                graph.import_resource(handle, layout);
            accesses.push_back({handle, usage});
        }
    };
    bool skinnedImported = false;
    for (const auto &mesh : scene.meshes()) {
        appendGeometry(mesh.vertexBuffer, mesh.vertexDescription, ResourceUsage::VertexBuffer);
        appendGeometry(mesh.indexBuffer, mesh.indexDescription, ResourceUsage::IndexBuffer);
        const auto *previousTransform = historyValid ? lookup(mesh) : nullptr;
        bool valid = previousTransform != nullptr;
        MeshDraw draw{mesh.vertexBuffer, mesh.indexBuffer, mesh.indexCount, mesh.transform,
                      mesh.firstIndex, mesh.vertexOffset};
        auto drawPipeline = pipeline_;
        if ((mesh.skinned || mesh.previousVertexBuffer) && valid) {
            const auto *current = std::get_if<BufferDesc>(&mesh.vertexDescription);
            const auto *layout = renderer.resource_description(mesh.previousVertexBuffer);
            const auto *previous = layout ? std::get_if<BufferDesc>(layout) : nullptr;
            // A missing, stale or undersized stream invalidates reprojection.
            // Still draw the current surface to mask out background motion.
            valid = current && current->vertexBuffer && previous && previous->vertexBuffer &&
                    current->stride == sizeof(PbrMeshVertex) &&
                    previous->stride == sizeof(PbrMeshVertex) && previous->size >= current->size;
            if (valid) {
                // Import before lazy creation can relocate renderer resource descriptions.
                // Two streams may reference a single unchanged pose. Declare it only once.
                appendGeometry(mesh.previousVertexBuffer, *layout, ResourceUsage::VertexBuffer);
                if (!skinnedImported) {
                    if (!ensure_skinned_pipeline(renderer))
                        return false;
                    const auto *description = renderer.resource_description(skinnedPipeline_);
                    if (!description) {
                        error_ = "skinned motion pipeline was released";
                        return false;
                    }
                    graph.import_resource(skinnedPipeline_, *description);
                    accesses.push_back({skinnedPipeline_, ResourceUsage::ShaderRead});
                    skinnedImported = true;
                }
                drawPipeline = skinnedPipeline_;
                draw.vertexBindings = {{mesh.vertexBuffer, 0, 0},
                                       {mesh.previousVertexBuffer, 1, 0}};
            }
        }
        struct Object {
            math::Mat4 current, previous;
            math::Vec4 flags;
        };
        const auto object = uniform(graph, Object{mesh.transform,
                                                  valid ? *previousTransform : mesh.transform,
                                                  {valid ? 1.0f : 0.0f, 0, 0, 0}});
        const auto material =
            graph.create_material({"motion_object",
                                   drawPipeline,
                                   {{"MotionCamera", frame, DescriptorType::UniformBuffer, 2},
                                    {"MotionObject", object, DescriptorType::UniformBuffer, 3}},
                                   false});
        accesses.push_back({object, ResourceUsage::UniformBuffer});
        accesses.push_back({material, ResourceUsage::ShaderRead});
        draws.push_back({std::move(draw), material});
    }
    const auto pass = graph.add_pass("motion_vectors_draw", std::move(accesses), {},
                                     RenderQueue::Graphics, true, false);
    graph.set_depth_clear(pass, false);
    graph.set_command_recorder(pass, [draws = std::move(draws)](auto &commands, const auto &) {
        for (const auto &draw : draws) {
            commands.bind_material(draw.material);
            commands.draw_mesh(draw.mesh);
        }
    });
    return true;
}
void MotionVectorRenderer::release(Renderer &renderer) {
    for (const auto handle : {skinnedPipeline_, skinnedVertex_, pipeline_, fragment_, vertex_,
                              backgroundPipeline_, backgroundFragment_, backgroundVertex_, sampler_})
        if (handle)
            renderer.release_resource(handle);
    pipeline_ = fragment_ = vertex_ = {};
    skinnedPipeline_ = skinnedVertex_ = {};
    backgroundPipeline_ = backgroundFragment_ = backgroundVertex_ = sampler_ = {};
}
} // namespace shinkou::render
