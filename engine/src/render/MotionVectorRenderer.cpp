#include "shinkou/render/MotionVectorRenderer.h"
#include "BuiltinShaderSources.h"
#include "ObjectUniformPage.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include "InstanceStream.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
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
    return graph.create_buffer(std::move(desc));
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
bool MotionVectorRenderer::ensure_instanced_pipeline(Renderer &renderer, bool translation) {
    auto &pipeline = translation ? translationPipeline_ : instancedPipeline_;
    if (pipeline)
        return true;
    const auto vertex = renderer.acquire_shader(
        shader(renderer.capabilities().api, ShaderStage::Vertex,
               translation ? "MOTION_TRANSLATION_VERTEX" : "MOTION_INSTANCED_VERTEX"));
    if (vertex) {
        auto desc = motion_pipeline(vertex, fragment_, false);
        desc.name = translation ? "translation_motion_vectors" : "instanced_motion_vectors";
        pipeline = renderer.acquire_pipeline(std::move(desc));
    }
    if (!pipeline) {
        error_ = "instanced motion pipeline creation failed: " + renderer.last_error();
        if (vertex)
            renderer.release_resource(vertex);
        return false;
    }
    (translation ? translationVertex_ : instancedVertex_) = vertex;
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
    const auto lookup = [&](const MeshRenderItem &mesh) -> const math::Mat4 * {
        if (!historyValid) return nullptr;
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
        ResourceHandle pipeline, material{}, page{};
        std::uint32_t offset{};
    };
    std::vector<Draw> draws;
    // A million rigid instances can collapse to just 16 draws. Let actual
    // draw and stream counts drive growth beyond a small initial allocation.
    const auto reserve = std::min<std::size_t>(scene.meshes().size(), 512);
    draws.reserve(reserve);
    std::vector<ResourceAccess> accesses{{target, ResourceUsage::ColorAttachment},
                                         {depth, ResourceUsage::DepthStencil},
                                         {frame, ResourceUsage::UniformBuffer},
                                         {pipeline_, ResourceUsage::ShaderRead}};
    accesses.reserve(accesses.size() + 4 * reserve);
    std::unordered_set<std::uint32_t> geometry;
    geometry.reserve(reserve);
    ResourceHandle lastVertex{}, lastIndex{};
    const auto appendGeometry = [&](ResourceHandle handle, const BufferDesc &layout,
                                    ResourceUsage usage) {
        auto &last = usage == ResourceUsage::VertexBuffer ? lastVertex : lastIndex;
        if (last && last.id == handle.id) return;
        last = handle;
        if (geometry.insert(handle.id).second) {
            if (!graph.contains_resource(handle))
                graph.import_resource(handle, layout);
            accesses.push_back({handle, usage});
        }
    };
    bool skinnedImported = false;
    const bool packed = scene.meshes().size() >= detail::ObjectUniformPage::minObjects &&
                        renderer.capabilities().supportsUniformBufferRanges;
    detail::ObjectUniformPage page;
    std::size_t first = 0;
    const auto finishPage = [&](ResourceHandle object) {
        accesses.push_back({object, ResourceUsage::UniformBuffer});
        ResourceHandle rigid{}, skinned{};
        for (; first < draws.size(); ++first) {
            auto &draw = draws[first];
            auto &material = draw.pipeline.id == pipeline_.id ? rigid : skinned;
            if (!material) {
                material = graph.create_material({"motion_object", draw.pipeline,
                    {{"MotionCamera", frame, DescriptorType::UniformBuffer, 2},
                     {"MotionObject", object, DescriptorType::UniformBuffer, 3}}, false});
                accesses.push_back({material, ResourceUsage::ShaderRead});
            }
            draw.material = material;
            if (packed)
                draw.page = object;
        }
    };
    struct Object {
        math::Mat4 current, previous;
        math::Vec4 flags;
    };
    static_assert(sizeof(Object) == 144, "motion instance shader layout");
    const auto &meshes = scene.meshes();
    const auto rigidInstance = [](const MeshRenderItem &item) {
        return item.instanced && !item.skinned && !item.previousVertexBuffer &&
               !item.gpuDriven;
    };
    const auto identity = math::Mat4::Identity();
    const auto translation = [&](const math::Mat4 &m) noexcept {
        // Never approximate scale, rotation, shear or projective transforms.
        return m.m[15] == 1.f && !std::memcmp(m.m, identity.m, 12 * sizeof(float)) &&
               std::isfinite(m.m[12]) && std::isfinite(m.m[13]) && std::isfinite(m.m[14]);
    };
    struct TranslationPair {
        math::Vec4 current, previous;
    };
    static_assert(sizeof(TranslationPair) == 32, "motion translation shader layout");
    std::vector<const math::Mat4 *> history;
    bool instancesImported = false, translationsImported = false;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        const auto &mesh = meshes[i];
        if (mesh.transparent()) continue;
        appendGeometry(mesh.vertexBuffer, *mesh.vertexDescription, ResourceUsage::VertexBuffer);
        appendGeometry(mesh.indexBuffer, *mesh.indexDescription, ResourceUsage::IndexBuffer);
        // Motion only reads the resolved depth, geometry and pose history.
        // Keep equal-depth draw order even across changes of color material.
        std::size_t end = i + 1;
        if (rigidInstance(mesh)) {
            while (end < meshes.size() && end - i < 65536) {
                const auto &next = meshes[end];
                if (!rigidInstance(next) || next.transparent() ||
                    next.vertexBuffer.id != mesh.vertexBuffer.id ||
                    next.indexBuffer.id != mesh.indexBuffer.id ||
                    next.indexCount != mesh.indexCount || next.firstIndex != mesh.firstIndex ||
                    next.vertexOffset != mesh.vertexOffset)
                    break;
                ++end;
            }
        }
        if (end - i > 1) {
            if (first < draws.size())
                finishPage(page.commit(graph));
            const auto count = end - i;
            bool compact = count >= 1024 && translation(mesh.transform);
            history.clear();
            BufferDesc data;
            if (compact) {
                // Keep the already visited history pointers until this batch
                // is complete. Lookup also stages current poses and must never
                // run twice when a late rotation forces a matrix fallback.
                history.reserve(count);
                render_detail::instance_uploads().prepare(data.initialData, renderer.capabilities().api,
                                                          count * sizeof(TranslationPair));
                for (std::size_t k = 0; k < count; ++k) {
                    const auto &item = meshes[i + k];
                    const auto *previous = lookup(item);
                    history.push_back(previous);
                    if (!translation(item.transform) || (previous && !translation(*previous))) {
                        compact = false;
                        break;
                    }
                    const auto *a = item.transform.m + 12;
                    const auto *b = previous ? previous->m + 12 : a;
                    const TranslationPair pair{{a[0], a[1], a[2], previous ? 1.f : 0.f},
                                               {b[0], b[1], b[2], 0.f}};
                    std::memcpy(data.initialData.data() + k * sizeof(pair), &pair, sizeof(pair));
                }
            }
            auto &imported = compact ? translationsImported : instancesImported;
            const auto &batchPipeline = compact ? translationPipeline_ : instancedPipeline_;
            if (!imported) {
                if (!ensure_instanced_pipeline(renderer, compact))
                    return false;
                const auto *desc = renderer.resource_description(batchPipeline);
                if (!desc) {
                    error_ = "instanced motion pipeline was released";
                    return false;
                }
                graph.import_resource(batchPipeline, *desc);
                accesses.push_back({batchPipeline, ResourceUsage::ShaderRead});
                imported = true;
            }
            data.stride = compact ? sizeof(TranslationPair) : sizeof(Object);
            data.size = compact ? data.initialData.size() : count * data.stride;
            data.structuredBuffer = true;
            data.retainCpuCopy = false;
            if (!compact) {
                // Also clear all validity flags from an abandoned compact prefix.
                data.initialData.clear();
                data.initialData.resize(data.size);
                auto *dst = data.initialData.data();
                for (std::size_t k = 0; k < count; ++k) {
                    const auto &item = meshes[i + k];
                    const auto *previous = k < history.size() ? history[k] : lookup(item);
                    std::memcpy(dst + offsetof(Object, current), &item.transform, sizeof(math::Mat4));
                    std::memcpy(dst + offsetof(Object, previous), previous ? previous : &item.transform,
                                sizeof(math::Mat4));
                    if (previous) {
                        constexpr float valid = 1.0f;
                        std::memcpy(dst + offsetof(Object, flags), &valid, sizeof(valid));
                    }
                    dst += sizeof(Object);
                }
            }
            const auto objects = graph.create_buffer(std::move(data));
            const auto material = graph.create_material({"motion_instances", batchPipeline,
                {{"MotionCamera", frame, DescriptorType::UniformBuffer, 2},
                 {"motionInstances", objects, DescriptorType::StructuredBuffer, 15}}, false});
            accesses.push_back({objects, ResourceUsage::ShaderRead});
            accesses.push_back({material, ResourceUsage::ShaderRead});
            MeshDraw batch{mesh.vertexBuffer, mesh.indexBuffer, mesh.indexCount, mesh.transform,
                           mesh.firstIndex, mesh.vertexOffset};
            batch.instanceCount = static_cast<std::uint32_t>(end - i);
            draws.push_back({std::move(batch), batchPipeline, material});
            first = draws.size();
            i = end - 1;
            continue;
        }
        const auto *previousTransform = lookup(mesh);
        bool valid = previousTransform != nullptr;
        MeshDraw draw{mesh.vertexBuffer, mesh.indexBuffer, mesh.indexCount, mesh.transform,
                      mesh.firstIndex, mesh.vertexOffset};
        auto drawPipeline = pipeline_;
        if ((mesh.skinned || mesh.previousVertexBuffer) && valid) {
            const auto *current = mesh.vertexDescription.get();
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
                appendGeometry(mesh.previousVertexBuffer, *previous, ResourceUsage::VertexBuffer);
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

        const Object data{mesh.transform, valid ? *previousTransform : mesh.transform,
                          {valid ? 1.0f : 0.0f, 0, 0, 0}};
        draws.push_back({std::move(draw), drawPipeline});
        if (packed) {
            draws.back().offset = page.append(data, scene.meshes().size() - draws.size() + 1);
            if (page.full() || draws.size() == scene.meshes().size())
                finishPage(page.commit(graph));
        } else {
            finishPage(uniform(graph, data));
        }
    }
    if (packed && first<draws.size()) finishPage(page.commit(graph));
    const auto pass = graph.add_pass("motion_vectors_draw", std::move(accesses), {},
                                     RenderQueue::Graphics, true, false);
    graph.set_depth_clear(pass, false);
    graph.set_command_recorder(pass, [draws = std::move(draws)](auto &commands, const auto &) {
        commands.reserve(draws.size() * 2 + 1);
        ResourceHandle bound;
        for (const auto &draw : draws) {
            if (bound.id != draw.material.id) {
                commands.bind_material(draw.material);
                bound = draw.material;
            }
            if (draw.page)
                commands.bind_uniform_range(draw.page, 3, 0, draw.offset, detail::ObjectUniformPage::stride);
            commands.draw_mesh(draw.mesh);
        }
    });
    return true;
}
void MotionVectorRenderer::release(Renderer &renderer) {
    for (const auto handle : {translationPipeline_, translationVertex_, instancedPipeline_,
                              instancedVertex_, skinnedPipeline_, skinnedVertex_,
                              pipeline_, fragment_, vertex_,
                              backgroundPipeline_, backgroundFragment_, backgroundVertex_, sampler_})
        if (handle)
            renderer.release_resource(handle);
    pipeline_ = fragment_ = vertex_ = {};
    instancedPipeline_ = instancedVertex_ = {};
    translationPipeline_ = translationVertex_ = {};
    skinnedPipeline_ = skinnedVertex_ = {};
    backgroundPipeline_ = backgroundFragment_ = backgroundVertex_ = sampler_ = {};
}
} // namespace shinkou::render
