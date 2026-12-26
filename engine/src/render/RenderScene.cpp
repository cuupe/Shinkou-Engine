#include "shinkou/render/RenderScene.h"
#include "ForwardLightTiles.h"
#include "ObjectUniformPage.h"
#include "NativeDrawBatch.h"
#include "RenderWorkerPool.h"
#include "SceneFrustum.h"
#include "StaticCasterStream.h"
#include "ShadowAtlasCache.h"
#include "shinkou/core/Hash.h"
#include "shinkou/components/CameraComponent.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include "InstanceStream.h"
#include "shinkou/render/SkinningRenderer.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace shinkou::render {
namespace {
// Only use this for buffers that the forward renderer writes exclusively from the CPU.
// The recovery copy reflects the last successful upload, including partial updates.
bool matches_forward_buffer(const Renderer &renderer, ResourceHandle handle, const void *data,
                            std::size_t size) {
    const auto *description = renderer.resource_description(handle);
    const auto *buffer = description ? std::get_if<BufferDesc>(description) : nullptr;
    return buffer && buffer->retainCpuCopy && !buffer->storageBuffer &&
           buffer->initialData.size() >= size &&
           std::memcmp(buffer->initialData.data(), data, size) == 0;
}

std::vector<std::uint8_t> copy_forward_data(const void *data, std::size_t size) {
    std::vector<std::uint8_t> bytes(size);
    std::memcpy(bytes.data(), data, size);
    return bytes;
}

struct FrustumCorners {
    std::array<math::Vec3, 8> points{};
};

math::Mat4 transform_matrix(const math::Transform &transform) {
    return math::TransformMatrix(transform);
}

math::Vec3 light_direction(const LightRenderItem &light) {
    const auto matrix = transform_matrix(light.transform);
    return math::Normalize(math::TransformPoint(matrix, {0.0f, 0.0f, 1.0f}) -
                           light.transform.position);
}

FrustumCorners cascade_corners(const RenderView &view, float nearDistance, float farDistance) {
    // Both projection types encode width / height in the diagonal scale ratio.
    const float scaleX = std::abs(view.projectionMatrix.m[0]);
    const float ratio = scaleX > 0 ? std::abs(view.projectionMatrix.m[5]) / scaleX : 0;
    const float aspect = math::IsFinite(ratio) && ratio > 0 ? ratio : 1.0f;
    const float nearHeight =
        view.projection.orthographic
            ? view.projection.orthographicSize
            : 2.0f * nearDistance * std::tan(view.projection.verticalFieldOfView * 0.5f);
    const float farHeight =
        view.projection.orthographic
            ? view.projection.orthographicSize
            : 2.0f * farDistance * std::tan(view.projection.verticalFieldOfView * 0.5f);
    const float nearWidth = nearHeight * aspect;
    const float farWidth = farHeight * aspect;
    const auto orientation = math::Rotation(view.transform.rotation);
    const auto forward = math::TransformVector(orientation, {0, 0, 1});
    const auto right = math::TransformVector(orientation, {1, 0, 0});
    const auto up = math::TransformVector(orientation, {0, 1, 0});
    const auto nearCenter = view.transform.position + forward * nearDistance;
    const auto farCenter = view.transform.position + forward * farDistance;
    return {{{nearCenter + up * (nearHeight * 0.5f) - right * (nearWidth * 0.5f),
              nearCenter + up * (nearHeight * 0.5f) + right * (nearWidth * 0.5f),
              nearCenter - up * (nearHeight * 0.5f) - right * (nearWidth * 0.5f),
              nearCenter - up * (nearHeight * 0.5f) + right * (nearWidth * 0.5f),
              farCenter + up * (farHeight * 0.5f) - right * (farWidth * 0.5f),
              farCenter + up * (farHeight * 0.5f) + right * (farWidth * 0.5f),
              farCenter - up * (farHeight * 0.5f) - right * (farWidth * 0.5f),
              farCenter - up * (farHeight * 0.5f) + right * (farWidth * 0.5f)}}};
}

math::Mat4 view_matrix(const math::Transform &transform) {
    const math::Quat inverse{-transform.rotation.x, -transform.rotation.y, -transform.rotation.z,
                             transform.rotation.w};
    return math::Multiply(math::Rotation(inverse), math::Translation(transform.position * -1.0f));
}

using detail::ViewFrustum;

const ResourceDesc *matching_resource(const Renderer &renderer, ResourceHandle handle,
                                      ResourceKind kind) noexcept {
    return handle && handle.kind == kind ? renderer.resource_description(handle) : nullptr;
}

bool index_range_matches(const ResourceDesc &description, std::uint32_t firstIndex,
                         std::uint32_t indexCount) noexcept {
    const auto *buffer = std::get_if<BufferDesc>(&description);
    if (!buffer || !indexCount)
        return false;
    const auto capacity = buffer->size / (buffer->stride == 2 ? 2 : 4);
    return firstIndex <= capacity && indexCount <= capacity - firstIndex;
}

bool is_instance_binding(const DescriptorBinding &binding) {
    return binding.type == DescriptorType::StructuredBuffer &&
           (binding.name == "instances" || binding.name == "instanceModels" ||
            binding.name == "instanceBuffer");
}

bool has_structured_instance_binding(const MeshRenderItem &mesh) {
    const auto *material = mesh.materialDescription.get();
    if (!material)
        return false;
    return std::any_of(material->bindings.begin(), material->bindings.end(), is_instance_binding);
}

struct ObjectBinding {
    ResourceHandle buffer{};
    std::uint32_t offset{UINT32_MAX};
};

struct ObjectDraw {
    MeshDraw draw;
    ResourceHandle material;
    ObjectBinding object;
    std::uint32_t materialIndex{};
};

// Dense draws share a graph-owned upload. Keep the small/static path when
// many mesh sections use the same matrix. A null model denotes an instance
// batch whose shader reads transforms from its own structured buffer.
template <typename Model>
std::vector<ObjectBinding> pack_objects(RenderGraph &graph, bool supported, std::size_t count,
                                        Model model) {
    constexpr std::size_t minRuns = detail::ObjectUniformPage::minObjects;
    if (!supported || count < minRuns)
        return {};
    const math::Mat4 *last = nullptr;
    std::size_t runs = 0;
    for (std::size_t i = 0; i < count && runs < minRuns; ++i) {
        const auto *current = model(i);
        if (current && (!last || std::memcmp(last, current, sizeof(*current)))) {
            ++runs;
            last = current;
        }
    }
    if (runs < minRuns)
        return {};

    std::vector<ObjectBinding> bindings(count);
    std::size_t first = 0;
    detail::ObjectUniformPage page;
    const auto finish = [&](std::size_t end) {
        const auto buffer = page.commit(graph);
        for (auto i = first; i < end; ++i)
            if (bindings[i].offset != UINT32_MAX)
                bindings[i].buffer = buffer;
        first = end;
    };
    last = nullptr;
    std::uint32_t offset = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto *current = model(i);
        if (!current)
            continue;
        if (!last || std::memcmp(last, current, sizeof(*current))) {
            if (page.full())
                finish(i);
            offset = page.append(ObjectFrameData{*current}, count - i);
            last = current;
        }
        bindings[i].offset = offset;
    }
    finish(count);
    return bindings;
}

// The model matrix is the complete per-object uniform. Adjacent draws
// often use the same transform even across materials. Only reuse the last
// read-only binding in this build. No cross-frame aliases or approximate keys.
class ObjectUniform {
    ObjectFrameData last_{};
    ResourceHandle object_{};

  public:
    template <typename Create>
    ResourceHandle get(const math::Mat4 &model, Create &&create) {
        if (!object_ || std::memcmp(&last_.model, &model, sizeof(model)) != 0) {
            last_.model = model;
            object_ = create(last_);
        }
        return object_;
    }
};

class DepthUniforms {
    RenderGraph &graph_;
    ObjectUniform uniform_;

  public:
    explicit DepthUniforms(RenderGraph &graph) : graph_(graph) {}

    template <typename T> ResourceHandle create(const T &value) const {
        BufferDesc desc;
        desc.size = sizeof(value);
        desc.stride = 16;
        desc.uniformBuffer = true;
        desc.initialData.resize(sizeof(value));
        std::memcpy(desc.initialData.data(), &value, sizeof(value));
        return graph_.create_buffer(std::move(desc));
    }

    ResourceHandle object(const math::Mat4 &model) {
        return uniform_.get(model, [this](const auto &data) { return create(data); });
    }
};

struct DepthVariant {
    ResourceHandle pipeline{};
    bool masked{false};
};

DepthVariant depth_variant(const PbrMaterialLibrary *materials, ResourceHandle surface) {
    DepthVariant variant;
    if (materials)
        variant.pipeline = materials->depth_pipeline(surface, variant.masked);
    return variant;
}

// The depth prepass and each shadow tile own a separate frame uniform. Only
// the graph-owned accesses and the replay list survive pass construction.
class DepthPass {
    Renderer &renderer_;
    RenderGraph &graph_;
    ResourceHandle frame_, fallback_;
    const char *name_;
    struct CachedMaterial {
        ResourceHandle pipeline, object, surface, handle;
        std::uint32_t index{};
    };
    // Reuse opaque variants across intervening cutouts. A masked material
    // also requires the exact surface, including its texture and alpha test.
    std::array<CachedMaterial, 16> cache_{};
    std::byte scratch_[2048];
    std::pmr::monotonic_buffer_resource arena_{scratch_, sizeof(scratch_)};
    std::pmr::unordered_set<std::uint32_t> seen_{&arena_};
    std::pmr::vector<std::size_t> materialSlots_{&arena_};

    void add(ResourceHandle handle, ResourceUsage usage) {
        if (seen_.insert(handle.id).second)
            accesses.push_back({handle, usage});
    }

    void import_binding(ResourceHandle handle, ResourceUsage usage) {
        if (!graph_.contains_resource(handle))
            if (const auto *desc = renderer_.resource_description(handle))
                graph_.import_resource(handle, *desc);
        add(handle, usage);
    }

    CachedMaterial material(ResourceHandle surface, ResourceHandle object, DepthVariant variant,
                            bool instanced) {
        const auto pipeline = variant.pipeline ? variant.pipeline : fallback_;
        if (!variant.masked)
            surface = {};
        const auto half = cache_.size() / 2;
        auto &entry = cache_[variant.masked ? half + surface.id % half : pipeline.id % half];
        if (entry.handle && entry.pipeline.id == pipeline.id &&
            entry.object.id == object.id && entry.surface.id == surface.id)
            return entry;
        import_binding(pipeline, ResourceUsage::ShaderRead);
        MaterialDesc depth;
        depth.name = name_;
        depth.pipeline = pipeline;
        depth.bindings.reserve(variant.masked ? 5 : 2);
        depth.bindings.push_back({"SceneFrame", frame_, DescriptorType::UniformBuffer, 2});
        if (instanced)
            depth.bindings.push_back({"pbrInstances", object, DescriptorType::StructuredBuffer, 15});
        else
            depth.bindings.push_back({"ObjectFrame", object, DescriptorType::UniformBuffer, 3});
        if (variant.masked) {
            const auto *desc = renderer_.resource_description(surface);
            const auto *source = desc ? std::get_if<MaterialDesc>(desc) : nullptr;
            if (!source)
                return {};
            for (const auto &binding : source->bindings) {
                if (binding.space || (binding.slot != 0 && binding.slot != 1 && binding.slot != 4))
                    continue;
                const auto usage = binding.type == DescriptorType::UniformBuffer
                                       ? ResourceUsage::UniformBuffer : ResourceUsage::ShaderRead;
                if (binding.resources.empty())
                    import_binding(binding.resource, usage);
                else
                    for (auto handle : binding.resources)
                        import_binding(handle, usage);
                depth.bindings.push_back(binding);
            }
            if (depth.bindings.size() != 5)
                return {};
        }
        const auto result = graph_.create_material(std::move(depth));
        if (!result)
            return {};
        entry = {pipeline, object, surface, result, static_cast<std::uint32_t>(materialSlots_.size())};
        materialSlots_.push_back(accesses.size());
        accesses.push_back({result, ResourceUsage::ShaderRead});
        return entry;
    }

  public:
    std::vector<ResourceAccess> accesses;
    std::vector<ObjectDraw> draws;

    DepthPass(Renderer &renderer, RenderGraph &graph, ResourceHandle target, ResourceHandle frame,
              ResourceHandle fallback, const char *name, std::size_t count)
        : renderer_(renderer), graph_(graph), frame_(frame), fallback_(fallback), name_(name) {
        draws.reserve(count);
        accesses.reserve(6 + 2 * count);
        add(target, ResourceUsage::DepthStencil);
        add(frame, ResourceUsage::UniformBuffer);
    }

    void append(const MeshDraw &mesh, ResourceHandle surface, ObjectBinding object,
                DepthVariant variant, std::uint32_t mergedCount = 0,
                std::uint32_t instances = 0) {
        const auto binding = material(surface, object.buffer, variant, instances != 0);
        if (!binding.handle)
            return;
        if (draws.empty() || draws.back().object.buffer.id != object.buffer.id)
            add(object.buffer, instances ? ResourceUsage::ShaderRead : ResourceUsage::UniformBuffer);
        if (draws.empty() || draws.back().draw.vertexBuffer.id != mesh.vertexBuffer.id)
            add(mesh.vertexBuffer, ResourceUsage::VertexBuffer);
        if (draws.empty() || draws.back().draw.indexBuffer.id != mesh.indexBuffer.id)
            add(mesh.indexBuffer, ResourceUsage::IndexBuffer);
        draws.push_back({mesh, binding.handle, object, binding.index});
        if (mergedCount)
            draws.back().draw.indexCount = mergedCount;
        if (instances)
            draws.back().draw.instanceCount = instances;
    }

    // Each view needs an immutable frame binding. The caster list, alpha
    // resources and object ranges are otherwise identical across the atlas.
    std::vector<ResourceAccess> for_view(ResourceHandle frame,
                                         std::vector<ResourceHandle> &materials) const {
        auto view = accesses;
        view[1].resource = frame; // Constructor always adds target, then frame.
        materials.reserve(materialSlots_.size());
        for (auto index : materialSlots_) {
            auto &binding = view[index].resource;
            auto desc = std::get<MaterialDesc>(graph_.find_resource(binding)->description);
            desc.bindings.front().resource = frame;
            binding = graph_.create_material(std::move(desc));
            materials.push_back(binding);
        }
        return view;
    }
};

template <typename Commands>
void submit_object_draws(Commands &commands, const std::vector<ObjectDraw> &draws,
                         ResourceHandle scene = {},
                         const std::vector<ResourceHandle> *materials = nullptr) {
    ResourceHandle bound;
    ObjectBinding previous;
    using Native = render_detail::NativeDrawBatch;
    Native *native = nullptr;
    if constexpr (std::is_same_v<Commands,IRenderBackend>)
        if (draws.size()>=Native::threshold)
            native=dynamic_cast<Native *>(&commands);
    std::vector<render_detail::UniformDraw> batch;
    for (std::size_t i=0; i<draws.size(); ++i) {
        const auto &draw=draws[i];
        if (bound.id != draw.material.id) {
            commands.bind_material(materials ? (*materials)[draw.materialIndex] : draw.material);
            if (scene)
                commands.bind_uniform_buffer(scene, 2, 0);
            bound = draw.material;
            previous = {};
            if (native && draws.size()-i>=Native::threshold && draw.object.offset!=UINT32_MAX) {
                auto end=i;
                while (end<draws.size() && draws[end].material.id==draw.material.id &&
                       draws[end].materialIndex==draw.materialIndex &&
                       draws[end].object.offset!=UINT32_MAX) ++end;
                if (end-i>=Native::threshold) {
                    batch.clear();
                    batch.reserve(end-i);
                    for (auto j=i;j<end;++j)
                        batch.push_back({&draws[j].draw,draws[j].object.buffer,draws[j].object.offset});
                    if (native->draw_batch(batch.data(),batch.size())) {
                        i=end-1;
                        bound={};
                        continue;
                    }
                }
            }
        }
        const auto &object = draw.object;
        if (object.buffer.id != previous.buffer.id || object.offset != previous.offset) {
            if (object.offset != UINT32_MAX)
                commands.bind_uniform_range(object.buffer, 3, 0, object.offset,
                                            detail::ObjectUniformPage::stride);
            else if (scene)
                commands.bind_uniform_buffer(object.buffer, 3, 0);
            previous = object;
        }
        commands.draw_mesh(draw.draw);
    }
}

struct GpuInstanceData {
    math::Mat4 model{math::Mat4::Identity()};
};

struct GpuDrawArguments {
    std::uint32_t indexCount{0};
    std::uint32_t instanceCount{0};
    std::uint32_t firstIndex{0};
    std::int32_t vertexOffset{0};
    std::uint32_t firstInstance{0};
};

} // namespace

std::size_t ForwardRenderer::GpuBatchHash::operator()(const GpuBatchKey &key) const noexcept {
    std::uint64_t hash = core::legacyFnvOffset;
    for (const auto id : key) {
        hash ^= id;
        hash *= core::fnv1aPrime;
    }
    return static_cast<std::size_t>(hash);
}

std::vector<GpuLightData> make_gpu_light_data(const std::vector<LightRenderItem> &source) {
    std::vector<GpuLightData> lights;
    lights.reserve(source.size());
    for (const auto &item : source) {
        GpuLightData data;
        data.position[0] = item.transform.position.x;
        data.position[1] = item.transform.position.y;
        data.position[2] = item.transform.position.z;
        data.position[3] = static_cast<float>(item.light.type);
        const auto forward =
            math::TransformPoint(transform_matrix(item.transform), {0.0f, 0.0f, 1.0f}) -
            item.transform.position;
        const auto direction = math::Normalize(forward);
        data.direction[0] = direction.x;
        data.direction[1] = direction.y;
        data.direction[2] = direction.z;
        data.direction[3] = item.light.outerCone;
        data.colorIntensity[0] = item.light.color.x;
        data.colorIntensity[1] = item.light.color.y;
        data.colorIntensity[2] = item.light.color.z;
        data.colorIntensity[3] = item.light.intensity;
        data.parameters[0] = item.light.range;
        data.parameters[1] = item.light.innerCone;
        data.parameters[2] = item.light.castsShadow ? 1.0f : 0.0f;
        data.parameters[3] = static_cast<float>(item.entity.id);
        lights.push_back(data);
    }
    return lights;
}

RenderView make_render_view(const CameraComponent &camera, const math::Transform &pose,
                            float aspectRatio, Entity entity) {
    RenderView view;
    view.camera = entity;
    view.cameraAvailable = true;
    view.transform = pose;
    view.projection = camera;
    view.viewMatrix = view_matrix(pose);
    view.projectionMatrix =
        camera.orthographic
            ? math::Orthographic(-camera.orthographicSize * aspectRatio * .5f,
                                 camera.orthographicSize * aspectRatio * .5f,
                                 -camera.orthographicSize * .5f, camera.orthographicSize * .5f,
                                 camera.nearPlane, camera.farPlane)
            : math::Perspective(camera.verticalFieldOfView, aspectRatio, camera.nearPlane,
                                camera.farPlane);
    view.viewProjection = view.projectionMatrix * view.viewMatrix;
    return view;
}
RenderView extract_render_view(const World &world, float aspectRatio) {
    RenderView view;
    std::int64_t priority = std::numeric_limits<std::int64_t>::min();
    world.each_game_object([&](const GameObject &object) {
        const auto *camera = object.get_component<components::CameraComponent>();
        const auto *transform = object.get_component<components::TransformComponent>();
        if (!camera || !camera->enabled() || !camera->active || !object.active_in_hierarchy() ||
            !transform || (view.has_camera() && camera->priority <= priority))
            return;
        math::Transform pose;
        if (!math::Decompose(transform->world_matrix(), pose))
            return;
        pose.scale = {1, 1, 1};
        CameraComponent projection;
        projection.verticalFieldOfView = camera->fieldOfView * math::Pi / 180;
        projection.nearPlane = camera->nearPlane;
        projection.farPlane = camera->farPlane;
        projection.orthographic = camera->orthographic;
        projection.orthographicSize = camera->orthographicSize;
        view = make_render_view(projection, pose, aspectRatio);
        view.cameraObject = object.id();
        priority = camera->priority;
    });
    world.ecs().each<CameraComponent, TransformComponent>(
        [&](Entity entity, const auto &camera, const auto &transform) {
            if (view.has_camera() || !camera.active || !transform.visible)
                return;
            math::Transform pose = transform.local;
            // Runtime world matrices live in chunk memory; prefer them so camera
            // extraction does not touch the authoring hierarchy.
            if (const auto *chunkMatrix = world.ecs().try_get<ecs::LocalToWorld>(entity)) {
                math::Transform decomposed;
                if (math::Decompose(chunkMatrix->matrix, decomposed)) {
                    decomposed.scale = {1, 1, 1};
                    pose = decomposed;
                }
            }
            view = make_render_view(camera, pose, aspectRatio, entity);
        });
    return view;
}

namespace {
// Check only the small descriptions, once per distinct resource per frame.
// Handles can be reused by another Renderer or a recreated device. A matching
// handle alone never permits retaining stale metadata or descriptor arrays.
bool same_snapshot(const BufferDesc &a, const BufferDesc &b) {
    return a.size == b.size && a.stride == b.stride && a.vertexBuffer == b.vertexBuffer &&
           a.indexBuffer == b.indexBuffer && a.indirectBuffer == b.indirectBuffer &&
           a.structuredBuffer == b.structuredBuffer && a.storageBuffer == b.storageBuffer &&
           a.retainCpuCopy == b.retainCpuCopy && a.uniformBuffer == b.uniformBuffer;
}
bool same_snapshot(const MaterialDesc &a, const MaterialDesc &b) {
    const auto sameHandle = [](ResourceHandle x, ResourceHandle y) {
        return x.id == y.id && x.kind == y.kind;
    };
    if (a.name != b.name || !sameHandle(a.pipeline, b.pipeline) || a.blend != b.blend ||
        a.bindless != b.bindless || a.bindings.size() != b.bindings.size())
        return false;
    for (std::size_t i = 0; i < a.bindings.size(); ++i) {
        const auto &x = a.bindings[i], &y = b.bindings[i];
        if (x.type != y.type || x.slot != y.slot || x.space != y.space || x.count != y.count ||
            x.unbounded != y.unbounded || !sameHandle(x.resource, y.resource) || x.name != y.name ||
            !std::equal(x.resources.begin(), x.resources.end(), y.resources.begin(),
                        y.resources.end(), sameHandle))
            return false;
    }
    return true;
}
} // namespace

template <class T> void RenderScene::SnapshotPool<T>::begin() {
    // Keep only resources seen last frame. A streaming world must not grow
    // the pool with every resource that has ever crossed the frustum.
    for (auto it = entries.begin(); it != entries.end();) {
        if (it->second.seen) {
            it->second.seen = false;
            ++it;
        } else {
            it = entries.erase(it);
        }
    }
}

template <class T>
std::shared_ptr<const T> RenderScene::SnapshotPool<T>::capture(std::uint32_t id,
                                                              const ResourceDesc &source) {
    auto &entry = entries[id];
    if (!entry.seen) {
        // A scene or item copied by the caller still owns the old value.
        // Otherwise reuse its allocation and the material binding capacity.
        if (entry.value && same_snapshot(*entry.value, std::get<T>(source))) {
            entry.seen = true;
            return entry.value;
        }
        if (entry.value.use_count() != 1)
            entry.value = std::make_shared<T>();
        if constexpr (std::is_same_v<T, BufferDesc>)
            *entry.value = std::get<BufferDesc>(resource_metadata(source));
        else
            *entry.value = std::get<T>(source);
        entry.seen = true;
    }
    return entry.value;
}

void RenderScene::begin_snapshots() {
    // In a large view keep the existing slots until overwritten. Assigning
    // identical shared_ptr owners avoids three atomic release/acquire pairs
    // per placement. Only the prefix [0, visibleMeshes) is current.
    if (meshes_.size() < 1024)
        meshes_.clear();
    bufferSnapshots_.begin();
    materialSnapshots_.begin();
}

void RenderScene::snapshot_resources(MeshRenderItem &item, const ResourceDesc &vertex,
                                     const ResourceDesc &index, const ResourceDesc &material) {
    // Repeated instances and adjacent submeshes bypass the table lookups.
    const auto *last = stats_.visibleMeshes ? &meshes_[stats_.visibleMeshes - 1] : nullptr;
    item.vertexDescription = last && last->vertexBuffer.id == item.vertexBuffer.id
                                 ? last->vertexDescription
                                 : bufferSnapshots_.capture(item.vertexBuffer.id, vertex);
    item.indexDescription = last && last->indexBuffer.id == item.indexBuffer.id
                                ? last->indexDescription
                                : bufferSnapshots_.capture(item.indexBuffer.id, index);
    item.materialDescription = last && last->material.id == item.material.id
                                   ? last->materialDescription
                                   : materialSnapshots_.capture(item.material.id, material);
}

struct ShadowLayout {
    unsigned tiles{}, cascadeCount{}, directional{};
    std::array<unsigned, MaxShadowTiles> spotLights{};
};

static ShadowLayout layout_shadows(const RenderScene &scene, const ShadowSettings &settings,
                                   unsigned atlasSide, std::vector<ShadowCascade> &cascades) {
    cascades.clear();
    if (!settings.enabled || scene.lights().empty())
        return {};
    const auto nearPlane = std::max(0.001f, scene.view().projection.nearPlane);
    const auto farPlane = std::max(
        nearPlane + 0.001f, std::min(scene.view().projection.farPlane, settings.maxDistance));
    const auto directional =
        std::find_if(scene.lights().begin(), scene.lights().end(), [](const LightRenderItem &item) {
            return item.light.type == LightType::Directional && item.light.castsShadow;
        });
    const auto limit = std::min(settings.maxTiles, MaxShadowTiles);
    const auto cascadeCount = directional == scene.lights().end() ? 0u :
        std::min(limit, std::clamp(settings.cascadeCount, 1u, 8u));
    std::array<unsigned, MaxShadowTiles> spotLights{}, faces{};
    unsigned tiles = cascadeCount;
    // Keep the light buffer's order. Never allocate a partial cubemap.
    for (unsigned i=0; i<scene.lights().size() && tiles<limit; ++i) {
        const auto &item = scene.lights()[i];
        const auto &l = item.light;
        if (!l.castsShadow || !(l.intensity>0) || !(l.range>.001f) ||
            !std::isfinite(l.range) || !math::IsFinite(item.transform.position.x) ||
            !math::IsFinite(item.transform.position.y) || !math::IsFinite(item.transform.position.z))
            continue;
        if (l.type == LightType::Point && limit-tiles >= 6) {
            for (unsigned face=0; face<6; ++face) {
                faces[tiles] = face;
                spotLights[tiles++] = i;
            }
        } else if (l.type == LightType::Spot && l.outerCone>0 && l.outerCone<1 &&
                   math::LengthSquared(light_direction(item))>.5f)
            spotLights[tiles++] = i;
    }
    if (!tiles) return {};
    // With 5-13 tiles reserve the upper-left 2x2 block for the sun.
    // The first two columns on the first two rows are never assigned to local lights.
    const bool largeKey = cascadeCount==1 && settings.focusRadius>0 && tiles>=5 && tiles<=13;
    const auto tileCount = largeKey ? 4u : unsigned(std::ceil(std::sqrt(float(tiles))));
    const unsigned side = atlasSide / tileCount;
    if (!side) return {};
    const auto direction = cascadeCount ? math::Normalize(light_direction(*directional)) : math::Vec3{};
    cascades.reserve(tiles);
    for (std::uint32_t index = 0; index < cascadeCount; ++index) {
        const auto ratio = static_cast<float>(index + 1u) / static_cast<float>(cascadeCount);
        const auto previousRatio = static_cast<float>(index) / static_cast<float>(cascadeCount);
        ShadowCascade cascade;
        cascade.index = index;
        cascade.atlasLight = unsigned(directional-scene.lights().begin());
        cascade.nearDistance = nearPlane * std::pow(farPlane / nearPlane, previousRatio);
        cascade.farDistance = nearPlane * std::pow(farPlane / nearPlane, ratio);
        cascade.atlasSize = largeKey ? side*2 : side;
        cascade.atlasX = (index % tileCount) * cascade.atlasSize;
        cascade.atlasY = (index / tileCount) * cascade.atlasSize;

        math::Vec3 center{};
        float radius = 0;
        if (cascadeCount==1 && settings.focusRadius>0 &&
            std::isfinite(settings.focusRadius) && math::IsFinite(settings.focusCenter.x) &&
            math::IsFinite(settings.focusCenter.y) && math::IsFinite(settings.focusCenter.z)) {
            center = settings.focusCenter;
            radius = settings.focusRadius;
            cascade.farDistance = scene.view().projection.farPlane;
        } else {
            const auto corners =
                cascade_corners(scene.view(), cascade.nearDistance, cascade.farDistance);
            for (const auto point : corners.points)
                center += point;
            center = center / static_cast<float>(corners.points.size());
            for (const auto point : corners.points)
                radius = std::max(radius, math::Length(point - center));
            // A sphere keeps the footprint independent of camera rotation.
            radius = std::ceil(std::max(radius,1.f)*16.f)/16.f;
        }
        // A translated LookAt(center) makes the apparent snapped origin
        // move continuously in world space. Quantize in a light basis fixed
        // at world zero, reserving a border for rounding and the PCF kernel.
        const auto lightView = math::LookAt({},direction);
        auto c = math::TransformPoint(lightView,center);
        const float resolution = static_cast<float>(cascade.atlasSize);
        if (resolution>4) radius *= resolution/(resolution-4);
        const float texel = 2*radius/resolution;
        if (resolution>4 && texel>math::Epsilon) {
            c.x=std::round(c.x/texel)*texel;
            c.y=std::round(c.y/texel)*texel;
        }
        cascade.viewProjection = math::Multiply(
            math::Orthographic(c.x-radius,c.x+radius,c.y-radius,c.y+radius,
                               c.z-2*radius,c.z+2*radius),lightView);
        cascades.push_back(cascade);
    }
    for (unsigned slot=cascadeCount; slot<tiles; ++slot) {
        const auto &item = scene.lights()[spotLights[slot]];
        ShadowCascade spot;
        spot.index = slot;
        const unsigned cell = largeKey ? (slot<=2 ? slot+1 : slot+3) : slot;
        spot.atlasX = (cell % tileCount)*side;
        spot.atlasY = (cell / tileCount)*side;
        spot.atlasSize = side;
        spot.farDistance = item.light.range;
        constexpr math::Vec3 axes[] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
        const bool point = item.light.type == LightType::Point;
        spot.atlasLight = spotLights[slot];
        if (point) spot.cubeFace = faces[slot];
        spot.nearDistance = point ? std::min(.05f, spot.farDistance*.005f) : spot.farDistance*.0125f;
        const auto axis = point ? axes[spot.cubeFace] : light_direction(item);
        const auto eye = item.transform.position;
        const auto up = std::abs(axis.y) > .98f ? math::Vec3{0,0,1} : math::Vec3{0,1,0};
        // Leave a one-texel guard at cube seams for the bilinear shadow filter.
        const auto fov = point ? 2.f*std::atan(1.f+2.f/side) :
            std::clamp(item.light.outerCone*math::Pi,.002f,math::Pi-.002f);
        const auto projection = math::Perspective(fov,1.f,spot.nearDistance,spot.farDistance);
        spot.viewProjection = math::Multiply(projection,math::LookAt(eye,eye+axis,up));
        cascades.push_back(spot);
    }
    return {tiles, cascadeCount, static_cast<unsigned>(
        std::distance(scene.lights().begin(), directional)), spotLights};
}

void RenderScene::extract(const World &world, const Renderer &renderer, float aspectRatio,
                          const RenderView *overrideView) {
    extract_impl(world, renderer, aspectRatio, overrideView, nullptr);
}

void RenderScene::extract_raster(const World &world, const Renderer &renderer,
                                 const RasterExtraction &raster, const RenderView *view) {
    const float aspect = raster.height && raster.width
        ? static_cast<float>(raster.width) / raster.height : 16.f / 9.f;
    extract_impl(world, renderer, aspect, view, nullptr, &raster);
}

const std::vector<math::Vec4> &RenderScene::shadow_bounds() const {
    if (!staticCasters_) return shadowBounds_;
    staticCasters_->materialize();
    return staticCasters_->bounds;
}

const std::vector<MeshDraw> &RenderScene::shadow_meshes() const {
    if (!staticCasters_) return shadowMeshes_;
    staticCasters_->materialize();
    return staticCasters_->draws;
}

const std::vector<ResourceHandle> &RenderScene::shadow_materials() const {
    if (!staticCasters_) return shadowMaterials_;
    staticCasters_->materialize();
    return staticCasters_->materials;
}

const std::vector<std::uint32_t> &RenderScene::shadow_masks(
    const ShadowSettings &s, const TextureDesc &target) const noexcept {
    static const std::vector<std::uint32_t> none;
    const auto &a = rasterShadows_;
    if (!rasterOnly_ || !s.enabled || s.enabled != a.enabled ||
        s.maxTiles != a.maxTiles || s.cascadeCount != a.cascadeCount || s.maxDistance != a.maxDistance ||
        s.focusRadius != a.focusRadius || s.focusCenter.x != a.focusCenter.x ||
        s.focusCenter.y != a.focusCenter.y || s.focusCenter.z != a.focusCenter.z ||
        std::min(target.width, target.height) != a.atlasSize)
        return none;
    return shadowMasks_;
}

// The maximum absolute row sum of A^T A bounds its largest eigenvalue.
// Includes reflection, nonuniform scale and shear. Missing bounds stay live.
static math::Vec4 caster_bound(const MeshRenderItem &item) noexcept {
    const auto &m = item.transform;
    if (!item.boundsRadius || item.skinned || !math::IsAffine(m, 0))
        return {};
    const math::Vec3 x{m(0,0),m(1,0),m(2,0)}, y{m(0,1),m(1,1),m(2,1)}, z{m(0,2),m(1,2),m(2,2)};
    const auto xy = std::abs(math::Dot(x,y)), xz = std::abs(math::Dot(x,z)), yz = std::abs(math::Dot(y,z));
    const auto squared = std::max({math::Dot(x,x)+xy+xz, math::Dot(y,y)+xy+yz, math::Dot(z,z)+xz+yz});
    const auto p = math::TransformPoint(m, item.boundsCenter);
    const auto r = item.boundsRadius * std::sqrt(squared) *
                   (1.f + 8.f * std::numeric_limits<float>::epsilon());
    if (!std::isfinite(r) || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
        return {};
    return {p.x, p.y, p.z, r};
}

bool RenderScene::ray_eligible(const Renderer &renderer, const MeshRendererComponent &mesh) const {
    if (!mesh.visible || !matching_resource(renderer, mesh.vertexBuffer, ResourceKind::Buffer))
        return false;
    const auto *index = matching_resource(renderer, mesh.indexBuffer, ResourceKind::Buffer);
    const auto *material = matching_resource(renderer, mesh.material, ResourceKind::Material);
    return index && material && index_range_matches(*index, mesh.firstIndex, mesh.indexCount) &&
           std::get<MaterialDesc>(*material).blend == SurfaceBlend::Opaque;
}

void RenderScene::append_ray(MeshDraw &&draw, ResourceHandle material) {
    const auto slot = rayWrite_++;
    if (slot == shadowMeshes_.size()) {
        shadowMeshes_.push_back(std::move(draw));
        shadowMaterials_.push_back(material);
    } else {
        auto &old = shadowMeshes_[slot];
        if (!rayChanged_ && old.vertexBuffer.id == draw.vertexBuffer.id &&
            old.indexBuffer.id == draw.indexBuffer.id && shadowMaterials_[slot].id == material.id &&
            old.indexCount == draw.indexCount && old.firstIndex == draw.firstIndex &&
            old.vertexOffset == draw.vertexOffset &&
            std::memcmp(old.transform.m, draw.transform.m, sizeof(old.transform.m)) == 0)
            return;
        old = std::move(draw);
        shadowMaterials_[slot] = material;
    }
    rayChanged_ = true;
}

void RenderScene::store_mesh(const Renderer &renderer, const MeshRendererComponent &mesh,
                             MeshRenderItem &item, bool visible, std::uint32_t shadows,
                             RenderScene *rays) {
    if (!visible)
        ++stats_.culledMeshes;
    if (!visible && !shadows && !rays)
        return;
    // Only reuse draws accepted during this extraction. A previous frame's
    // snapshots or the unvisited suffix of the ray list can be stale.
    const auto matches = [&](const auto &draw, ResourceHandle surface) {
        return item.vertexBuffer.id == draw.vertexBuffer.id &&
               item.indexBuffer.id == draw.indexBuffer.id && item.material.id == surface.id &&
               item.vertexBuffer.kind == ResourceKind::Buffer &&
               item.indexBuffer.kind == ResourceKind::Buffer &&
               item.material.kind == ResourceKind::Material &&
               item.indexCount == draw.indexCount && item.firstIndex == draw.firstIndex;
    };
    const auto *last = stats_.visibleMeshes ? &meshes_[stats_.visibleMeshes - 1] : nullptr;
    const bool repeat = last && matches(*last, last->material);
    const bool repeatRay = !visible && !repeat && rays && rays->rayWrite_ &&
        matches(rays->shadowMeshes_[rays->rayWrite_ - 1], rays->shadowMaterials_[rays->rayWrite_ - 1]);
    const ResourceDesc *vertex{}, *index{}, *material{};
    bool opaque = repeatRay;
    if (repeat) {
        opaque = !last->transparent();
    } else if (!repeatRay) {
        vertex = matching_resource(renderer, item.vertexBuffer, ResourceKind::Buffer);
        index = matching_resource(renderer, item.indexBuffer, ResourceKind::Buffer);
        material = matching_resource(renderer, item.material, ResourceKind::Material);
        if (!vertex || !index || !material || !index_range_matches(*index, item.firstIndex, item.indexCount))
            return;
        opaque = std::get<MaterialDesc>(*material).blend == SurfaceBlend::Opaque;
    }
    if (rays && opaque)
        rays->append_ray({item.vertexBuffer, item.indexBuffer, item.indexCount, item.transform,
                          item.firstIndex, item.vertexOffset}, item.material);
    if (shadows && opaque) {
        deformedShadows_ |= item.skinned || bool(item.previousVertexBuffer);
        shadowMaterials_.push_back(item.material);
        shadowMeshes_.push_back({item.vertexBuffer, item.indexBuffer, item.indexCount,
                                 item.transform, item.firstIndex, item.vertexOffset});
        shadowBounds_.push_back(shadows == ShadowMaskAll ? caster_bound(item) : math::Vec4{});
        if (rasterOnly_)
            shadowMasks_.push_back(shadows);
    }
    if (item.skinned && (visible || opaque))
        skinnedCasters_.emplace_back(item.entity, item.vertexBuffer);
    if (!visible)
        return;
    if (repeat) {
        // Copy snapshots directly between persistent slots. Staging their
        // shared_ptrs in item would add three atomic retain/release pairs.
        const auto dst = stats_.visibleMeshes;
        if (dst == meshes_.size())
            meshes_.push_back(meshes_.back());
        else
            meshes_[dst] = meshes_[dst - 1];
        auto &placement = meshes_[dst];
        placement.entity = item.entity;
        placement.transform = item.transform;
        placement.boundsCenter = item.boundsCenter;
        placement.boundsRadius = item.boundsRadius;
        placement.vertexOffset = item.vertexOffset;
        placement.skinned = item.skinned;
        placement.previousVertexBuffer = item.previousVertexBuffer;
        placement.gpuDriven = !placement.instanced && !item.skinned && mesh.gpuDriven &&
                              has_structured_instance_binding(placement);
        ++stats_.visibleMeshes;
        return;
    }
    snapshot_resources(item, *vertex, *index, *material);
    const auto &bindings = item.materialDescription->bindings;
    item.instanced = std::any_of(bindings.begin(), bindings.end(), [](const auto &binding) {
        return binding.slot == 15 && !binding.space && binding.name == "pbrInstances" &&
               binding.type == DescriptorType::StructuredBuffer && binding.resources.empty();
    });
    item.gpuDriven = !item.instanced && !item.skinned && mesh.gpuDriven &&
                     has_structured_instance_binding(item);
    if (stats_.visibleMeshes < meshes_.size())
        meshes_[stats_.visibleMeshes] = item;
    else
        meshes_.push_back(std::move(item));
    ++stats_.visibleMeshes;
}

// ViewFrustum::intersects specialized for a translated sphere. Compute its
// center once for all views. Keep the plane tolerance and multiply each
// normal component by the radius before squaring, including at tangencies.
static bool intersects_translated(const ViewFrustum &view, math::Vec4 center,
                                  math::Vec4 magnitude, float radius) noexcept {
    const float tolerance = math::Dot(view.roundoff, magnitude);
    if (!math::IsFinite(tolerance))
        return true;
    for (const auto &plane : view.planes) {
        const float distance = math::Dot(plane, center) + tolerance;
        if (distance < 0.f &&
            distance * distance > math::LengthSquared(math::Vec3{plane.x, plane.y, plane.z} * radius))
            return false;
    }
    return true;
}

void RenderScene::extract_impl(const World &world, const Renderer &renderer, float aspectRatio,
                               const RenderView *overrideView, const SkinningRenderer *skinning,
                               const RasterExtraction *raster) {
    auto *rays = raster ? raster->rayScene : nullptr;
    if (rays == this)
        throw std::invalid_argument("ray extraction requires a distinct output scene");
    staticCasters_.reset();
    if (rays) rays->staticCasters_.reset();
    geometryRevision_ = staticGeometryRevision_ = 0;
    rayDynamicCount_ = 0;
    rayPages_.clear();
    begin_snapshots();
    shadowMeshes_.clear();
    shadowMaterials_.clear();
    shadowBounds_.clear();
    shadowMasks_.clear();
    deformedShadows_ = false;
    rasterOnly_ = raster != nullptr;
    requests_.clear();
    rasterCascades_.clear();
    skinnedCasters_.clear();
    sprites_.clear();
    lights_.clear();
    view_ = {};
    worldId_ = world.instance_id();
    stats_ = {};
    view_ = overrideView ? *overrideView : extract_render_view(world, aspectRatio);
    const ViewFrustum frustum(view_.viewProjection);
    const bool cullByView = view_.has_camera() && view_.projection.farPlane > 0.0f;

    world.ecs().each<LightComponent, TransformComponent>(
        [&](Entity entity, const LightComponent &light, const TransformComponent &transform) {
            if (!light.visible || !transform.visible)
                return;
            if (lights_.size() >= 256)
                return;
            math::Transform pose = transform.local;
            if (const auto *chunkMatrix = world.ecs().try_get<ecs::LocalToWorld>(entity)) {
                math::Transform decomposed;
                if (math::Decompose(chunkMatrix->matrix, decomposed))
                    pose = decomposed;
            }
            lights_.push_back({entity, light, pose});
        });
    std::array<ViewFrustum, MaxShadowTiles> shadowVolumes;
    std::uint64_t oldRevision = 0, oldStatic = 0;
    std::size_t priorPages = 0;
    if (rays) {
        if (!rays->geometryRevision_ || rays->worldId_ != worldId_)
            *rays = {};
        oldRevision = rays->geometryRevision_;
        if (rays->view_.worldOrigin == view_.worldOrigin)
            oldStatic = rays->staticGeometryRevision_;
        priorPages = rays->rayPages_.size();
        rays->staticGeometryRevision_ = 0;
        // Never publish a cache hit after an interrupted/failed extraction.
        rays->geometryRevision_ = 0;
        rays->worldId_ = worldId_;
        rays->view_ = view_;
        rays->lights_ = lights_;
        rays->rayWrite_ = 0;
        rays->rayChanged_ = !oldRevision;
    }
    if (raster) {
        rasterShadows_ = raster->shadows;
        layout_shadows(*this, rasterShadows_, rasterShadows_.atlasSize, rasterCascades_);
        for (const auto &cascade : rasterCascades_)
            shadowVolumes[cascade.index] = ViewFrustum(cascade.viewProjection);
    }

    const bool hasOwners = world.ecs_object_count() != 0;
    auto &meshQuery = world.ecs().store().query<MeshRendererComponent, TransformComponent>();
    constexpr std::uint32_t cameraBit = 1u << MaxShadowTiles;
    constexpr std::uint32_t preparedBit = cameraBit << 1;
    const auto pureTranslation = [](const math::Transform &pose) noexcept {
        const auto &q = pose.rotation;
        return q.w == 1.f && q.x == 0.f && q.y == 0.f && q.z == 0.f &&
               pose.scale.x == 1.f && pose.scale.y == 1.f && pose.scale.z == 1.f &&
               math::IsFinite(pose.position);
    };
    const auto bounded = [](math::Vec3 center, float radius) noexcept {
        return radius > 0.f && math::IsFinite(radius) && math::IsFinite(center);
    };
    const auto translatedMask = [&](math::Vec3 c, float radius, bool cast) noexcept {
        const math::Vec4 center{c.x, c.y, c.z, 1.f};
        const math::Vec4 magnitude{std::abs(c.x), std::abs(c.y), std::abs(c.z), 1.f};
        std::uint32_t flags = !cullByView || intersects_translated(frustum, center, magnitude, radius)
                                  ? cameraBit : 0;
        if (cast)
            for (const auto &cascade : rasterCascades_)
                if (intersects_translated(shadowVolumes[cascade.index], center, magnitude, radius))
                    flags |= 1u << cascade.index;
        return flags;
    };
    const auto extractChunk = [&](const ecs::Chunk &chunk, const MeshRendererComponent *meshes,
                                  const TransformComponent *transforms,
                                  const std::uint64_t *prepared, std::size_t firstRow) {
        // Optional columns follow exactly the same live range as the query.
        // No per-row entity-table lookup or component change stamps.
        const auto *matrices = chunk.data<ecs::LocalToWorld>();
        const auto *history = chunk.data<DeformedMeshHistory>();
        const auto *entities = chunk.entities();
        for (std::uint32_t row = 0; row < chunk.count; ++row) {
            const auto entity = entities[row];
            const auto &mesh = meshes[row];
            const auto &transform = transforms[row];
            ++stats_.extractedMeshes;
            const auto *owner = hasOwners ? world.find_object(entity) : nullptr;
            if (!mesh.visible || !transform.visible || mesh.indexCount == 0 ||
                (owner && !owner->active_in_hierarchy())) {
                ++stats_.culledMeshes;
                continue;
            }
            MeshRenderItem item;
            item.entity = entity;
            item.vertexBuffer = mesh.vertexBuffer;
            item.indexBuffer = mesh.indexBuffer;
            item.material = mesh.material;
            item.indexCount = mesh.indexCount;
            item.firstIndex = mesh.firstIndex;
            item.vertexOffset = mesh.vertexOffset;
            if (prepared) {
                const auto slot = firstRow + row;
                const auto flags = std::uint32_t(prepared[slot / 2] >> ((slot & 1) * 32));
                if (flags & preparedBit) {
                    // Keep only the mask in scratch. Expanding a translation
                    // while publishing is cheaper than staging 64 bytes per row.
                    item.transform = math::Translation(transform.local.position + math::Vec3{});
                    item.boundsCenter = mesh.boundsCenter;
                    item.boundsRadius = mesh.boundsRadius;
                    store_mesh(renderer, mesh, item, flags & cameraBit, flags & ShadowMaskAll, rays);
                    continue;
                }
            }
            // Chunk world matrix first: this is the DOTS-style path and needs no
            // authoring lookup.  Entities without one (raw ECS scene entities)
            // fall back to their local transform / GameObject matrix.
            bool translated = false;
            if (matrices) {
                item.transform = matrices[row].matrix;
            } else {
                const auto *spatial = owner ? owner->get_component<components::TransformComponent>() : nullptr;
                const auto &pose = transform.local;
                if (spatial) {
                    item.transform = spatial->world_matrix();
                } else if (pureTranslation(pose)) {
                    // The full TRS product also canonicalizes signed zero.
                    item.transform = math::Translation(pose.position + math::Vec3{});
                    translated = true;
                } else {
                    item.transform = transform_matrix(pose);
                }
            }
            if (skinning)
                skinning->resolve(item, renderer.device_generation());
            if (!item.skinned) {
                if (history)
                    item.previousVertexBuffer = history[row].previousVertices;
                item.boundsCenter = mesh.boundsCenter;
                item.boundsRadius = mesh.boundsRadius;
            }
            if (!bounded(item.boundsCenter, item.boundsRadius)) {
                item.boundsCenter = {};
                item.boundsRadius = 0;
            }
            // Transparent surfaces never contribute to shadows or ray geometry.
            // A current snapshot is sufficient to classify the rest of a run.
            const auto *last = stats_.visibleMeshes ? &meshes_[stats_.visibleMeshes - 1] : nullptr;
            const bool transparent = last && last->material.id == item.material.id &&
                                     item.material.kind == ResourceKind::Material && last->transparent();
            const bool testShadows = raster && !transparent;
            bool visible;
            std::uint32_t mask = raster || transparent ? 0 : ShadowMaskAll;
            if (translated && item.boundsRadius) {
                const auto flags = translatedMask(item.boundsCenter + transform.local.position,
                                                  item.boundsRadius, testShadows);
                visible = (flags & cameraBit) != 0;
                mask |= flags & ShadowMaskAll;
            } else {
                const auto intersects = [&](const ViewFrustum &volume) {
                    return !item.boundsRadius || volume.intersects(
                        item.transform, item.boundsCenter, item.boundsRadius);
                };
                visible = !cullByView || intersects(frustum);
                // The skinning palette supplies a conservative current-pose
                // sphere. Missing bounds already opt out of every plane test.
                if (testShadows)
                    for (const auto &cascade : rasterCascades_)
                        if (intersects(shadowVolumes[cascade.index]))
                            mask |= 1u << cascade.index;
            }
            store_mesh(renderer, mesh, item, visible, mask, transparent ? nullptr : rays);
        }
    };
    const auto &chunks = meshQuery.chunks();
    constexpr std::size_t batchSize = 128;
    for (std::size_t base = 0; base < chunks.size(); base += batchSize) {
        const auto count = std::min(batchSize, chunks.size() - base);
        std::array<std::size_t, batchSize> offsets;
        std::size_t words = 0, candidates = 0;
        if (!hasOwners && !skinning && rasterCascades_.size() >= 4 && count >= 16) {
            for (std::size_t i = 0; i < count; ++i) {
                const auto &chunk = *chunks[base + i];
                offsets[i] = SIZE_MAX;
                if (chunk.data<ecs::LocalToWorld>() || chunk.data<DeformedMeshHistory>())
                    continue;
                // Two rows share a word. Start every chunk on its own word.
                offsets[i] = words;
                words += (chunk.count + 1) / 2;
                candidates += chunk.count;
            }
        }
        auto *pool = candidates >= 4096 ? render_detail::default_pool() : nullptr;
        const bool parallel = pool && !pool->is_worker_thread();
        if (parallel) {
            // Static page classification starts only after the dynamic prefix
            // has been published, so both phases can share this allocation.
            pageScratch_.assign(words, 0);
            render_detail::run_group(pool, 0, count, [&](std::size_t i) noexcept {
                if (offsets[i] == SIZE_MAX)
                    return;
                auto &physical = *chunks[base + i];
                auto *result = pageScratch_.data() + offsets[i];
                meshQuery.visit(physical, [&](const ecs::Chunk &range) {
                    const auto *meshes = range.data<MeshRendererComponent>();
                    const auto *transforms = range.data<TransformComponent>();
                    const auto first = std::size_t(range.entities() - physical.entities());
                    for (std::size_t row = 0; row < range.count; ++row) {
                        const auto &m = meshes[row];
                        const auto &t = transforms[row];
                        if (!m.visible || !t.visible || !m.indexCount || !pureTranslation(t.local) ||
                            !bounded(m.boundsCenter, m.boundsRadius))
                            continue;
                        const auto flags = preparedBit |
                            translatedMask(m.boundsCenter + t.local.position, m.boundsRadius, true);
                        const auto slot = first + row;
                        result[slot / 2] |= std::uint64_t(flags) << ((slot & 1) * 32);
                    }
                });
            }, true);
        }
        // Query::visit preserves enabled ranges and ECS order. Only the caller
        // touches caches, output arrays, counters and the ray revision.
        for (std::size_t i = 0; i < count; ++i) {
            auto &physical = *chunks[base + i];
            const auto *prepared = parallel && offsets[i] != SIZE_MAX
                                 ? pageScratch_.data() + offsets[i] : nullptr;
            meshQuery.visit(physical, [&](const ecs::Chunk &range) {
                extractChunk(range, range.data<MeshRendererComponent>(),
                             range.data<TransformComponent>(), prepared,
                             std::size_t(range.entities() - physical.entities()));
            });
        }
    }

    if (rays) {
        if (rays->rayWrite_ != rays->rayDynamicCount_)
            oldStatic = 0;
        rays->rayDynamicCount_ = rays->rayWrite_;
    }
    extract_pages(world, renderer, raster);
    meshes_.resize(stats_.visibleMeshes);
    if (rays) {
        static std::atomic<std::uint64_t> nextRevision{1};
        if (rays->shadowMeshes_.size() != rays->rayWrite_) {
            rays->rayChanged_ = true;
            rays->shadowMeshes_.resize(rays->rayWrite_);
            rays->shadowMaterials_.resize(rays->rayWrite_);
        }
        if (rays->rayWrite_ > rays->rayDynamicCount_) {
            const bool unchanged = oldStatic && !stats_.rayPagesRebuilt &&
                                   priorPages == rays->rayPages_.size();
            rays->staticGeometryRevision_ = unchanged ? oldStatic :
                nextRevision.fetch_add(1, std::memory_order_relaxed);
        }
        stats_.rayMeshes = rays->rayWrite_;
        rays->stats_ = stats_;
        rays->geometryRevision_ = rays->rayChanged_
            ? nextRevision.fetch_add(1, std::memory_order_relaxed) : oldRevision;
    }

    world.ecs().each<SpriteRendererComponent, TransformComponent>(
        [&](Entity entity, const SpriteRendererComponent &sprite,
            const TransformComponent &transform) {
            if (!sprite.visible || !transform.visible)
                return;
            SpriteRenderItem item;
            item.entity = entity;
            item.texture = sprite.texture;
            item.material = sprite.material;
            item.position = {transform.local.position.x, transform.local.position.y};
            if (const auto *chunkMatrix = world.ecs().try_get<ecs::LocalToWorld>(entity)) {
                item.position = {chunkMatrix->matrix.m[12], chunkMatrix->matrix.m[13]};
            }
            item.size = sprite.size;
            item.rotation = sprite.rotation;
            if (view_.has_camera() && view_.projection.farPlane > 0.0f) {
                const auto distance =
                    math::Length(transform.local.position - view_.transform.position);
                if (distance > view_.projection.farPlane)
                    return;
            }
            const auto *texture = matching_resource(renderer, item.texture, ResourceKind::Texture2D);
            const auto *material = matching_resource(renderer, item.material, ResourceKind::Material);
            if (!texture || !material)
                return;
            item.textureDescription = resource_metadata(*texture);
            item.materialDescription = resource_metadata(*material);
            sprites_.push_back(std::move(item));
            ++stats_.extractedSprites;
        });
}

ResourceHandle ForwardRenderer::prepare_light_tiles(Renderer &renderer, RenderGraph &graph,
                                                    const RenderView &view,
                                                    const std::vector<GpuLightData> &lights) {
    if (!view.has_camera() || view.projection.orthographic)
        return {};
    auto &cache = lightTiles_;
    const auto revision = renderer.retained_data_revision(lightBuffer_);
    const auto &camera = view.projection;
    const auto &eye = view.transform.position;
    const bool same = revision && revision == cache.lightRevision && cache.count == lights.size() &&
                      camera.lightDepthBins == cache.depthBins && camera.nearPlane == cache.nearPlane &&
                      camera.farPlane == cache.farPlane && eye.x == cache.eye.x &&
                      eye.y == cache.eye.y && eye.z == cache.eye.z &&
                      !std::memcmp(&cache.projection, &view.viewProjection, sizeof(cache.projection));
    const auto import = [&](const BufferDesc &buffer) {
        BufferDesc metadata;
        metadata.size = buffer.size;
        metadata.stride = buffer.stride;
        metadata.structuredBuffer = true;
        graph.import_resource(cache.resident, metadata);
        return cache.resident;
    };
    if (same) {
        if (!cache.tiled)
            return {};
        if (cache.maskRevision &&
            renderer.retained_data_revision(cache.resident) == cache.maskRevision)
            return import(std::get<BufferDesc>(*renderer.resource_description(cache.resident)));
    }
    // Only promote a repeated key. Keep at most one allocation when the
    // camera starts moving again, without retiring a buffer on every jitter.
    cache.lightRevision = revision;
    cache.count = lights.size();
    cache.projection = view.viewProjection;
    cache.eye = eye;
    cache.nearPlane = camera.nearPlane;
    cache.farPlane = camera.farPlane;
    cache.depthBins = camera.lightDepthBins;
    cache.maskRevision = 0;
    render_detail::ForwardLightTiles tiles;
    cache.tiled = tiles.build(view, lights, camera.lightDepthBins);
    if (!cache.tiled)
        return {};
    auto buffer = tiles.description(lights);
    if (same && (!cache.resident || !graph.contains_resource(cache.resident))) {
        if (const auto next = renderer.create_buffer(buffer)) {
            if (cache.resident)
                renderer.destroy_resource(cache.resident);
            cache.resident = next;
            cache.maskRevision = renderer.retained_data_revision(next);
            return import(buffer);
        }
    }
    return graph.create_buffer(std::move(buffer));
}

// A translated pipeline consumes one float4 per instance. Keep the exact
// matrix layout for an entire run if even one basis is non-identity.
template <class At>
static BufferDesc instance_transforms(BackendApi api, std::size_t count, bool &compact, At at) {
    BufferDesc models;
    models.structuredBuffer = true;
    models.retainCpuCopy = false;
    if (compact) {
        const auto identity = math::Mat4::Identity();
        models.stride = sizeof(math::Vec4);
        render_detail::instance_uploads().prepare(models.initialData, api, count * models.stride);
        models.size = models.initialData.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto &m = at(i);
            if (m.m[15] != 1.f || std::memcmp(m.m, identity.m, 12 * sizeof(float)) ||
                !std::isfinite(m.m[12]) || !std::isfinite(m.m[13]) || !std::isfinite(m.m[14])) {
                compact = false;
                break;
            }
            std::memcpy(models.initialData.data() + i * models.stride, m.m + 12, models.stride);
        }
        if (compact) return models;
    }
    models.stride = sizeof(math::Mat4);
    render_detail::instance_uploads().prepare(models.initialData, api, count * models.stride);
    models.size = models.initialData.size();
    for (std::size_t i = 0; i < count; ++i)
        std::memcpy(models.initialData.data() + i * models.stride, &at(i), models.stride);
    return models;
}

void ForwardRenderer::build(Renderer &renderer, const RenderScene &scene,
                            ResourceHandle colorTarget, const TextureDesc &colorDescription,
                            ResourceHandle depthTarget, const TextureDesc &depthDescription,
                            const GpuDrivenSettings &gpuDriven, RenderGraph *graphOverride,
                            const RenderView *viewOverride, bool preserveDepth,
                            float materialMipBias, ResourceHandle surfaceInfo,
                            const PbrMaterialLibrary *surfaces) {
    auto &graph = graphOverride ? *graphOverride : renderer.graph();
    const auto firstPass = graph.passes().size();
    const auto &view = viewOverride ? *viewOverride : scene.view();
    const auto lights = make_gpu_light_data(scene.lights());
    tiledLights_ = {};
    tiledGeneration_ = graph.generation();
    SceneFrameData frameData;
    frameData.viewProjection = view.viewProjection;
    frameData.lightingParameters[0] = static_cast<float>(scene.lights().size());
    frameData.lightingParameters[1] = materialMipBias;
    if (view.has_camera() && std::isfinite(view.fog.density) && view.fog.density > 0) {
        frameData.lightingParameters[2] = view.fog.density;
        frameData.lightingParameters[3] = std::isfinite(view.fog.timeSeconds) ? view.fog.timeSeconds : 0.f;
    }
    frameData.cameraPositionAndFlags[0] = view.transform.position.x;
    frameData.cameraPositionAndFlags[1] = view.transform.position.y;
    frameData.cameraPositionAndFlags[2] = view.transform.position.z;
    frameData.cameraPositionAndFlags[3] = view.has_camera() ? 1.0f : 0.0f;
    if (!sceneBuffer_) {
        sceneBufferDescription_ = {sizeof(frameData), sizeof(float) * 4, false, false,
                                   copy_forward_data(&frameData, sizeof(frameData))};
        sceneBufferDescription_.uniformBuffer = true;
        sceneBuffer_ = renderer.create_buffer(sceneBufferDescription_);
        if (!sceneBuffer_)
            return;
    } else if (!matches_forward_buffer(renderer, sceneBuffer_, &frameData, sizeof(frameData)) &&
               !renderer.update_buffer(
                   {sceneBuffer_, 0, copy_forward_data(&frameData, sizeof(frameData))})) {
        return;
    }

    // Keep one deterministic zero light record when the scene has no lights.
    // Materials can therefore retain a stable structured-buffer binding and
    // never observe the previous frame's light data.
    const GpuLightData emptyLight{};
    const auto *lightData = lights.empty() ? &emptyLight : lights.data();
    const auto lightSize = std::max<std::size_t>(1, lights.size()) * sizeof(GpuLightData);
    if (!lightBuffer_ || lightBufferDescription_.size < lightSize) {
        BufferDesc next;
        next.size = lightSize;
        next.stride = sizeof(GpuLightData);
        next.initialData = copy_forward_data(lightData, lightSize);
        next.structuredBuffer = true;
        const auto replacement = renderer.create_buffer(next);
        if (!replacement)
            return;
        if (lightBuffer_)
            renderer.destroy_resource(lightBuffer_);
        lightBuffer_ = replacement;
        lightBufferDescription_ = {};
        lightBufferDescription_.size = next.size;
        lightBufferDescription_.stride = next.stride;
        lightBufferDescription_.structuredBuffer = true;
    } else if (!matches_forward_buffer(renderer, lightBuffer_, lightData, lightSize) &&
               !renderer.update_buffer(
                   {lightBuffer_, 0, copy_forward_data(lightData, lightSize)})) {
        return;
    }

    graph.import_texture(colorTarget, colorDescription);
    graph.import_resource(sceneBuffer_, sceneBufferDescription_);
    if (lightBuffer_)
        graph.import_resource(lightBuffer_, lightBufferDescription_);
    bool checkedTiles = false;
    const auto bindLights = [&](DescriptorBinding &binding) {
        if (binding.type != DescriptorType::StructuredBuffer || !lightBuffer_)
            return;
        if (binding.name == "lights" || binding.name == "lightBuffer") {
            binding.resource = lightBuffer_;
        } else if (binding.name == "tiledLights" && binding.slot == 5 && !binding.space &&
                   binding.resources.empty()) {
            if (!checkedTiles && lights.size() >= render_detail::ForwardLightTiles::threshold) {
                checkedTiles = true;
                tiledLights_ = prepare_light_tiles(renderer, graph, view, lights);
            }
            binding.resource = tiledLights_ ? tiledLights_ : lightBuffer_;
        }
    };
    if (!identityObjectBuffer_) {
        ObjectFrameData objectData;
        std::vector<std::uint8_t> objectBytes(sizeof(objectData));
        std::memcpy(objectBytes.data(), &objectData, objectBytes.size());
        identityObjectDescription_ = {sizeof(objectData), sizeof(float) * 4, false, false,
                                      objectBytes};
        identityObjectDescription_.uniformBuffer = true;
        identityObjectBuffer_ = renderer.create_buffer(identityObjectDescription_);
    }
    graph.import_resource(identityObjectBuffer_, identityObjectDescription_);
    if (depthTarget)
        graph.import_resource(depthTarget, depthDescription);

    const bool currentShadows =
        shadowGeneration_ == graph.generation() && graph.contains_resource(shadowFrame_);
    const auto bindForward = [&](MaterialDesc &material) {
        if (surfaceInfo) {
            const auto mrt = surfaces ? surfaces->surface_pipeline(material.pipeline) : ResourceHandle{};
            if (!mrt) throw std::runtime_error("missing forward surface permutation");
            material.pipeline = mrt;
        }
        if (!currentShadows)
            return;
        for (auto &binding : material.bindings) {
            if (binding.name == "ShadowAtlas" && binding.type == DescriptorType::Texture)
                binding.resource = shadowAtlas_;
            if (binding.name == "ShadowFrame" && binding.type == DescriptorType::UniformBuffer)
                binding.resource = shadowFrame_;
        }
    };

    const auto append_material_dependencies = [&](const MaterialDesc &material, const auto &add) {
        const auto append = [&](ResourceHandle handle, ResourceUsage usage) {
            if (!handle)
                return;
            if (!graph.contains_resource(handle)) {
                const auto *description = renderer.resource_description(handle);
                if (description)
                    graph.import_resource(handle, *description);
            }
            add(handle, usage);
        };
        append(material.pipeline, ResourceUsage::ShaderRead);
        for (const auto &binding : material.bindings) {
            const auto usage = binding.type == DescriptorType::UniformBuffer
                                   ? ResourceUsage::UniformBuffer
                                   : ResourceUsage::ShaderRead;
            if (binding.resources.empty())
                append(binding.resource, usage);
            else
                for (const auto handle : binding.resources)
                    append(handle, usage);
        }
    };

    ++buildSerial_;
    ObjectUniform uniform;
    const auto objectBufferFor = [&](const MeshRenderItem &mesh, const ObjectFrameData &objectData) {
        const auto existing = objectBuffers_.find(mesh.entity);
        if (existing == objectBuffers_.end()) {
            BufferDesc uniformDescription{sizeof(objectData), sizeof(float) * 4, false, false,
                                          copy_forward_data(&objectData, sizeof(objectData))};
            uniformDescription.uniformBuffer = true;
            const auto handle = renderer.create_buffer(uniformDescription);
            if (handle)
                objectBuffers_.emplace(mesh.entity, ObjectBuffer{handle, buildSerial_});
            return handle;
        }
        existing->second.lastSeen = buildSerial_;
        const auto handle = existing->second.handle;
        if (!matches_forward_buffer(renderer, handle, &objectData, sizeof(objectData)) &&
            !renderer.update_buffer({handle, 0, copy_forward_data(&objectData, sizeof(objectData))}))
            return ResourceHandle{};
        return handle;
    };

    std::vector<const MeshRenderItem *> sortedMeshes;
    sortedMeshes.reserve(scene.meshes().size());
    const auto sameBatch = [](const MeshRenderItem &a, const MeshRenderItem &b) {
        return a.material.id == b.material.id && a.vertexBuffer.id == b.vertexBuffer.id &&
               a.indexBuffer.id == b.indexBuffer.id && a.gpuDriven == b.gpuDriven;
    };
    const auto sameRange = [](const MeshRenderItem &a, const MeshRenderItem &b) {
        return a.indexCount == b.indexCount && a.firstIndex == b.firstIndex &&
               a.vertexOffset == b.vertexOffset;
    };
    // Discover already ordered, equal-range spans while filtering. A bound
    // on span count keeps irregular or fully dynamic meshes on the normal sort.
    struct Span { std::size_t first, end; };
    std::vector<Span> spans;
    std::vector<std::size_t> batchEnds;
    const auto limit = scene.meshes().size() / 8;
    bool collect = limit >= 64;
    if (collect) spans.reserve(std::min<std::size_t>(limit, 1024));
    bool hasUniformObjects = false;
    for (const auto &mesh : scene.meshes()) {
        if (mesh.transparent()) continue;
        if (collect) {
            const auto n = sortedMeshes.size();
            if (n && sameBatch(*sortedMeshes.back(), mesh) && sameRange(*sortedMeshes.back(), mesh) &&
                sortedMeshes.back()->entity.id < mesh.entity.id) {
                spans.back().end = n + 1;
            } else if (spans.size() < limit) {
                spans.push_back({n, n + 1});
            } else {
                collect = false;
            }
        }
        sortedMeshes.push_back(&mesh);
        hasUniformObjects |= !mesh.instanced && !mesh.gpuDriven;
    }
    const auto drawOrder = [](const auto *lhs, const auto *rhs) {
        if (lhs->material.id != rhs->material.id)
            return lhs->material.id < rhs->material.id;
        if (lhs->vertexBuffer.id != rhs->vertexBuffer.id)
            return lhs->vertexBuffer.id < rhs->vertexBuffer.id;
        if (lhs->indexBuffer.id != rhs->indexBuffer.id)
            return lhs->indexBuffer.id < rhs->indexBuffer.id;
        if (lhs->gpuDriven != rhs->gpuDriven)
            return lhs->gpuDriven < rhs->gpuDriven;
        return lhs->entity.id < rhs->entity.id;
    };
    bool disjoint = collect && !spans.empty() && spans.size() <= sortedMeshes.size() / 8;
    if (disjoint) {
        std::sort(spans.begin(), spans.end(), [&](Span a, Span b) {
            return drawOrder(sortedMeshes[a.first], sortedMeshes[b.first]);
        });
        for (std::size_t i = 1; i < spans.size(); ++i)
            if (!drawOrder(sortedMeshes[spans[i - 1].end - 1], sortedMeshes[spans[i].first])) {
                disjoint = false;
                break;
            }
    }
    if (disjoint) {
        // Preserve the original batch boundaries and the 65,536 split.
        // Only skip the per-object range scan if every span of a batch
        // has exactly the same index range.
        std::vector<const MeshRenderItem *> ordered;
        ordered.reserve(sortedMeshes.size());
        bool uniformRanges = true;
        for (const auto span : spans) {
            const auto &first = *sortedMeshes[span.first];
            if (ordered.empty() || !sameBatch(*ordered.back(), first))
                batchEnds.push_back(span.end - span.first + ordered.size());
            else {
                uniformRanges &= sameRange(*ordered.back(), first);
                batchEnds.back() += span.end - span.first;
            }
            ordered.insert(ordered.end(), sortedMeshes.begin() + span.first, sortedMeshes.begin() + span.end);
        }
        if (!uniformRanges) batchEnds.clear();
        sortedMeshes.swap(ordered);
    } else if (!std::is_sorted(sortedMeshes.begin(), sortedMeshes.end(), drawOrder)) {
        std::sort(sortedMeshes.begin(), sortedMeshes.end(), drawOrder);
    }
    std::size_t batchIndex = 0;
    const auto capabilities = renderer.capabilities();
    const bool indirect = gpuDriven.preferIndirect && capabilities.supportsIndirectFirstInstance;
    bool canCull = false;
    if (indirect && gpuDriven.enabled && gpuDriven.cullingPipeline && capabilities.supportsCompute) {
        const auto *description = renderer.resource_description(gpuDriven.cullingPipeline);
        const auto *pipeline = description ? std::get_if<PipelineDesc>(description) : nullptr;
        if (pipeline && pipeline->computeShader) {
            graph.import_resource(gpuDriven.cullingPipeline, *description);
            canCull = true;
        }
    }
    const auto packed = pack_objects(graph, hasUniformObjects && capabilities.supportsUniformBufferRanges,
                                     sortedMeshes.size(), [&](std::size_t index) {
        const auto &mesh = *sortedMeshes[index];
        return mesh.gpuDriven || mesh.instanced ? nullptr : &mesh.transform;
    });

    // Adjacent ordinary batches use one attachment set. Flush at an indirect
    // batch so its compute dependencies and the original draw order survive.
    bool colorTargetCleared = false;
    std::vector<ObjectDraw> opaque;
    std::vector<ResourceAccess> reads;
    std::unordered_set<std::uint32_t> seen;
    ResourceHandle lastSurface{}, graphMaterial{};
    const auto read = [&](ResourceHandle handle, ResourceUsage usage) {
        if (seen.insert(handle.id).second)
            reads.push_back({handle, usage});
    };
    const auto flush = [&] {
        if (opaque.empty())
            return;
        graph.add_pass("mesh_batch_" + std::to_string(lastSurface.id), std::move(reads),
                       [draws = std::move(opaque), scene = sceneBuffer_](auto &backend, const auto &) {
                           submit_object_draws(backend, draws, scene);
                       },
                       RenderQueue::Graphics, true, !colorTargetCleared);
        opaque.clear();
        reads.clear();
        seen.clear();
        lastSurface = {};
        colorTargetCleared = true;
    };
    for (std::size_t offset = 0; offset < sortedMeshes.size();) {
        const auto start = offset;
        const auto &first = *sortedMeshes[start];
        const auto material = first.material;
        const auto vertexBuffer = first.vertexBuffer;
        const auto indexBuffer = first.indexBuffer;
        const bool gpuDrivenMesh = first.gpuDriven;
        if (!graph.contains_resource(vertexBuffer))
            graph.import_resource(vertexBuffer, *first.vertexDescription);
        if (!graph.contains_resource(indexBuffer))
            graph.import_resource(indexBuffer, *first.indexDescription);
        if (!batchEnds.empty())
            offset = batchEnds[batchIndex++];
        else
            while (offset < sortedMeshes.size() && sameBatch(first, *sortedMeshes[offset]))
                ++offset;
        const auto count = offset - start;
        if (gpuDrivenMesh) {
            flush();
            // Different submesh ranges share the stream but keep their own
            // draw arguments. Equality of all three handles identifies a batch.
            const GpuBatchKey key{material.id, vertexBuffer.id, indexBuffer.id};
            const auto batchId = std::to_string(GpuBatchHash{}(key));
            std::vector<std::uint8_t> instanceBytes(count * sizeof(GpuInstanceData));
            std::vector<std::uint8_t> argumentBytes(indirect ? count * sizeof(GpuDrawArguments) : 0);
            std::vector<MeshDraw> directDraws;
            bool computeCulling = canCull;
            for (std::size_t index = 0; index < count; ++index) {
                const auto &mesh = *sortedMeshes[start + index];
                computeCulling = computeCulling && mesh.boundsRadius > 0;
                const GpuInstanceData instance{mesh.transform};
                std::memcpy(instanceBytes.data() + index * sizeof(instance), &instance,
                            sizeof(instance));
                const auto firstInstance = static_cast<std::uint32_t>(index);
                if (indirect) {
                    const GpuDrawArguments arguments{mesh.indexCount, 1u, mesh.firstIndex,
                                                     mesh.vertexOffset, firstInstance};
                    std::memcpy(argumentBytes.data() + index * sizeof(arguments), &arguments,
                                sizeof(arguments));
                } else if (!directDraws.empty() && directDraws.back().indexCount == mesh.indexCount &&
                           directDraws.back().firstIndex == mesh.firstIndex &&
                           directDraws.back().vertexOffset == mesh.vertexOffset) {
                    ++directDraws.back().instanceCount;
                } else {
                    // Direct draws support nonzero firstInstance even when indirect draws do not.
                    directDraws.push_back({vertexBuffer, indexBuffer, mesh.indexCount,
                                           mesh.transform, mesh.firstIndex, mesh.vertexOffset, {},
                                           1u, firstInstance});
                }
            }
            auto gpuIt = gpuBatches_.find(key);
            // Keep the previous pair if allocation or upload fails during replacement.
            if (gpuIt != gpuBatches_.end())
                gpuIt->second.lastSeen = buildSerial_;
            if (gpuIt == gpuBatches_.end() ||
                gpuIt->second.instanceDescription.size < instanceBytes.size() ||
                gpuIt->second.argumentDescription.size < argumentBytes.size() ||
                gpuIt->second.argumentDescription.indirectBuffer != indirect ||
                gpuIt->second.argumentDescription.storageBuffer != computeCulling) {
                // Keep the old pair alive until the entire replacement is available.
                GpuBatchResources resources;
                resources.lastSeen = buildSerial_;
                resources.instanceDescription = {instanceBytes.size(), sizeof(GpuInstanceData),
                                                 false, false, {}, false, true};
                // Renderer owns the recovery copy. Keep metadata only in this cache.
                resources.instanceDescription.initialData.swap(instanceBytes);
                resources.instanceBuffer = renderer.create_buffer(resources.instanceDescription);
                resources.instanceDescription.initialData.swap(instanceBytes);
                if (!resources.instanceBuffer)
                    continue;
                if (indirect) {
                    resources.argumentDescription = {argumentBytes.size(), sizeof(GpuDrawArguments),
                                                     false, false, {}, true, computeCulling,
                                                     computeCulling};
                    resources.argumentDescription.initialData.swap(argumentBytes);
                    resources.argumentBuffer = renderer.create_buffer(resources.argumentDescription);
                    resources.argumentDescription.initialData.swap(argumentBytes);
                    if (!resources.argumentBuffer) {
                        renderer.destroy_resource(resources.instanceBuffer);
                        continue;
                    }
                }
                if (gpuIt == gpuBatches_.end()) {
                    gpuIt = gpuBatches_.emplace(key, std::move(resources)).first;
                } else {
                    std::swap(gpuIt->second, resources);
                    renderer.destroy_resource(resources.instanceBuffer);
                    renderer.destroy_resource(resources.argumentBuffer);
                }
            } else {
                const auto upload = [&](ResourceHandle handle, auto &bytes) {
                    return matches_forward_buffer(renderer, handle, bytes.data(), bytes.size()) ||
                           renderer.update_buffer({handle, 0, std::move(bytes)});
                };
                // Compute culling can rewrite arguments. Storage buffers must always be reseeded.
                if (!upload(gpuIt->second.instanceBuffer, instanceBytes) ||
                    (indirect && !upload(gpuIt->second.argumentBuffer, argumentBytes)))
                    continue;
            }
            graph.import_resource(gpuIt->second.instanceBuffer, gpuIt->second.instanceDescription);
            if (indirect)
                graph.import_resource(gpuIt->second.argumentBuffer, gpuIt->second.argumentDescription);
            if (computeCulling) {
                const auto cullingMaterial = graph.create_material(
                    {"gpu_culling_" + batchId,
                     gpuDriven.cullingPipeline,
                     {{"instances",
                       gpuIt->second.instanceBuffer,
                       DescriptorType::StructuredBuffer,
                       0,
                       0,
                       1,
                       false,
                       {}},
                      {"arguments",
                       gpuIt->second.argumentBuffer,
                       DescriptorType::StorageBuffer,
                       1,
                       0,
                       1,
                       false,
                       {}},
                      {"scene", sceneBuffer_, DescriptorType::UniformBuffer, 2, 0, 1, false, {}}},
                     false});
                graph.add_pass(
                    "gpu_cull_" + batchId,
                    {{cullingMaterial, ResourceUsage::ShaderRead},
                     {gpuIt->second.instanceBuffer, ResourceUsage::ShaderRead},
                     {sceneBuffer_, ResourceUsage::UniformBuffer},
                     {gpuIt->second.argumentBuffer, ResourceUsage::StorageWrite}},
                    [cullingMaterial, sceneBuffer = sceneBuffer_,
                     drawCount = static_cast<std::uint32_t>(count),
                     groupSize = std::max(1u, gpuDriven.groupSize)](auto &backend, const auto &) {
                        backend.bind_material(cullingMaterial);
                        backend.bind_uniform_buffer(sceneBuffer, 2, 0);
                        backend.dispatch({1u + (drawCount - 1u) / groupSize, 1, 1});
                    },
                    RenderQueue::Compute);
            }
            auto batchMaterial = *first.materialDescription;
            bindForward(batchMaterial);
            for (auto &binding : batchMaterial.bindings) {
                if (is_instance_binding(binding))
                    binding.resource = gpuIt->second.instanceBuffer;
                bindLights(binding);
            }
            std::vector<ResourceAccess> accesses;
            accesses.reserve(10 + batchMaterial.bindings.size());
            accesses.push_back({colorTarget, ResourceUsage::ColorAttachment});
            if (surfaceInfo) accesses.push_back({surfaceInfo, ResourceUsage::ColorAttachment1});
            const auto materialSlot = accesses.size();
            accesses.push_back({{}, ResourceUsage::ShaderRead});
            accesses.push_back({sceneBuffer_, ResourceUsage::ShaderRead});
            accesses.push_back({vertexBuffer, ResourceUsage::VertexBuffer});
            accesses.push_back({indexBuffer, ResourceUsage::IndexBuffer});
            accesses.push_back({gpuIt->second.instanceBuffer, ResourceUsage::ShaderRead});
            if (indirect)
                accesses.push_back({gpuIt->second.argumentBuffer, ResourceUsage::IndirectArguments});
            if (depthTarget)
                accesses.push_back({depthTarget, ResourceUsage::DepthStencil});
            append_material_dependencies(batchMaterial, [&](ResourceHandle handle, ResourceUsage usage) {
                if (std::none_of(accesses.begin(), accesses.end(), [&](const auto &existing) {
                        return existing.resource.id == handle.id;
                    }))
                    accesses.push_back({handle, usage});
            });
            const auto gpuMaterial = graph.create_material(std::move(batchMaterial));
            accesses[materialSlot].resource = gpuMaterial;
            graph.add_pass(
                "gpu_mesh_batch_" + batchId, std::move(accesses),
                [gpuMaterial, sceneBuffer = sceneBuffer_, directDraws = std::move(directDraws),
                 draw = IndirectMeshDraw{vertexBuffer, indexBuffer, gpuIt->second.argumentBuffer,
                                         static_cast<std::uint32_t>(count),
                                         sizeof(GpuDrawArguments), 0}](auto &backend,
                                                                       const auto &) {
                    backend.bind_material(gpuMaterial);
                    backend.bind_uniform_buffer(sceneBuffer, 2, 0);
                    if (draw.argumentBuffer)
                        backend.draw_mesh_indirect(draw);
                    else
                        for (const auto &direct : directDraws)
                            backend.draw_mesh(direct);
                },
                RenderQueue::Graphics, true, !colorTargetCleared);
            colorTargetCleared = true;
            continue;
        }
        if (opaque.empty()) {
            const auto estimate = first.instanced ? std::min<std::size_t>(count, 32) : count;
            opaque.reserve(estimate);
            reads.reserve(8 + estimate + first.materialDescription->bindings.size());
            read(colorTarget, ResourceUsage::ColorAttachment);
            if (surfaceInfo) read(surfaceInfo, ResourceUsage::ColorAttachment1);
            if (depthTarget)
                read(depthTarget, ResourceUsage::DepthStencil);
            read(sceneBuffer_, ResourceUsage::UniformBuffer);
        }
        read(vertexBuffer, ResourceUsage::VertexBuffer);
        read(indexBuffer, ResourceUsage::IndexBuffer);
        if (first.instanced) {
            // Keep the original primitive order. Only consecutive equal ranges
            // share a draw, always starting at instance zero on every backend.
            for (auto i = start; i < offset;) {
                const auto &m = *sortedMeshes[i];
                auto end = i + 1;
                if (!batchEnds.empty())
                    end = std::min(offset, i + 65536);
                else
                    while (end < offset && end - i < 65536 && sameRange(*sortedMeshes[end], m))
                        ++end;
                auto desc = *m.materialDescription;
                bindForward(desc);
                const auto translated = surfaces && !surfaceInfo && end - i >= 256
                    ? surfaces->translated_pipeline(desc.pipeline) : ResourceHandle{};
                bool compact = bool(translated);
                auto models = instance_transforms(renderer.capabilities().api, end - i, compact, [&](std::size_t k) -> const math::Mat4 & {
                    return sortedMeshes[i + k]->transform;
                });
                if (compact) desc.pipeline = translated;
                const auto buffer = graph.create_buffer(std::move(models));
                for (auto &binding : desc.bindings) {
                    if (!binding.space && binding.slot == 15 && binding.name == "pbrInstances")
                        binding.resource = buffer;
                    if (!binding.space && binding.slot == 2 && binding.type == DescriptorType::UniformBuffer)
                        binding.resource = sceneBuffer_;
                    bindLights(binding);
                }
                append_material_dependencies(desc, read);
                const auto instanceMaterial = graph.create_material(std::move(desc));
                read(instanceMaterial, ResourceUsage::ShaderRead);
                MeshDraw draw{vertexBuffer, indexBuffer, m.indexCount, m.transform,
                              m.firstIndex, m.vertexOffset, {}, std::uint32_t(end - i), 0};
                opaque.push_back({std::move(draw), instanceMaterial, {}});
                i = end;
            }
            lastSurface = material;
            continue;
        }
        if (material.id != lastSurface.id) {
            auto desc = *first.materialDescription;
            bindForward(desc);
            for (auto &binding : desc.bindings) {
                // The draw supplies b2/b3. Seed the descriptor snapshot with
                // the live frame to avoid rebuilding it for the first bind.
                if (!binding.space && binding.type == DescriptorType::UniformBuffer &&
                    binding.slot == 2 && binding.resources.empty())
                    binding.resource = sceneBuffer_;
                bindLights(binding);
            }
            append_material_dependencies(desc, read);
            graphMaterial = graph.create_material(std::move(desc));
            read(graphMaterial, ResourceUsage::ShaderRead);
            lastSurface = material;
        }
        for (auto index = start; index < offset; ++index) {
            const auto &mesh = *sortedMeshes[index];
            ObjectBinding object;
            if (!packed.empty()) {
                object = packed[index];
            } else {
                object.buffer = uniform.get(mesh.transform, [&](const auto &data) {
                    return objectBufferFor(mesh, data);
                });
                if (!object.buffer)
                    return;
                if (!graph.contains_resource(object.buffer))
                    if (const auto *description = renderer.resource_description(object.buffer))
                        graph.import_resource(object.buffer, *description);
            }
            read(object.buffer, ResourceUsage::UniformBuffer);
            opaque.push_back({{vertexBuffer, indexBuffer, mesh.indexCount, mesh.transform,
                               mesh.firstIndex, mesh.vertexOffset}, graphMaterial, object});
        }
    }
    flush();

    for (auto it = objectBuffers_.begin(); it != objectBuffers_.end();) {
        // A later build can share another object's uniform while an earlier
        // pass in this graph still needs the original binding.
        if (it->second.lastSeen == buildSerial_ || graph.contains_resource(it->second.handle)) {
            ++it;
        } else {
            renderer.destroy_resource(it->second.handle);
            it = objectBuffers_.erase(it);
        }
    }
    for (auto it = gpuBatches_.begin(); it != gpuBatches_.end();) {
        if (it->second.lastSeen == buildSerial_) {
            ++it;
        } else {
            renderer.destroy_resource(it->second.instanceBuffer);
            renderer.destroy_resource(it->second.argumentBuffer);
            it = gpuBatches_.erase(it);
        }
    }

    std::vector<const SpriteRenderItem *> sortedSprites;
    sortedSprites.reserve(scene.sprites().size());
    for (const auto &sprite : scene.sprites())
        sortedSprites.push_back(&sprite);
    std::sort(sortedSprites.begin(), sortedSprites.end(), [](const auto *lhs, const auto *rhs) {
        if (lhs->material.id != rhs->material.id)
            return lhs->material.id < rhs->material.id;
        if (lhs->texture.id != rhs->texture.id)
            return lhs->texture.id < rhs->texture.id;
        return lhs->entity.id < rhs->entity.id;
    });
    for (std::size_t offset = 0; offset < sortedSprites.size();) {
        const auto material = sortedSprites[offset]->material;
        const auto texture = sortedSprites[offset]->texture;
        const auto &first = *sortedSprites[offset];
        if (!graph.contains_resource(texture))
            graph.import_resource(texture, first.textureDescription);
        if (!graph.contains_resource(material))
            graph.import_resource(material, first.materialDescription);
        std::vector<SpriteDraw> batch;
        while (offset < sortedSprites.size() && sortedSprites[offset]->material.id == material.id &&
               sortedSprites[offset]->texture.id == texture.id) {
            const auto &sprite = *sortedSprites[offset++];
            batch.push_back({sprite.texture, sprite.position, sprite.size, sprite.rotation});
        }
        graph.add_pass(
            "sprite_batch_" + std::to_string(material.id) + "_" + std::to_string(texture.id),
            {{colorTarget, ResourceUsage::ColorAttachment},
             {texture, ResourceUsage::ShaderRead},
             {material, ResourceUsage::ShaderRead},
             {sceneBuffer_, ResourceUsage::ShaderRead},
             {identityObjectBuffer_, ResourceUsage::ShaderRead}},
            [batch = std::move(batch), material, sceneBuffer = sceneBuffer_,
             identityObjectBuffer = identityObjectBuffer_](auto &backend, const auto &) {
                backend.bind_material(material);
                backend.bind_uniform_buffer(sceneBuffer, 2, 0);
                backend.bind_uniform_buffer(identityObjectBuffer, 3, 0);
                for (const auto &sprite : batch)
                    backend.draw_sprite(sprite);
            },
            RenderQueue::Graphics, true, !colorTargetCleared);
        colorTargetCleared = true;
    }
    if (!colorTargetCleared) {
        std::vector<ResourceAccess> clear{{colorTarget, ResourceUsage::ColorAttachment}};
        if (surfaceInfo) clear.push_back({surfaceInfo, ResourceUsage::ColorAttachment1});
        if (depthTarget)
            clear.push_back({depthTarget, ResourceUsage::DepthStencil});
        graph.add_pass("empty_scene_clear", std::move(clear), [](auto &, const auto &) {});
    }
    if (preserveDepth)
        for (auto i = firstPass; i < graph.passes().size(); ++i)
            graph.set_depth_clear(i, false);
}

void ForwardRenderer::build_transparent(Renderer &renderer, RenderGraph &graph, const RenderScene &scene,
                                        const RenderView &view, ResourceHandle source,
                                        ResourceHandle target, ResourceHandle depth, bool oit) {
    struct Entry { const MeshRenderItem *mesh; float depth; };
    std::vector<Entry> visible;
    for (const auto &mesh : scene.meshes()) {
        if (!mesh.transparent() || (mesh.materialDescription->blend==SurfaceBlend::WeightedOIT)!=oit)
            continue;
        const auto center=math::TransformPoint(mesh.transform,mesh.boundsCenter);
        const auto z=math::TransformPoint(view.viewMatrix,center).z;
        visible.push_back({&mesh,std::isfinite(z) ? z : 0.f});
    }
    if (visible.empty()) return;
    if (!sceneBuffer_ || !graph.contains_resource(sceneBuffer_))
        throw std::runtime_error("transparent materials require the built-in forward pass");
    // Alpha and additive contributions retain stable ordering for equal center depth.
    std::stable_sort(visible.begin(),visible.end(),[oit](const auto &a,const auto &b){
        return oit ? a.mesh->material.id < b.mesh->material.id : a.depth>b.depth;
    });
    const auto packed=pack_objects(graph,renderer.capabilities().supportsUniformBufferRanges,
        visible.size(),[&](std::size_t i){return &visible[i].mesh->transform;});
    std::vector<ResourceAccess> accesses{{target,ResourceUsage::ColorAttachment},
        {depth,ResourceUsage::DepthStencil},{sceneBuffer_,ResourceUsage::UniformBuffer}};
    std::unordered_set<std::uint32_t> seen{target.id,depth.id,sceneBuffer_.id};
    const auto add=[&](ResourceHandle h,ResourceUsage usage) {
        if (!seen.insert(h.id).second) return;
        if (!graph.contains_resource(h)) {
            const auto *desc=renderer.resource_description(h);
            if (!desc) throw std::runtime_error("missing transparent material resource");
            graph.import_resource(h,*desc);
        }
        accesses.push_back({h,usage});
    };
    DepthUniforms uniforms(graph);
    std::vector<ObjectDraw> draws;
    std::unordered_map<unsigned,ResourceHandle> materials;
    draws.reserve(visible.size());
    const auto shadows=shadow_frame(graph);
    for (std::size_t i=0; i<visible.size(); ++i) {
        const auto &m=*visible[i].mesh;
        add(m.vertexBuffer,ResourceUsage::VertexBuffer);
        add(m.indexBuffer,ResourceUsage::IndexBuffer);
        auto &mat=materials[m.material.id];
        if (!mat) {
            auto desc=*m.materialDescription;
            add(desc.pipeline,ResourceUsage::ShaderRead);
            for (auto &b : desc.bindings) {
                if (b.name=="SceneFrame") b.resource=sceneBuffer_;
                if (b.name=="tiledLights") b.resource=tiledLights_ ? tiledLights_ : lightBuffer_;
                if (b.name=="lights") b.resource=lightBuffer_;
                if (b.name=="SceneRefraction") b.resource=source;
                if (shadows && b.name=="ShadowAtlas") b.resource=shadowAtlas_;
                if (shadows && b.name=="ShadowFrame") b.resource=shadows;
                add(b.resource,b.type==DescriptorType::UniformBuffer ?
                                 ResourceUsage::UniformBuffer : ResourceUsage::ShaderRead);
            }
            mat=graph.create_material(std::move(desc));
            add(mat,ResourceUsage::ShaderRead);
        }
        const auto object=packed.empty() ? ObjectBinding{uniforms.object(m.transform)} : packed[i];
        add(object.buffer,ResourceUsage::UniformBuffer);
        draws.push_back({{m.vertexBuffer,m.indexBuffer,m.indexCount,m.transform,
                          m.firstIndex,m.vertexOffset},mat,object});
    }
    const auto pass=graph.add_pass(oit ? "oit_accumulate" : "sorted_transparency",std::move(accesses),
        [draws=std::move(draws),scene=sceneBuffer_](auto &backend,const auto &){
            submit_object_draws(backend,draws,scene);
        },RenderQueue::Graphics,true,false);
    graph.set_depth_clear(pass,false);
}

void ForwardRenderer::build_depth(Renderer &renderer, RenderGraph &graph, const RenderScene &scene,
                                  const RenderView &view, ResourceHandle pipeline,
                                  ResourceHandle depth, const TextureDesc &description,
                                  const PbrMaterialLibrary *materials, float materialMipBias,
                                  ResourceHandle pairedDepth, const TextureDesc *pairedDescription) {
    const bool multisampled = description.sampleCount > 1;
    const bool pair = !multisampled && pairedDepth && pairedDescription &&
                      pairedDescription->sampleCount > 1;
    bool share = pair && materials;
    const auto msaaPipeline = [&](const MeshRenderItem &mesh) {
        return materials && !mesh.gpuDriven
                   ? materials->msaa_depth_pipeline(mesh.material, description.sampleCount)
                   : ResourceHandle{};
    };
    // No MSAA fallback for unknown programs or alpha-to-coverage materials.
    // Returning before graph imports lets the color pass own the clear.
    if (multisampled && std::none_of(scene.meshes().begin(), scene.meshes().end(),
                                    [&](const auto &mesh) { return bool(msaaPipeline(mesh)); }))
        return;
    graph.import_resource(depth, description);
    if (const auto *resource = renderer.resource_description(pipeline))
        graph.import_resource(pipeline, *resource);
    DepthUniforms uniforms(graph);
    SceneFrameData frame;
    frame.viewProjection = view.viewProjection;
    frame.lightingParameters[1] = materialMipBias;
    const auto camera = uniforms.create(frame);
    // Compact before reserving draw and uniform storage. A batch only covers
    // consecutive, identical ranges in the original visible mesh sequence.
    struct Run {
        const MeshRenderItem *mesh;
        DepthVariant variant;
        std::uint32_t instances;
        ResourceHandle pairedState;
    };
    std::vector<Run> runs;
    const auto &meshes = scene.meshes();
    for (std::size_t i = 0; i < meshes.size();) {
        const auto &mesh = meshes[i++];
        if (mesh.transparent()) continue;
        auto variant = multisampled ? DepthVariant{msaaPipeline(mesh), false}
                                    : depth_variant(materials, mesh.material);
        if (multisampled && !variant.pipeline)
            continue;
        std::uint32_t instances = 0;
        ResourceHandle pairedState;
        if (materials && mesh.instanced && !mesh.gpuDriven && !mesh.skinned && i < meshes.size()) {
            // Opaque depth binds no surface textures or colors. Compare the
            // actual depth variant at material boundaries and preserve order.
            const auto state = materials->instanced_prepass_pipeline(mesh.material,
                                                                     description.sampleCount);
            if (share)
                pairedState = materials->instanced_prepass_pipeline(mesh.material,
                                                                    pairedDescription->sampleCount);
            const auto start = i - 1;
            auto lastMaterial = mesh.material.id;
            while (state && i < meshes.size() && i - start < 65536) {
                const auto &other = meshes[i];
                if (!other.instanced || other.skinned || other.gpuDriven || other.transparent() ||
                    other.vertexBuffer.id != mesh.vertexBuffer.id || other.indexBuffer.id != mesh.indexBuffer.id ||
                    other.indexCount != mesh.indexCount || other.firstIndex != mesh.firstIndex ||
                    other.vertexOffset != mesh.vertexOffset)
                    break;
                if (other.material.id != lastMaterial) {
                    if (variant.masked || materials->instanced_prepass_pipeline(
                            other.material, description.sampleCount).id != state.id)
                        break;
                    if (pairedState && materials->instanced_prepass_pipeline(
                            other.material, pairedDescription->sampleCount).id != pairedState.id)
                        pairedState = {};
                    lastMaterial = other.material.id;
                }
                ++i;
            }
            if (i > start + 1) {
                variant.pipeline = state;
                instances = static_cast<std::uint32_t>(i - start);
            }
        }
        // A singleton still has an identical object binding in the paired
        // pass. It must use the non-instanced pipeline in both lists.
        if (share && !instances)
            pairedState = mesh.gpuDriven || variant.masked ? ResourceHandle{} :
                materials->msaa_depth_pipeline(mesh.material, pairedDescription->sampleCount);
        share = share && pairedState;
        runs.push_back({&mesh, variant, instances, pairedState});
    }
    DepthPass pass(renderer, graph, depth, camera, pipeline, "depth_object", runs.size());
    std::optional<DepthPass> second;
    if (share && !runs.empty()) {
        graph.import_resource(pairedDepth, *pairedDescription);
        second.emplace(renderer, graph, pairedDepth, camera, pipeline, "depth_object", runs.size());
    }
    const auto packed = pack_objects(graph, renderer.capabilities().supportsUniformBufferRanges,
                                     runs.size(), [&](std::size_t i) {
        return runs[i].instances ? nullptr : &runs[i].mesh->transform;
    });
    for (std::size_t i = 0; i < runs.size(); ++i) {
        auto &run = runs[i];
        const auto &mesh = *run.mesh;
        if (!graph.contains_resource(mesh.vertexBuffer))
            graph.import_resource(mesh.vertexBuffer, *mesh.vertexDescription);
        if (!graph.contains_resource(mesh.indexBuffer))
            graph.import_resource(mesh.indexBuffer, *mesh.indexDescription);
        ObjectBinding object;
        if (run.instances) {
            const auto translated = materials->translated_pipeline(run.variant.pipeline);
            const auto paired = second ? materials->translated_pipeline(run.pairedState) : ResourceHandle{};
            bool compact = run.instances >= 256 && translated && (!second || paired);
            auto models = instance_transforms(renderer.capabilities().api, run.instances, compact, [&](std::size_t k) -> const math::Mat4 & {
                return run.mesh[k].transform;
            });
            if (compact) {
                run.variant.pipeline = translated;
                if (second) run.pairedState = paired;
            }
            object.buffer = graph.create_buffer(std::move(models));
        } else {
            object = packed.empty() ? ObjectBinding{uniforms.object(mesh.transform)} : packed[i];
        }
        const MeshDraw draw{mesh.vertexBuffer, mesh.indexBuffer, mesh.indexCount, mesh.transform,
                            mesh.firstIndex, mesh.vertexOffset};
        pass.append(draw, mesh.material, object, run.variant, 0, run.instances);
        if (second)
            second->append(draw, mesh.material, object, {run.pairedState, false}, 0, run.instances);
    }
    const auto record = [&](DepthPass &list, bool msaa) {
        const auto index = graph.add_pass(msaa ? "msaa_depth_prepass" : "scene_depth_prepass",
                                          std::move(list.accesses), {}, RenderQueue::Graphics, true, true);
        graph.set_command_recorder(index, [draws = std::move(list.draws)](auto &commands, const auto &) {
            commands.reserve(2 * draws.size() + 1);
            submit_object_draws(commands, draws);
        });
    };
    record(pass, multisampled);
    if (second)
        record(*second, true);
    else if (pair)
        build_depth(renderer, graph, scene, view, pipeline, pairedDepth, *pairedDescription,
                    materials, materialMipBias);
}

void ForwardRenderer::release(Renderer &renderer) {
    tiledLights_ = {};
    tiledGeneration_ = 0;
    if (lightTiles_.resident)
        renderer.destroy_resource(lightTiles_.resident);
    lightTiles_ = {};
    for (const auto handle : {sceneBuffer_, identityObjectBuffer_, lightBuffer_})
        if (handle)
            renderer.destroy_resource(handle);
    for (const auto &entry : objectBuffers_)
        if (entry.second.handle)
            renderer.destroy_resource(entry.second.handle);
    for (const auto &entry : gpuBatches_) {
        renderer.destroy_resource(entry.second.instanceBuffer);
        renderer.destroy_resource(entry.second.argumentBuffer);
    }
    objectBuffers_.clear();
    gpuBatches_.clear();
    shadowCascades_.clear();
    sceneBuffer_ = identityObjectBuffer_ = lightBuffer_ = shadowFrame_ = shadowAtlas_ = {};
    shadowGeneration_ = 0;
}

ResourceHandle ForwardRenderer::shadow_frame(const RenderGraph &graph) const {
    return shadowGeneration_ == graph.generation() && graph.contains_resource(shadowFrame_)
               ? shadowFrame_ : ResourceHandle{};
}

void ForwardRenderer::build_shadows(Renderer &renderer, const RenderScene &scene,
                                    const ShadowSettings &settings, ResourceHandle shadowPipeline,
                                    ResourceHandle shadowTarget,
                                    const TextureDesc &shadowDescription,
                                    RenderGraph *graphOverride,
                                    const PbrMaterialLibrary *materials,
                                    detail::ShadowAtlasCache *cache) {
    shadowCascades_.clear();
    shadowFrame_ = shadowAtlas_ = {};
    shadowGeneration_ = 0;
    if (!settings.enabled || !shadowPipeline || !shadowTarget || scene.lights().empty())
        return;
    const auto layout = layout_shadows(scene, settings,
                                       std::min(shadowDescription.width, shadowDescription.height),
                                       shadowCascades_);
    if (!layout.tiles)
        return;
    const auto tiles = layout.tiles, cascadeCount = layout.cascadeCount;
    const auto &spotLights = layout.spotLights;
    auto &graph = graphOverride ? *graphOverride : renderer.graph();
    graph.import_resource(shadowTarget, shadowDescription);
    if (const auto *pipelineDescription = renderer.resource_description(shadowPipeline)) {
        graph.import_resource(shadowPipeline, *pipelineDescription);
    }
    DepthUniforms uniforms(graph);
    ShadowFrameData shadowData;
    const auto forward =
        math::TransformVector(math::Rotation(scene.view().transform.rotation), {0, 0, 1});
    const auto position = scene.view().transform.position;
    shadowData.cameraPosition = {position.x, position.y, position.z, 1};
    shadowData.cameraForward = {forward.x, forward.y, forward.z, float(tiles)};
    shadowData.settings = {static_cast<float>(cascadeCount), settings.bias,
                           1.0f / std::max(1u, shadowDescription.width),
                           static_cast<float>(layout.directional)};
    for (const auto &cascade : shadowCascades_) {
        shadowData.viewProjection[cascade.index] = cascade.viewProjection;
        shadowData.distances[cascade.index] = {cascade.nearDistance, cascade.farDistance,
            cascade.index < cascadeCount ? 0.f : float(spotLights[cascade.index]+1), 0};
        shadowData.atlasRect[cascade.index] = {
            static_cast<float>(cascade.atlasX) / std::max(1u, shadowDescription.width),
            static_cast<float>(cascade.atlasY) / std::max(1u, shadowDescription.height),
            static_cast<float>(cascade.atlasSize) / std::max(1u, shadowDescription.width),
            static_cast<float>(cascade.atlasSize) / std::max(1u, shadowDescription.height)};
    }
    for (unsigned slot=cascadeCount; slot<tiles; ++slot) {
        const unsigned light = spotLights[slot];
        if (light<256 && (slot==cascadeCount || spotLights[slot-1]!=light))
            shadowData.localSlots[light/4] |= (slot+1u) << (8*(light%4));
    }
    shadowFrame_ = uniforms.create(shadowData);
    shadowAtlas_ = shadowTarget;
    shadowGeneration_ = graph.generation();
    // Cull against the actual atlas projections, never the camera or the
    // cascade's receiver split. Off-screen geometry can still cast into it.
    const unsigned allViews = (1u << tiles) - 1u;
    const auto &masks = scene.shadow_masks(settings, shadowDescription);
    const auto *program = renderer.resource_description(shadowPipeline);
    const auto *state = program ? std::get_if<PipelineDesc>(program) : nullptr;
    const bool canCull = state && state->rasterizerState.depthClip;
    // A compressed stream owns exact per-tile membership and world-space
    // translations. Unknown materials or a different atlas require the
    // original draw representation, including the normal culling fallback.
    auto compact = scene.staticCasters_;
    struct TranslationState {
        ResourceHandle surface;
        DepthVariant variant;
        bool casts{};
    };
    std::array<TranslationState, 64> states{};
    const auto translation = [&](ResourceHandle surface) -> const TranslationState & {
        auto &slot = states[surface.id % states.size()];
        if (!slot.surface || slot.surface.id != surface.id) {
            slot = {surface, {}, materials->casts_shadow(surface)};
            if (slot.casts) {
                slot.variant = depth_variant(materials, surface);
                slot.variant.pipeline = materials->translation_depth_pipeline(surface);
            }
        }
        return slot;
    };
    if (compact && (!materials || !canCull || masks.size() != compact->translations.size() ||
                    !std::all_of(compact->runs.begin(), compact->runs.end(), [&](const auto &r) {
                        const auto &s = translation(r.surface);
                        return !s.casts || s.variant.pipeline;
                    })))
        compact.reset();
    const auto &bounds = compact ? scene.shadowBounds_ : scene.shadow_bounds();
    const auto entries = compact ? compact->runs.size() : scene.shadow_meshes().size();
    const bool haveBounds = !compact && bounds.size() == entries;
    const bool haveMasks = !compact && masks.size() == entries;
    struct ShadowVolume : ViewFrustum {
        unsigned views;
        std::array<float, 6> lengths;
        explicit ShadowVolume(const ShadowCascade &tile)
            : ViewFrustum(tile.viewProjection), views(1u << tile.index) {
            for (unsigned i = 0; i < planes.size(); ++i) {
                const auto &p = planes[i];
                lengths[i] = math::Length(math::Vec3{p.x, p.y, p.z});
            }
        }
        bool contains_caster(math::Vec4 sphere) const noexcept {
            const math::Vec4 center{sphere.x, sphere.y, sphere.z, 1};
            const auto tolerance = math::Dot(roundoff, {std::abs(center.x), std::abs(center.y),
                                                         std::abs(center.z), 1.0f});
            if (!math::IsFinite(tolerance))
                return true;
            for (unsigned i = 0; i < planes.size(); ++i)
                if (math::Dot(planes[i], center) + tolerance < -sphere.w * lengths[i])
                    return false;
            return true;
        }
    };
    std::vector<ShadowVolume> volumes;
    const auto prepareVolumes = [&] {
        volumes.reserve(tiles);
        for (const auto &tile : shadowCascades_) {
            // Identical projectors need only one intersection test.
            unsigned previous = 0;
            while (previous < tile.index &&
                   std::memcmp(&tile.viewProjection, &shadowCascades_[previous].viewProjection,
                               sizeof(tile.viewProjection)))
                ++previous;
            if (previous == tile.index)
                volumes.emplace_back(tile);
            else
                for (auto &volume : volumes)
                    if (volume.views & (1u << previous))
                        volume.views |= 1u << tile.index;
        }
    };
    math::Vec4 lastBounds{};
    unsigned lastMask = allViews;
    const auto visibility = [&](std::size_t i) -> unsigned {
        if (compact) return compact->runs[i].views & allViews;
        if (!canCull)
            return allViews;
        if (haveMasks && masks[i] != ShadowMaskAll)
            return masks[i] & allViews;
        if (!haveBounds || !(bounds[i].w > 0) || !math::IsFinite(bounds[i].w))
            return allViews;
        const auto &sphere = bounds[i];
        if (!std::memcmp(&lastBounds, &sphere, sizeof(sphere)))
            return lastMask;
        lastBounds = sphere;
        lastMask = 0;
        if (volumes.empty())
            prepareVolumes();
        for (const auto &volume : volumes)
            if (volume.contains_caster(sphere))
                lastMask |= volume.views;
        return lastMask;
    };
    // Even on a hit the new graph must own this frame's sampling uniforms
    // (camera position, split distances, light-to-tile table and bias).
    if (cache && materials && cache->prepare(renderer, graph, scene, shadowCascades_,
                                              shadowTarget, shadowPipeline, *materials, visibility, compact))
        return;
    // This temporary list lives only during graph construction. DepthPass
    // copies the selected draws into graph-owned storage before returning.
    struct ShadowDraw {
        const MeshDraw *source;
        ObjectBinding object;
        ResourceHandle surface;
        DepthVariant variant;
        unsigned views;
        std::uint32_t indexCount;
        bool instanced;
        std::size_t run{1};
        const math::Vec4 *translations{};
    };
    const auto sameRange = [](const MeshDraw &a, const MeshDraw &b) {
        return a.vertexBuffer.id == b.vertexBuffer.id && a.indexBuffer.id == b.indexBuffer.id &&
               a.firstIndex == b.firstIndex && a.indexCount == b.indexCount &&
               a.vertexOffset == b.vertexOffset;
    };
    std::size_t instanceCasters = 0;
    // Count runs, not every possible view mask (exponential in the tile budget).
    std::vector<ShadowDraw> draws;
    // A full scene for ray tracing may contain millions of off-atlas objects.
    draws.reserve(std::min<std::size_t>(entries, 8192));
    ResourceHandle importedVertex, importedIndex;
    for (std::size_t i = 0; i < entries; ++i) {
        const auto views = visibility(i);
        if (!views)
            continue;
        const auto &draw = compact ? compact->runs[i].draw : scene.shadow_meshes()[i];
        const auto surface = compact ? compact->runs[i].surface : scene.shadow_materials()[i];
        // The scene owns a stable contiguous array for the whole build. A run
        // has one validated material, geometry range and view mask. Never span
        // a culled item, even if the next visible draw has identical bindings.
        if (!compact && !draws.empty() && draws.back().instanced) {
            auto &prev = draws.back();
            if (prev.source + prev.run == &draw && views == prev.views &&
                surface.id == prev.surface.id && sameRange(draw, *prev.source) &&
                draw.instanceCount == 1 && !draw.firstInstance && draw.vertexBindings.empty()) {
                ++prev.run;
                continue;
            }
        }
        const auto *translated = compact ? &translation(surface) : nullptr;
        if (translated ? !translated->casts : materials && !materials->casts_shadow(surface))
            continue;
        if (draw.vertexBuffer.id != importedVertex.id || draw.indexBuffer.id != importedIndex.id ||
            !importedVertex || !importedIndex) {
            const auto *vertex = renderer.resource_description(draw.vertexBuffer);
            const auto *index = renderer.resource_description(draw.indexBuffer);
            if (!vertex || !index) continue;
            if (!graph.contains_resource(draw.vertexBuffer))
                graph.import_resource(draw.vertexBuffer, *vertex);
            if (!graph.contains_resource(draw.indexBuffer))
                graph.import_resource(draw.indexBuffer, *index);
            importedVertex = draw.vertexBuffer;
            importedIndex = draw.indexBuffer;
        }
        auto variant = translated ? translated->variant : depth_variant(materials, surface);
        // Merge only physically contiguous ranges. An omitted noncaster
        // leaves a gap even when the two surrounding batches match.
        if (translated && !draws.empty()) {
            auto &prev = draws.back();
            const auto &run = compact->runs[i];
            if (views == prev.views && variant.pipeline.id == prev.variant.pipeline.id &&
                variant.masked == prev.variant.masked && (!variant.masked || surface.id == prev.surface.id) &&
                prev.translations + prev.run == compact->translations.data() + run.first &&
                sameRange(draw, *prev.source)) {
                prev.run += run.count;
                continue;
            }
        }
        const auto instanced = translated ? variant.pipeline :
            materials && draw.instanceCount == 1 && !draw.firstInstance && draw.vertexBindings.empty()
                ? materials->instanced_depth_pipeline(surface) : ResourceHandle{};
        if (instanced) {
            variant.pipeline = instanced;
            ++instanceCasters;
        } else if (variant.pipeline && !variant.masked && !draws.empty() && !draws.back().instanced) {
            auto &prev = draws.back();
            const auto &first = *prev.source;
            if (views == prev.views && variant.pipeline.id == prev.variant.pipeline.id &&
                !prev.variant.masked && draw.vertexBuffer.id == first.vertexBuffer.id &&
                draw.indexBuffer.id == first.indexBuffer.id && draw.vertexOffset == first.vertexOffset &&
                draw.instanceCount == 1 && first.instanceCount == 1 &&
                std::uint64_t(first.firstIndex) + prev.indexCount == draw.firstIndex &&
                std::uint64_t(prev.indexCount) + draw.indexCount <= UINT32_MAX &&
                !std::memcmp(&first.transform, &draw.transform, sizeof(draw.transform))) {
                prev.indexCount += draw.indexCount;
                continue;
            }
        }
        draws.push_back({&draw, {}, surface, variant, views, draw.indexCount, bool(instanced)});
        if (compact) {
            const auto &run = compact->runs[i];
            draws.back().run = run.count;
            draws.back().translations = compact->translations.data() + run.first;
        }
    }
    if (instanceCasters != draws.size()) {
        const auto packed = pack_objects(graph, renderer.capabilities().supportsUniformBufferRanges,
                                         draws.size(), [&](std::size_t i) {
            return draws[i].instanced ? nullptr : &draws[i].source->transform;
        });
        for (std::size_t i = 0; i < draws.size(); ++i)
            if (!draws[i].instanced)
                draws[i].object = packed.empty() ? ObjectBinding{uniforms.object(draws[i].source->transform)}
                                                 : packed[i];
    }
    const auto camera = [&](const ShadowCascade &cascade) {
        SceneFrameData frame;
        frame.viewProjection = cascade.viewProjection;
        return uniforms.create(frame);
    };
    // Two tiles can reuse a draw list iff every populated mask includes
    // either both tiles or neither. Group by exact membership, not count.
    std::array<unsigned, MaxShadowTiles> group;
    std::array<std::size_t, MaxShadowTiles> count{};
    group.fill(allViews);
    for (std::size_t d=0; d<draws.size();) {
        const auto mask = draws[d].views;
        const auto start = d++;
        while (d<draws.size() && draws[d].views==mask) ++d;
        for (unsigned i=0; i<tiles; ++i) {
            const bool present = (mask & (1u << i)) != 0;
            group[i] &= present ? mask : ~mask;
            if (present) count[i] += d-start;
        }
    }
    struct TileDraws {
        std::shared_ptr<const std::vector<ObjectDraw>> casters;
        std::vector<ResourceHandle> materials;
        std::vector<ResourceAccess> accesses;
    };
    std::array<TileDraws, MaxShadowTiles> tileDraws;
    unsigned remaining = allViews;
    for (const auto &cascade : shadowCascades_) {
        const auto i = cascade.index;
        const auto bit = 1u << i;
        auto &tile = tileDraws[i];
        if (!count[i]) {
            // The first tile still owns the full atlas clear, even when empty.
            tile.accesses.push_back({shadowTarget, ResourceUsage::DepthStencil});
        } else if (remaining & bit) {
            remaining &= ~group[i];
            DepthPass pass(renderer, graph, shadowTarget, camera(cascade),
                           shadowPipeline, "shadow_cascade_material",
                           instanceCasters ? std::min<std::size_t>(count[i], 64) : count[i]);
            for (std::size_t start = 0; start < draws.size();) {
                const auto &draw = draws[start];
                if (!(draw.views & bit)) {
                    ++start;
                    continue;
                }
                if (!draw.instanced) {
                    pass.append(*draw.source, draw.surface, draw.object, draw.variant, draw.indexCount);
                    ++start;
                    continue;
                }
                // Opaque shadow casters can cross color material boundaries.
                // Cutouts still require the very same mask and cutoff bindings.
                const auto &first = *draw.source;
                std::size_t end = start + 1;
                std::size_t instances = draw.run;
                for (; end < draws.size(); ++end) {
                    const auto &other = draws[end];
                    if (!(other.views & bit))
                        continue;
                    const auto &mesh = *other.source;
                    if (!other.instanced || other.variant.pipeline.id != draw.variant.pipeline.id ||
                        other.variant.masked != draw.variant.masked ||
                        (draw.variant.masked && other.surface.id != draw.surface.id) ||
                        !sameRange(mesh, first))
                        break;
                    instances += other.run;
                }
                // Split only after filtering by tile. A run may cross a buffer
                // boundary and a buffer may gather runs from different masks.
                std::size_t k = start, offset = 0;
                while (instances) {
                    const auto batch = std::min<std::size_t>(instances, 65536);
                    BufferDesc models;
                    models.structuredBuffer = true;
                    models.retainCpuCopy = false;
                    models.stride = compact ? sizeof(math::Vec4) : sizeof(math::Mat4);
                    render_detail::instance_uploads().prepare(models.initialData, renderer.capabilities().api,
                                                               batch * models.stride);
                    models.size = models.initialData.size();
                    auto *dest = models.initialData.data();
                    for (std::size_t left = batch; left;) {
                        while (!(draws[k].views & bit)) ++k;
                        const auto n = std::min(left, draws[k].run - offset);
                        if (compact) {
                            std::memcpy(dest, draws[k].translations + offset, n * models.stride);
                            dest += n * models.stride;
                        } else {
                            const auto *source = draws[k].source + offset;
                            for (std::size_t j = 0; j < n; ++j) {
                                std::memcpy(dest, &source[j].transform, models.stride);
                                dest += models.stride;
                            }
                        }
                        left -= n;
                        offset += n;
                        if (offset == draws[k].run) {
                            ++k;
                            offset = 0;
                        }
                    }
                    const auto buffer = graph.create_buffer(std::move(models));
                    pass.append(first, draw.surface, {buffer}, draw.variant, 0, std::uint32_t(batch));
                    instances -= batch;
                }
                start = end;
            }
            tile.casters = std::make_shared<const std::vector<ObjectDraw>>(std::move(pass.draws));
            for (unsigned j = i + 1; j < tiles; ++j) {
                if (!(group[i] & (1u << j)))
                    continue;
                auto &other = tileDraws[j];
                other.casters = tile.casters;
                other.accesses = pass.for_view(camera(shadowCascades_[j]), other.materials);
            }
            tile.accesses = std::move(pass.accesses);
        }
        graph.add_pass(
            (cascade.index < cascadeCount ? "shadow_cascade_" :
             cascade.cubeFace != ~0u ? "shadow_point_" : "shadow_spot_") +
                std::to_string(cascade.index),
            std::move(tile.accesses),
            [casters = std::move(tile.casters), materials = std::move(tile.materials),
             cascade](auto &backend, const auto &) {
                if (!casters)
                    return;
                backend.set_viewport(
                    static_cast<float>(cascade.atlasX), static_cast<float>(cascade.atlasY),
                    static_cast<float>(cascade.atlasSize), static_cast<float>(cascade.atlasSize));
                submit_object_draws(backend, *casters, {}, materials.empty() ? nullptr : &materials);
            },
            RenderQueue::Graphics, true, cascade.index == 0);
    }
}

ResourceHandle ForwardRenderer::prepare_present(Renderer &renderer) {
    SceneFrameData frameData;
    frameData.viewProjection = math::Mat4::Identity();
    frameData.cameraPositionAndFlags[3] = 2.0f;
    std::vector<std::uint8_t> frameBytes(sizeof(frameData));
    std::memcpy(frameBytes.data(), &frameData, frameBytes.size());
    if (sceneBuffer_)
        renderer.update_buffer({sceneBuffer_, 0, frameBytes});
    if (!identityObjectBuffer_) {
        ObjectFrameData objectData;
        std::vector<std::uint8_t> objectBytes(sizeof(objectData));
        std::memcpy(objectBytes.data(), &objectData, objectBytes.size());
        identityObjectDescription_ = {sizeof(objectData), sizeof(float) * 4, false, false,
                                      objectBytes};
        identityObjectDescription_.uniformBuffer = true;
        identityObjectBuffer_ = renderer.create_buffer(identityObjectDescription_);
    }
    return identityObjectBuffer_;
}
} // namespace shinkou::render
