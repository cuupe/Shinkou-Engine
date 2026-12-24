#include "shinkou/render/RenderScene.h"
#include "shinkou/core/Hash.h"
#include "shinkou/components/CameraComponent.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/SkinningRenderer.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>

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

struct ViewFrustum {
    std::array<math::Vec4, 6> planes;
    math::Vec4 roundoff;

    explicit ViewFrustum(const math::Mat4 &matrix) noexcept {
        const auto row = [&](int i) {
            return math::Vec4{matrix(i, 0), matrix(i, 1), matrix(i, 2), matrix(i, 3)};
        };
        const auto x = row(0), y = row(1), z = row(2), w = row(3);
        // Column vectors, -w <= x,y <= w and 0 <= z <= w for all native backends.
        // The generic math frustum uses -w <= z and would miss the near plane.
        planes = {w + x, w - x, w + y, w - y, z, w - z};
        // Bound clip-space roundoff before cancellation in w-z at long view distances.
        const auto uncertainty = [&](int column) {
            return 8.0f * std::numeric_limits<float>::epsilon() *
                   std::max({std::abs(matrix(0, column)), std::abs(matrix(1, column)),
                             std::abs(matrix(2, column)), std::abs(matrix(3, column))});
        };
        roundoff = {uncertainty(0), uncertainty(1), uncertainty(2), uncertainty(3)};
    }

    bool intersects(const math::Mat4 &model, math::Vec3 localCenter, float radius) const noexcept {
        if (!math::IsAffine(model, 0.0f))
            return true;
        const auto center = math::TransformVector4(model, {localCenter.x, localCenter.y,
                                                           localCenter.z, 1.0f});
        const auto tolerance = math::Dot(roundoff, {std::abs(center.x), std::abs(center.y),
                                                     std::abs(center.z), 1.0f});
        if (!math::IsFinite(tolerance))
            return true;
        for (const auto &plane : planes) {
            const float distance = math::Dot(plane, center) + tolerance;
            if (distance >= 0)
                continue;
            // Only centers outside the plane need the projected radius r * |A^T n|.
            // This also covers nonuniform scale, reflection and parent-induced shear.
            const math::Vec3 normal{plane.x, plane.y, plane.z};
            const auto projection = [&](int column) {
                return radius * math::Dot(normal, {model(0, column), model(1, column),
                                                    model(2, column)});
            };
            const math::Vec3 extent{projection(0), projection(1), projection(2)};
            if (distance * distance > math::LengthSquared(extent))
                return false;
        }
        return true;
    }
};

const ResourceDesc *matching_resource(const Renderer &renderer, ResourceHandle handle,
                                      ResourceKind kind) noexcept {
    return handle && handle.kind == kind ? renderer.resource_description(handle) : nullptr;
}

bool index_range_matches(const ResourceDesc &description, std::uint32_t firstIndex,
                         std::uint32_t indexCount) noexcept {
    const auto *buffer = std::get_if<BufferDesc>(&description);
    constexpr std::size_t indexBytes = sizeof(std::uint32_t);
    if (!buffer || indexCount == 0 ||
        firstIndex > std::numeric_limits<std::size_t>::max() / indexBytes ||
        indexCount > std::numeric_limits<std::size_t>::max() / indexBytes)
        return false;
    const auto firstByte = static_cast<std::size_t>(firstIndex) * indexBytes;
    const auto countBytes = static_cast<std::size_t>(indexCount) * indexBytes;
    return firstByte <= buffer->size && countBytes <= buffer->size - firstByte;
}

bool is_instance_binding(const DescriptorBinding &binding) {
    return binding.type == DescriptorType::StructuredBuffer &&
           (binding.name == "instances" || binding.name == "instanceModels" ||
            binding.name == "instanceBuffer");
}

bool has_structured_instance_binding(const MeshRenderItem &mesh) {
    const auto *material = std::get_if<MaterialDesc>(&mesh.materialDescription);
    if (!material)
        return false;
    return std::any_of(material->bindings.begin(), material->bindings.end(), is_instance_binding);
}

struct ObjectDraw {
    MeshDraw draw;
    ResourceHandle objectBuffer{};
};

// A multi-material mesh often has many parts with the exact same model
// matrix. Share the read-only object uniform, even across different alpha
// tests. Scope the cache to a single build, never across graph generations.
class DepthUniforms {
    RenderGraph &graph_;
    ObjectFrameData last_{};
    ResourceHandle object_{};

  public:
    explicit DepthUniforms(RenderGraph &graph) : graph_(graph) {}

    template <typename T> ResourceHandle create(const T &value) const {
        BufferDesc desc;
        desc.size = sizeof(value);
        desc.stride = 16;
        desc.uniformBuffer = true;
        desc.initialData.resize(sizeof(value));
        std::memcpy(desc.initialData.data(), &value, sizeof(value));
        return graph_.create_buffer(desc);
    }

    ResourceHandle object(const math::Mat4 &model) {
        if (!object_ || std::memcmp(&last_.model, &model, sizeof(model)) != 0) {
            last_.model = model;
            object_ = create(last_);
        }
        return object_;
    }
};

// Both depth passes use the same coverage shader and the live material bindings.
// The common opaque path needs only the frame and model uniforms.
template <class AddAccess>
ResourceHandle depth_material(Renderer &renderer, RenderGraph &graph,
                              const PbrMaterialLibrary *materials, ResourceHandle surface,
                              ResourceHandle fallback, ResourceHandle frame, ResourceHandle object,
                              const char *name, const AddAccess &add) {
    bool masked = false;
    const auto selected = materials ? materials->depth_pipeline(surface, masked) : ResourceHandle{};
    const auto pipeline = selected ? selected : fallback;
    const auto import = [&](ResourceHandle handle, ResourceUsage usage) {
        if (!graph.contains_resource(handle))
            if (const auto *desc = renderer.resource_description(handle))
                graph.import_resource(handle, *desc);
        add(handle, usage);
    };
    import(pipeline, ResourceUsage::ShaderRead);
    MaterialDesc depth;
    depth.name = name;
    depth.pipeline = pipeline;
    depth.bindings.reserve(masked ? 5 : 2);
    depth.bindings.push_back({"SceneFrame", frame, DescriptorType::UniformBuffer, 2});
    depth.bindings.push_back({"ObjectFrame", object, DescriptorType::UniformBuffer, 3});
    if (masked) {
        const auto *desc = renderer.resource_description(surface);
        const auto *source = desc ? std::get_if<MaterialDesc>(desc) : nullptr;
        if (!source)
            return {};
        for (const auto &binding : source->bindings) {
            if (binding.space || (binding.slot != 0 && binding.slot != 1 && binding.slot != 4))
                continue;
            const auto usage = binding.type == DescriptorType::UniformBuffer
                                   ? ResourceUsage::UniformBuffer : ResourceUsage::ShaderRead;
            if (binding.resources.empty())
                import(binding.resource, usage);
            else
                for (auto handle : binding.resources)
                    import(handle, usage);
            depth.bindings.push_back(binding);
        }
        if (depth.bindings.size() != 5)
            return {};
    }
    return graph.create_material(depth);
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

std::uint64_t gpu_batch_key(const MeshRenderItem &mesh) {
    std::uint64_t key = core::legacyFnvOffset;
    const auto append = [&key](std::uint32_t value) {
        key ^= value;
        key *= core::fnv1aPrime;
    };
    append(mesh.material.id);
    append(mesh.vertexBuffer.id);
    append(mesh.indexBuffer.id);
    return key;
}
} // namespace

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

void RenderScene::extract(const World &world, const Renderer &renderer, float aspectRatio,
                          const RenderView *overrideView) {
    extract_impl(world, renderer, aspectRatio, overrideView, nullptr);
}

void RenderScene::extract_impl(const World &world, const Renderer &renderer, float aspectRatio,
                               const RenderView *overrideView, const SkinningRenderer *skinning) {
    meshes_.clear();
    shadowMeshes_.clear();
    shadowMaterials_.clear();
    skinnedCasters_.clear();
    sprites_.clear();
    lights_.clear();
    view_ = {};
    worldId_ = world.instance_id();
    stats_ = {};
    // GameObject transforms are authoritative for ECS-backed editor meshes.
    // world.find_object is a flat entity-index lookup, so extraction needs no
    // per-frame owner map and no hashing per mesh.
    view_ = overrideView ? *overrideView : extract_render_view(world, aspectRatio);
    const ViewFrustum frustum(view_.viewProjection);
    const bool cullByView = view_.has_camera() && view_.projection.farPlane > 0.0f;

    world.ecs().each<MeshRendererComponent, TransformComponent>(
        [&](Entity entity, const MeshRendererComponent &mesh, const TransformComponent &transform) {
            ++stats_.extractedMeshes;
            const auto *owner = world.find_object(entity);
            if (!mesh.visible || !transform.visible || mesh.indexCount == 0 ||
                (owner && !owner->active_in_hierarchy())) {
                ++stats_.culledMeshes;
                return;
            }
            MeshRenderItem item;
            item.entity = entity;
            item.vertexBuffer = mesh.vertexBuffer;
            item.indexBuffer = mesh.indexBuffer;
            item.material = mesh.material;
            item.indexCount = mesh.indexCount;
            item.firstIndex = mesh.firstIndex;
            item.vertexOffset = mesh.vertexOffset;
            // Chunk world matrix first: this is the DOTS-style path and needs no
            // authoring lookup.  Entities without one (raw ECS scene entities)
            // fall back to their local transform / GameObject matrix.
            if (const auto *chunkMatrix = world.ecs().try_get<ecs::LocalToWorld>(entity)) {
                item.transform = chunkMatrix->matrix;
            } else {
                item.transform = transform_matrix(transform.local);
                if (owner)
                    if (const auto *spatial =
                            owner->get_component<components::TransformComponent>())
                        item.transform = spatial->world_matrix();
            }
            if (skinning)
                skinning->resolve(item, renderer.device_generation());
            if (!item.skinned)
                if (const auto *history = world.ecs().try_get<DeformedMeshHistory>(entity))
                    item.previousVertexBuffer = history->previousVertices;
            const auto *vertex = matching_resource(renderer, item.vertexBuffer, ResourceKind::Buffer);
            const auto *index = matching_resource(renderer, item.indexBuffer, ResourceKind::Buffer);
            const auto *material = matching_resource(renderer, item.material, ResourceKind::Material);
            if (!vertex || !index || !material ||
                !index_range_matches(*index, item.firstIndex, item.indexCount))
                return;
            // Camera visibility cannot cull shadow casters: an off-screen object
            // can still cast a shadow into the visible camera frustum.
            shadowMaterials_.push_back(item.material);
            shadowMeshes_.push_back({item.vertexBuffer, item.indexBuffer, item.indexCount,
                                     item.transform, item.firstIndex, item.vertexOffset});
            if (item.skinned) {
                skinnedCasters_.emplace_back(entity, item.vertexBuffer);
            } else {
                item.boundsCenter = mesh.boundsCenter;
                item.boundsRadius = mesh.boundsRadius;
            }
            // Invalid bounds cannot establish invisibility. A zero radius also tells the
            // optional GPU culling pass to keep this batch unculled.
            // Never replace a missing pose bound with an animated mesh's bind-pose sphere.
            if (!(item.boundsRadius > 0) || !math::IsFinite(item.boundsRadius) ||
                !math::IsFinite(item.boundsCenter.x) || !math::IsFinite(item.boundsCenter.y) ||
                !math::IsFinite(item.boundsCenter.z)) {
                item.boundsCenter = {};
                item.boundsRadius = 0;
            } else if (cullByView &&
                       !frustum.intersects(item.transform, item.boundsCenter, item.boundsRadius)) {
                ++stats_.culledMeshes;
                return;
            }
            // Off-screen shadow casters need only handles. Copy bindings for visible meshes.
            item.vertexDescription = resource_metadata(*vertex);
            item.indexDescription = resource_metadata(*index);
            item.materialDescription = resource_metadata(*material);
            item.gpuDriven = !item.skinned && mesh.gpuDriven && has_structured_instance_binding(item);
            meshes_.push_back(std::move(item));
            ++stats_.visibleMeshes;
        });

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
}

void ForwardRenderer::build(Renderer &renderer, const RenderScene &scene,
                            ResourceHandle colorTarget, const TextureDesc &colorDescription,
                            ResourceHandle depthTarget, const TextureDesc &depthDescription,
                            const GpuDrivenSettings &gpuDriven, RenderGraph *graphOverride,
                            const RenderView *viewOverride, bool preserveDepth,
                            float materialMipBias) {
    auto &graph = graphOverride ? *graphOverride : renderer.graph();
    const auto firstPass = graph.passes().size();
    const auto &view = viewOverride ? *viewOverride : scene.view();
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

    const auto lights = make_gpu_light_data(scene.lights());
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
    const auto bindShadows = [&](MaterialDesc &material) {
        if (!currentShadows)
            return;
        for (auto &binding : material.bindings) {
            if (binding.name == "ShadowAtlas" && binding.type == DescriptorType::Texture)
                binding.resource = shadowAtlas_;
            if (binding.name == "ShadowFrame" && binding.type == DescriptorType::UniformBuffer)
                binding.resource = shadowFrame_;
        }
    };

    const auto append_material_dependencies = [&](const MaterialDesc &material,
                                                  std::vector<ResourceAccess> &accesses) {
        const auto append = [&](ResourceHandle handle, ResourceUsage usage) {
            if (!handle)
                return;
            if (!graph.contains_resource(handle)) {
                const auto *description = renderer.resource_description(handle);
                if (description)
                    graph.import_resource(handle, *description);
            }
            if (std::none_of(accesses.begin(), accesses.end(), [&](const auto &existing) {
                    return existing.resource.id == handle.id;
                }))
                accesses.push_back({handle, usage});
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
    const auto objectBufferFor = [&](const MeshRenderItem &mesh) {
        const ObjectFrameData objectData{mesh.transform};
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
    for (const auto &mesh : scene.meshes())
        sortedMeshes.push_back(&mesh);
    std::sort(sortedMeshes.begin(), sortedMeshes.end(), [](const auto *lhs, const auto *rhs) {
        if (lhs->material.id != rhs->material.id)
            return lhs->material.id < rhs->material.id;
        if (lhs->vertexBuffer.id != rhs->vertexBuffer.id)
            return lhs->vertexBuffer.id < rhs->vertexBuffer.id;
        if (lhs->indexBuffer.id != rhs->indexBuffer.id)
            return lhs->indexBuffer.id < rhs->indexBuffer.id;
        if (lhs->gpuDriven != rhs->gpuDriven)
            return lhs->gpuDriven < rhs->gpuDriven;
        return lhs->entity.id < rhs->entity.id;
    });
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
    // A scene target is shared by all material/mesh batches.  Only the first
    // graphics pass may clear it; clearing on every batch makes the last
    // material group erase all previously rendered objects.
    bool colorTargetCleared = false;
    for (std::size_t offset = 0; offset < sortedMeshes.size();) {
        const auto start = offset;
        const auto &first = *sortedMeshes[start];
        const auto material = first.material;
        const auto vertexBuffer = first.vertexBuffer;
        const auto indexBuffer = first.indexBuffer;
        const bool gpuDrivenMesh = first.gpuDriven;
        graph.import_resource(vertexBuffer, first.vertexDescription);
        graph.import_resource(indexBuffer, first.indexDescription);
        graph.import_resource(material, first.materialDescription);
        while (offset < sortedMeshes.size() && sortedMeshes[offset]->material.id == material.id &&
               sortedMeshes[offset]->vertexBuffer.id == vertexBuffer.id &&
               sortedMeshes[offset]->indexBuffer.id == indexBuffer.id &&
               sortedMeshes[offset]->gpuDriven == gpuDrivenMesh)
            ++offset;
        const auto count = offset - start;
        if (gpuDrivenMesh) {
            const auto key = gpu_batch_key(first);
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
                    {"gpu_culling_" + std::to_string(key),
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
                    "gpu_cull_" + std::to_string(key),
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
            auto batchMaterial = std::get<MaterialDesc>(first.materialDescription);
            bindShadows(batchMaterial);
            for (auto &binding : batchMaterial.bindings) {
                if (is_instance_binding(binding))
                    binding.resource = gpuIt->second.instanceBuffer;
                if (lightBuffer_ && binding.type == DescriptorType::StructuredBuffer &&
                    (binding.name == "lights" || binding.name == "lightBuffer"))
                    binding.resource = lightBuffer_;
            }
            const auto hasLightsBinding =
                std::any_of(batchMaterial.bindings.begin(), batchMaterial.bindings.end(),
                            [](const auto &binding) {
                                return binding.type == DescriptorType::StructuredBuffer &&
                                       (binding.name == "lights" || binding.name == "lightBuffer");
                            });
            const auto gpuMaterial = graph.create_material(batchMaterial);
            std::vector<ResourceAccess> accesses{
                {colorTarget, ResourceUsage::ColorAttachment},
                {gpuMaterial, ResourceUsage::ShaderRead},
                {sceneBuffer_, ResourceUsage::ShaderRead},
                {vertexBuffer, ResourceUsage::VertexBuffer},
                {indexBuffer, ResourceUsage::IndexBuffer},
                {gpuIt->second.instanceBuffer, ResourceUsage::ShaderRead}};
            if (indirect)
                accesses.push_back({gpuIt->second.argumentBuffer, ResourceUsage::IndirectArguments});
            if (lightBuffer_ && hasLightsBinding)
                accesses.push_back({lightBuffer_, ResourceUsage::ShaderRead});
            if (depthTarget)
                accesses.push_back({depthTarget, ResourceUsage::DepthStencil});
            append_material_dependencies(batchMaterial, accesses);
            graph.add_pass(
                "gpu_mesh_batch_" + std::to_string(key), std::move(accesses),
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
        auto batchMaterialDescription = std::get<MaterialDesc>(first.materialDescription);
        bindShadows(batchMaterialDescription);
        for (auto &binding : batchMaterialDescription.bindings) {
            if (lightBuffer_ && binding.type == DescriptorType::StructuredBuffer &&
                (binding.name == "lights" || binding.name == "lightBuffer"))
                binding.resource = lightBuffer_;
        }
        const auto hasLightsBinding =
            std::any_of(batchMaterialDescription.bindings.begin(),
                        batchMaterialDescription.bindings.end(), [](const auto &binding) {
                            return binding.type == DescriptorType::StructuredBuffer &&
                                   (binding.name == "lights" || binding.name == "lightBuffer");
                        });
        const auto graphMaterial = graph.create_material(batchMaterialDescription);
        std::vector<ResourceAccess> accesses{{colorTarget, ResourceUsage::ColorAttachment},
                                             {graphMaterial, ResourceUsage::ShaderRead},
                                             {sceneBuffer_, ResourceUsage::ShaderRead}};
        if (lightBuffer_ && hasLightsBinding)
            accesses.push_back({lightBuffer_, ResourceUsage::ShaderRead});
        // The sort key already guarantees shared geometry. Keep only replay data.
        accesses.push_back({vertexBuffer, ResourceUsage::VertexBuffer});
        accesses.push_back({indexBuffer, ResourceUsage::IndexBuffer});
        std::vector<ObjectDraw> batch;
        batch.reserve(count);
        accesses.reserve(accesses.size() + count + batchMaterialDescription.bindings.size() + 2);
        for (auto index = start; index < offset; ++index) {
            const auto &mesh = *sortedMeshes[index];
            const auto object = objectBufferFor(mesh);
            if (!object)
                return;
            if (const auto *description = renderer.resource_description(object))
                graph.import_resource(object, *description);
            accesses.push_back({object, ResourceUsage::ShaderRead});
            batch.push_back({{vertexBuffer, indexBuffer, mesh.indexCount, mesh.transform,
                              mesh.firstIndex, mesh.vertexOffset}, object});
        }
        if (depthTarget)
            accesses.push_back({depthTarget, ResourceUsage::DepthStencil});
        append_material_dependencies(batchMaterialDescription, accesses);
        graph.add_pass(
            "mesh_batch_" + std::to_string(material.id), std::move(accesses),
            [batch = std::move(batch), graphMaterial, sceneBuffer = sceneBuffer_](auto &backend,
                                                                                  const auto &) {
                backend.bind_material(graphMaterial);
                backend.bind_uniform_buffer(sceneBuffer, 2, 0);
                for (const auto &mesh : batch) {
                    backend.bind_uniform_buffer(mesh.objectBuffer, 3, 0);
                    backend.draw_mesh(mesh.draw);
                }
            },
            RenderQueue::Graphics, true, !colorTargetCleared);
        colorTargetCleared = true;
    }

    for (auto it = objectBuffers_.begin(); it != objectBuffers_.end();) {
        if (it->second.lastSeen == buildSerial_) {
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
        if (depthTarget)
            clear.push_back({depthTarget, ResourceUsage::DepthStencil});
        graph.add_pass("empty_scene_clear", std::move(clear), [](auto &, const auto &) {});
    }
    if (preserveDepth)
        for (auto i = firstPass; i < graph.passes().size(); ++i)
            graph.set_depth_clear(i, false);
}

void ForwardRenderer::build_depth(Renderer &renderer, RenderGraph &graph, const RenderScene &scene,
                                  const RenderView &view, ResourceHandle pipeline,
                                  ResourceHandle depth, const TextureDesc &description,
                                  const PbrMaterialLibrary *materials, float materialMipBias) {
    graph.import_resource(depth, description);
    if (const auto *resource = renderer.resource_description(pipeline))
        graph.import_resource(pipeline, *resource);
    DepthUniforms uniforms(graph);
    SceneFrameData frame;
    frame.viewProjection = view.viewProjection;
    frame.lightingParameters[1] = materialMipBias;
    const auto camera = uniforms.create(frame);
    struct Draw {
        MeshDraw mesh;
        ResourceHandle material;
    };
    std::vector<Draw> draws;
    std::vector<ResourceAccess> accesses{{depth, ResourceUsage::DepthStencil},
                                         {camera, ResourceUsage::UniformBuffer}};
    std::unordered_set<std::uint32_t> seen{depth.id, camera.id};
    const auto append = [&](ResourceHandle handle, ResourceUsage usage) {
        if (seen.insert(handle.id).second)
            accesses.push_back({handle, usage});
    };
    for (const auto &mesh : scene.meshes()) {
        graph.import_resource(mesh.vertexBuffer, mesh.vertexDescription);
        graph.import_resource(mesh.indexBuffer, mesh.indexDescription);
        const auto object = uniforms.object(mesh.transform);
        const auto material = depth_material(renderer, graph, materials, mesh.material, pipeline,
                                             camera, object, "depth_object", append);
        if (!material)
            continue;
        append(object, ResourceUsage::UniformBuffer);
        append(material, ResourceUsage::ShaderRead);
        append(mesh.vertexBuffer, ResourceUsage::VertexBuffer);
        append(mesh.indexBuffer, ResourceUsage::IndexBuffer);
        draws.push_back({{mesh.vertexBuffer, mesh.indexBuffer, mesh.indexCount, mesh.transform,
                          mesh.firstIndex, mesh.vertexOffset},
                         material});
    }
    const auto index = graph.add_pass("scene_depth_prepass", std::move(accesses), {},
                                      RenderQueue::Graphics, true, true);
    graph.set_command_recorder(index, [draws = std::move(draws)](auto &commands, const auto &) {
        for (const auto &draw : draws) {
            commands.bind_material(draw.material);
            commands.draw_mesh(draw.mesh);
        }
    });
}

void ForwardRenderer::release(Renderer &renderer) {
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
                                    const PbrMaterialLibrary *materials) {
    shadowCascades_.clear();
    shadowFrame_ = shadowAtlas_ = {};
    shadowGeneration_ = 0;
    if (!settings.enabled || !shadowPipeline || !shadowTarget || scene.lights().empty())
        return;
    const auto nearPlane = std::max(0.001f, scene.view().projection.nearPlane);
    const auto farPlane = std::max(
        nearPlane + 0.001f, std::min(scene.view().projection.farPlane, settings.maxDistance));
    const auto directional =
        std::find_if(scene.lights().begin(), scene.lights().end(), [](const LightRenderItem &item) {
            return item.light.type == LightType::Directional && item.light.castsShadow;
        });
    const auto cascadeCount = directional == scene.lights().end() ? 0u :
                              std::clamp(settings.cascadeCount, 1u, 8u);
    // Keep directional splits first. Use the remaining atlas slots for
    // perspective lights in the same order as the forward light buffer.
    std::array<unsigned,8> spotLights{};
    unsigned tiles = cascadeCount;
    for (unsigned i=0; i<scene.lights().size() && tiles<8; ++i) {
        const auto &item = scene.lights()[i];
        const auto &l = item.light;
        if (l.type == LightType::Spot && l.castsShadow && l.intensity > 0 &&
            l.range > .001f && std::isfinite(l.range) && l.outerCone > 0 && l.outerCone < 1 &&
            math::LengthSquared(light_direction(item)) > .5f)
            spotLights[tiles++] = i;
    }
    if (!tiles) return;
    // With 5-8 lights reserve the upper-left 2x2 block for the sun.
    // The first two columns on the first two rows are never assigned to spots.
    const bool largeKey = cascadeCount==1 && settings.focusRadius>0 && tiles>=5;
    const auto tileCount = largeKey ? 4u : unsigned(std::ceil(std::sqrt(float(tiles))));
    const unsigned side = std::min(shadowDescription.width, shadowDescription.height) / tileCount;
    if (!side) return;
    const auto direction = cascadeCount ? math::Normalize(light_direction(*directional)) : math::Vec3{};
    shadowCascades_.reserve(tiles);
    for (std::uint32_t index = 0; index < cascadeCount; ++index) {
        const auto ratio = static_cast<float>(index + 1u) / static_cast<float>(cascadeCount);
        const auto previousRatio = static_cast<float>(index) / static_cast<float>(cascadeCount);
        ShadowCascade cascade;
        cascade.index = index;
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
        shadowCascades_.push_back(cascade);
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
        spot.nearDistance = spot.farDistance*.0125f;
        const auto axis = light_direction(item);
        const auto eye = item.transform.position;
        const auto up = std::abs(axis.y) > .98f ? math::Vec3{0,0,1} : math::Vec3{0,1,0};
        const auto projection = math::Perspective(std::clamp(item.light.outerCone*math::Pi,
                                              .002f,math::Pi-.002f),1.f,spot.nearDistance,spot.farDistance);
        spot.viewProjection = math::Multiply(projection,math::LookAt(eye,eye+axis,up));
        shadowCascades_.push_back(spot);
    }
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
                           static_cast<float>(std::distance(scene.lights().begin(), directional))};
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
    // Reverse lookup for the first 32 lights. Four one-based tile IDs
    // per float use 16 exact integer bits and preserve the uniform ABI.
    for (unsigned slot=cascadeCount; slot<tiles; ++slot) {
        const unsigned light = spotLights[slot];
        if (light<32)
            shadowData.distances[light/4].w += float((slot+1u) << (4*(light%4)));
    }
    shadowFrame_ = uniforms.create(shadowData);
    shadowAtlas_ = shadowTarget;
    shadowGeneration_ = graph.generation();
    struct ShadowDraw {
        MeshDraw draw;
        ResourceHandle object;
        ResourceHandle surface;
    };
    std::vector<ShadowDraw> draws;
    draws.reserve(scene.shadow_meshes().size());
    for (std::size_t i = 0; i < scene.shadow_meshes().size(); ++i) {
        const auto &draw = scene.shadow_meshes()[i];
        if (materials && !materials->casts_shadow(scene.shadow_materials()[i])) continue;
        const auto *vertex = renderer.resource_description(draw.vertexBuffer);
        const auto *index = renderer.resource_description(draw.indexBuffer);
        if (!vertex || !index)
            continue;
        graph.import_resource(draw.vertexBuffer, *vertex);
        graph.import_resource(draw.indexBuffer, *index);
        // Adjacent opaque surfaces with the same depth state may share
        // one draw on every shadow tile. Cutouts keep their own alpha tests.
        if (materials && !draws.empty()) {
            auto &prev=draws.back();
            bool masked=false, previousMasked=false;
            const auto pipe=materials->depth_pipeline(scene.shadow_materials()[i],masked);
            const auto prior=materials->depth_pipeline(prev.surface,previousMasked);
            if (pipe && pipe.id==prior.id && !masked && !previousMasked &&
                draw.vertexBuffer.id==prev.draw.vertexBuffer.id && draw.indexBuffer.id==prev.draw.indexBuffer.id &&
                draw.vertexOffset==prev.draw.vertexOffset && draw.instanceCount==1 && prev.draw.instanceCount==1 &&
                std::uint64_t(prev.draw.firstIndex)+prev.draw.indexCount==draw.firstIndex &&
                std::uint64_t(prev.draw.indexCount)+draw.indexCount<=UINT32_MAX &&
                !std::memcmp(&prev.draw.transform,&draw.transform,sizeof(draw.transform))) {
                prev.draw.indexCount+=draw.indexCount;
                continue;
            }
        }
        draws.push_back({draw, uniforms.object(draw.transform),
                         scene.shadow_materials()[i]});
    }
    for (const auto &cascade : shadowCascades_) {
        SceneFrameData frame;
        frame.viewProjection = cascade.viewProjection;
        const auto frameBuffer = uniforms.create(frame);
        struct BoundDraw {
            MeshDraw draw;
            ResourceHandle material;
        };
        std::vector<BoundDraw> boundDraws;
        std::vector<ResourceAccess> accesses{{shadowTarget, ResourceUsage::DepthStencil},
                                             {frameBuffer, ResourceUsage::UniformBuffer}};
        std::unordered_set<std::uint32_t> seen{shadowTarget.id, frameBuffer.id};
        const auto add_access = [&](ResourceHandle handle, ResourceUsage usage) {
            if (seen.insert(handle.id).second)
                accesses.push_back({handle, usage});
        };
        for (const auto &draw : draws) {
            const auto material = depth_material(renderer, graph, materials, draw.surface,
                                                 shadowPipeline, frameBuffer, draw.object,
                                                 "shadow_cascade_material", add_access);
            if (!material)
                continue;
            boundDraws.push_back({draw.draw, material});
            add_access(draw.draw.vertexBuffer, ResourceUsage::VertexBuffer);
            add_access(draw.draw.indexBuffer, ResourceUsage::IndexBuffer);
            add_access(draw.object, ResourceUsage::UniformBuffer);
            add_access(material, ResourceUsage::ShaderRead);
        }
        graph.add_pass(
            (cascade.index < cascadeCount ? "shadow_cascade_" : "shadow_spot_") + std::to_string(cascade.index), std::move(accesses),
            [draws = std::move(boundDraws), cascade](auto &backend, const auto &) {
                backend.set_viewport(
                    static_cast<float>(cascade.atlasX), static_cast<float>(cascade.atlasY),
                    static_cast<float>(cascade.atlasSize), static_cast<float>(cascade.atlasSize));
                for (const auto &draw : draws) {
                    backend.bind_material(draw.material);
                    backend.draw_mesh(draw.draw);
                }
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
