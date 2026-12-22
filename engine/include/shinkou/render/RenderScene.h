#pragma once

#include "shinkou/Math.h"
#include "shinkou/World.h"
#include "shinkou/render/RenderTypes.h"
#include <array>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace shinkou::render {
class Renderer;
class RenderGraph;
class PbrMaterialLibrary;
class SkinningRenderer;

struct TransformComponent {
    math::Transform local{};
    bool visible{true};
};

struct CameraComponent {
    float verticalFieldOfView{math::Pi / 3.0f};
    float orthographicSize{10.0f};
    float nearPlane{0.05f};
    float farPlane{1000.0f};
    bool orthographic{false};
    bool active{true};
};

struct MeshRendererComponent {
    ResourceHandle vertexBuffer{};
    ResourceHandle indexBuffer{};
    ResourceHandle material{};
    std::uint32_t indexCount{0};
    bool visible{true};
    bool gpuDriven{false};
    math::Vec3 boundsCenter{};
    float boundsRadius{1.0f};
    // Range within shared geometry buffers. Appended to preserve existing
    // aggregate initialization at call sites.
    std::uint32_t firstIndex{0};
    std::int32_t vertexOffset{0};
};

// Optional previous pose for an externally deformed PBR stream. Its handle
// must match the vertex stream submitted by the same view last frame.
// Reuse the current handle for a stationary pose, omit on a discontinuity.
struct DeformedMeshHistory {
    ResourceHandle previousVertices{};
};

struct SpriteRendererComponent {
    ResourceHandle texture{};
    ResourceHandle material{};
    math::Vec2 size{1.0f, 1.0f};
    float rotation{0.0f};
    bool visible{true};
};

enum class LightType { Directional, Point, Spot };

struct LightComponent {
    LightType type{LightType::Directional};
    math::Vec3 color{1.0f, 1.0f, 1.0f};
    float intensity{1.0f};
    float range{10.0f};
    float innerCone{0.5f};
    float outerCone{0.8f};
    bool castsShadow{false};
    bool visible{true};
};

struct ShadowSettings {
    std::uint32_t atlasSize{2048};
    std::uint32_t cascadeCount{4};
    float maxDistance{100.0f};
    float bias{0.001f};
    bool enabled{true};
    // Optional world-space region for a single directional map. Zero uses
    // the camera frustum. Useful for fixed arenas with moving cameras.
    math::Vec3 focusCenter{};
    float focusRadius{};
};

struct ShadowCascade {
    std::uint32_t index{0};
    math::Mat4 viewProjection{math::Mat4::Identity()};
    float nearDistance{0.0f};
    float farDistance{0.0f};
    std::uint32_t atlasX{0};
    std::uint32_t atlasY{0};
    std::uint32_t atlasSize{0};
};

// Local single scattering in the forward pass. Zero extinction skips the
// volume path. The caller supplies animation time so paused views stay still.
struct VolumetricFog {
    float density{}; // extinction per world unit
    float timeSeconds{};
};

struct RenderView {
    Entity camera{};
    math::Transform transform{};
    CameraComponent projection{};
    math::Mat4 viewMatrix{math::Mat4::Identity()};
    math::Mat4 projectionMatrix{math::Mat4::Identity()};
    math::Mat4 viewProjection{math::Mat4::Identity()};
    bool cameraAvailable{false};
    // Authoring cameras may not have an ECS entity.
    ObjectId cameraObject{};
    VolumetricFog fog{};
    bool has_camera() const noexcept {
        return cameraAvailable || static_cast<bool>(camera);
    }
};

struct RenderSceneStats {
    std::size_t extractedMeshes{0};
    std::size_t visibleMeshes{0};
    std::size_t culledMeshes{0};
    std::size_t extractedSprites{0};
};

struct GpuDrivenSettings {
    bool enabled{false};
    ResourceHandle cullingPipeline{};
    std::uint32_t groupSize{64};
    // Direct indexed instancing keeps the instance binding but skips compute culling.
    bool preferIndirect{true};
};

struct LightRenderItem {
    Entity entity{};
    LightComponent light{};
    math::Transform transform{};
};

// Shared CPU/shader ABI used by forward shading and feature-graph culling.
struct GpuLightData {
    float position[4]{}, direction[4]{}, colorIntensity[4]{}, parameters[4]{};
};
static_assert(sizeof(GpuLightData) == 64);
std::vector<GpuLightData> make_gpu_light_data(const std::vector<LightRenderItem> &lights);

struct SceneFrameData {
    math::Mat4 viewProjection{math::Mat4::Identity()};
    float cameraPositionAndFlags[4]{0.0f, 0.0f, 0.0f, 0.0f};
    // light count, material mip bias, local fog density, fog time
    float lightingParameters[4]{0.0f, 0.0f, 0.0f, 0.0f};
};

struct ObjectFrameData {
    math::Mat4 model{math::Mat4::Identity()};
};

struct ShadowFrameData {
    std::array<math::Mat4, 8> viewProjection{};
    std::array<math::Vec4, 8> atlasRect{};
    std::array<math::Vec4, 8> distances{};
    math::Vec4 cameraPosition{}, cameraForward{}, settings{};
};

struct MeshRenderItem {
    Entity entity{};
    ResourceHandle vertexBuffer{};
    ResourceHandle indexBuffer{};
    ResourceHandle material{};
    std::uint32_t indexCount{0};
    math::Mat4 transform{math::Mat4::Identity()};
    ResourceDesc vertexDescription{};
    ResourceDesc indexDescription{};
    ResourceDesc materialDescription{};
    bool gpuDriven{false};
    math::Vec3 boundsCenter{};
    float boundsRadius{1.0f};
    std::uint32_t firstIndex{0};
    std::int32_t vertexOffset{0};
    bool skinned{};
    ResourceHandle previousVertexBuffer{};
};

struct SpriteRenderItem {
    Entity entity{};
    ResourceHandle texture{};
    ResourceHandle material{};
    math::Vec2 position{};
    math::Vec2 size{1.0f, 1.0f};
    float rotation{0.0f};
    ResourceDesc textureDescription{};
    ResourceDesc materialDescription{};
};

RenderView make_render_view(const CameraComponent &, const math::Transform &, float aspectRatio,
                            Entity camera = {});
RenderView extract_render_view(const World &world, float aspectRatio);

class RenderScene {
    friend class SkinningRenderer;
    void extract_impl(const World &, const Renderer &, float, const RenderView *,
                      const SkinningRenderer *);
    std::vector<MeshRenderItem> meshes_;
    std::vector<MeshDraw> shadowMeshes_;
    std::vector<ResourceHandle> shadowMaterials_;
    // Only deformed casters need a pose upload. Includes off-camera casters.
    std::vector<std::pair<Entity, ResourceHandle>> skinnedCasters_;
    std::vector<SpriteRenderItem> sprites_;
    std::vector<LightRenderItem> lights_;
    RenderView view_{};
    std::uint64_t worldId_{};

  public:
    void extract(const World &world, const Renderer &renderer, float aspectRatio = 16.0f / 9.0f,
                 const RenderView *overrideView = nullptr);
    const std::vector<MeshRenderItem> &meshes() const noexcept {
        return meshes_;
    }
    const std::vector<ResourceHandle> &shadow_materials() const noexcept { return shadowMaterials_; }
    const std::vector<MeshDraw> &shadow_meshes() const noexcept {
        return shadowMeshes_;
    }
    const std::vector<SpriteRenderItem> &sprites() const noexcept {
        return sprites_;
    }
    const std::vector<LightRenderItem> &lights() const noexcept {
        return lights_;
    }
    const RenderView &view() const noexcept {
        return view_;
    }
    std::uint64_t world_id() const noexcept { return worldId_; }
    const RenderSceneStats &stats() const noexcept {
        return stats_;
    }

  private:
    RenderSceneStats stats_{};
};

class ForwardRenderer {
    ResourceHandle sceneBuffer_{};
    BufferDesc sceneBufferDescription_{};
    ResourceHandle identityObjectBuffer_{};
    BufferDesc identityObjectDescription_{};
    // Mark cache entries during normal lookup instead of rebuilding per-frame sets.
    std::uint64_t buildSerial_{};
    struct ObjectBuffer {
        ResourceHandle handle{};
        std::uint64_t lastSeen{};
    };
    std::unordered_map<Entity, ObjectBuffer, EntityHash> objectBuffers_;
    struct GpuBatchResources {
        std::uint64_t lastSeen{};
        ResourceHandle instanceBuffer{};
        ResourceHandle argumentBuffer{};
        BufferDesc instanceDescription{};
        BufferDesc argumentDescription{};
    };
    std::unordered_map<std::uint64_t, GpuBatchResources> gpuBatches_;
    ResourceHandle lightBuffer_{};
    BufferDesc lightBufferDescription_{};
    std::vector<ShadowCascade> shadowCascades_;
    ResourceHandle shadowFrame_{}, shadowAtlas_{};
    std::uint64_t shadowGeneration_{0};

  public:
    void build(Renderer &renderer, const RenderScene &scene, ResourceHandle colorTarget,
               const TextureDesc &colorDescription, ResourceHandle depthTarget = {},
               const TextureDesc &depthDescription = {}, const GpuDrivenSettings &gpuDriven = {},
               RenderGraph *graphOverride = nullptr, const RenderView *viewOverride = nullptr,
               bool preserveDepth = false, float materialMipBias = 0);
    void build_shadows(Renderer &renderer, const RenderScene &scene, const ShadowSettings &settings,
                       ResourceHandle shadowPipeline, ResourceHandle shadowTarget,
                       const TextureDesc &shadowDescription, RenderGraph *graphOverride = nullptr,
                       const PbrMaterialLibrary *materials = nullptr);
    void build_depth(Renderer &renderer, RenderGraph &graph, const RenderScene &scene,
                     const RenderView &view, ResourceHandle pipeline, ResourceHandle depth,
                     const TextureDesc &description, const PbrMaterialLibrary *materials = nullptr,
                     float materialMipBias = 0.0f);
    const std::vector<ShadowCascade> &shadow_cascades() const noexcept {
        return shadowCascades_;
    }
    // Handles belong to the current graph only.
    ResourceHandle shadow_frame(const RenderGraph &graph) const;
    ResourceHandle prepare_present(Renderer &renderer);
    ResourceHandle scene_buffer() const noexcept {
        return sceneBuffer_;
    }
    ResourceHandle light_buffer() const noexcept {
        return lightBuffer_;
    }
    void release(Renderer &renderer);
};
} // namespace shinkou::render
