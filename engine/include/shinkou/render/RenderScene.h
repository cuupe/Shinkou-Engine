#pragma once

#include "shinkou/Math.h"
#include "shinkou/World.h"
#include "shinkou/render/RenderTypes.h"
#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace shinkou::render {
class Renderer;
class RenderGraph;
class PbrMaterialLibrary;
class SkinningRenderer;
class RenderScene;
class StaticMeshPage;
namespace detail { class ShadowAtlasCache; struct StaticCasterStream; struct StaticCasterPool; }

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
    // Permit depth masks for perspective surface lighting. False preserves
    // the original angular tiles and linear fallback, including for fog.
    bool lightDepthBins{true};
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

// Camera membership occupies the following bit in static-page scratch keys.
inline constexpr unsigned MaxShadowTiles = 24;
inline constexpr unsigned ShadowMaskAll = (1u << MaxShadowTiles) - 1u;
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
    // Each spot uses one tile. A point light reserves six consecutive faces.
    std::uint32_t maxTiles{MaxShadowTiles};
    // Standard pipeline only. Reuse the last fully submitted static atlas.
    bool reuseStaticAtlas{true};
};

struct ShadowReuseStats {
    std::size_t tiles{}, casters{};
    bool cacheable{}, reused{};
};

struct ShadowCascade {
    std::uint32_t index{0};
    math::Mat4 viewProjection{math::Mat4::Identity()};
    float nearDistance{0.0f};
    float farDistance{0.0f};
    std::uint32_t atlasX{0};
    std::uint32_t atlasY{0};
    std::uint32_t atlasSize{0};
    std::uint32_t atlasLight{~0u}, cubeFace{~0u};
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
    // Absolute position of the rendering origin. Cameras, dynamic ECS poses
    // and lights stay relative to it. Static pages subtract it in double.
    std::array<double, 3> worldOrigin{};
    bool has_camera() const noexcept {
        return cameraAvailable || static_cast<bool>(camera);
    }
};

struct RenderSceneStats {
    std::size_t extractedMeshes{0};
    std::size_t visibleMeshes{0};
    std::size_t culledMeshes{0};
    std::size_t extractedSprites{0};
    std::size_t staticPages{}, rejectedPages{}, proxyPages{}, staticNodes{};
    std::size_t staticLeafTests{}, staticCandidates{}, skippedByProxy{};
    std::size_t hizTests{}, hizRejected{};
    std::size_t rayMeshes{}, rayPagesReused{}, rayPagesRebuilt{};
};

// Solid, fully opaque inner boxes in camera-relative world coordinates. Never use
// an object's *outer* bounds as an occluder. Remove proxies with their owners.
struct OcclusionBox { math::Vec3 lo{}, hi{}; };
// Query the union of camera and shadow views. Legacy consumers can use extract().
struct RasterExtraction {
    ShadowSettings shadows{};
    unsigned width{}, height{};
    const std::vector<OcclusionBox> *occluders{};
    // Optional distinct output for RayLighting. Carries all opaque draws in
    // shadow_meshes()/shadow_materials(), lights and view. Reuse across frames
    // to retain unchanged static page ranges. The pointer is never retained.
    RenderScene *rayScene{};
    // Allow an independent translation stream for large static shadow sets.
    // Full draw descriptions remain available through the shadow getters.
    bool compactCasters{};
};

struct StaticPageRequest {
    Entity page{};
    float projectedError{}; // largest error in pixels across camera and shadow views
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
    std::array<math::Mat4, MaxShadowTiles> viewProjection{};
    std::array<math::Vec4, MaxShadowTiles> atlasRect{};
    std::array<math::Vec4, MaxShadowTiles> distances{};
    math::Vec4 cameraPosition{}, cameraForward{}, settings{};
    std::array<std::uint32_t,64> localSlots{}; // 256 one-based byte indices
};

struct MeshRenderItem {
    Entity entity{};
    ResourceHandle vertexBuffer{};
    ResourceHandle indexBuffer{};
    ResourceHandle material{};
    std::uint32_t indexCount{0};
    math::Mat4 transform{math::Mat4::Identity()};
    // Shared immutable snapshots outlive extraction and renderer resource changes.
    // Geometry descriptions contain layout metadata only, never the upload payload.
    std::shared_ptr<const BufferDesc> vertexDescription;
    std::shared_ptr<const BufferDesc> indexDescription;
    std::shared_ptr<const MaterialDesc> materialDescription;
    bool gpuDriven{false};
    math::Vec3 boundsCenter{};
    float boundsRadius{1.0f};
    std::uint32_t firstIndex{0};
    std::int32_t vertexOffset{0};
    bool skinned{};
    bool instanced{};
    ResourceHandle previousVertexBuffer{};
    bool transparent() const noexcept {
        return materialDescription && materialDescription->blend != SurfaceBlend::Opaque;
    }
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
    friend class ForwardRenderer;
    std::shared_ptr<detail::StaticCasterStream> staticCasters_;
    std::shared_ptr<detail::StaticCasterPool> casterPool_;
    template <class T> struct SnapshotPool {
        struct Entry {
            std::shared_ptr<T> value;
            bool seen{};
        };
        std::unordered_map<std::uint32_t, Entry> entries;
        void begin();
        std::shared_ptr<const T> capture(std::uint32_t id, const ResourceDesc &source);
    };
    SnapshotPool<BufferDesc> bufferSnapshots_;
    SnapshotPool<MaterialDesc> materialSnapshots_;
    void begin_snapshots();
    void snapshot_resources(MeshRenderItem &, const ResourceDesc &vertex,
                            const ResourceDesc &index, const ResourceDesc &material);
    void extract_impl(const World &, const Renderer &, float, const RenderView *,
                      const SkinningRenderer *, const RasterExtraction * = nullptr);
    void store_mesh(const Renderer &, const MeshRendererComponent &, MeshRenderItem &,
                    bool visible, std::uint32_t shadows, RenderScene *rays = nullptr);
    void extract_pages(const World &, const Renderer &, const RasterExtraction *);
    struct RayPage {
        std::weak_ptr<const StaticMeshPage> page;
        math::Vec3 offset{};
        std::size_t first{}, count{};
        std::uint64_t lifetime{};
        std::vector<std::uint8_t> eligible;
        bool allAlive{};
    };
    std::vector<RayPage> rayPages_;
    std::uint64_t geometryRevision_{}, staticGeometryRevision_{};
    std::size_t rayDynamicCount_{};
    std::size_t rayWrite_{};
    bool rayChanged_{};
    bool ray_eligible(const Renderer &, const MeshRendererComponent &) const;
    void append_ray(MeshDraw &&, ResourceHandle);
    struct EligibilityCache;
    bool extract_ray_page(const World &, const Renderer &,
                          const std::shared_ptr<const StaticMeshPage> &, math::Vec3 offset,
                          std::size_t pageIndex, EligibilityCache &);
    std::vector<std::uint64_t> pageScratch_;
    std::vector<MeshRenderItem> meshes_;
    std::vector<MeshDraw> shadowMeshes_;
    std::vector<ResourceHandle> shadowMaterials_;
    std::vector<math::Vec4> shadowBounds_;
    std::vector<std::uint32_t> shadowMasks_;
    bool deformedShadows_{};
    std::vector<ShadowCascade> rasterCascades_;
    std::vector<StaticPageRequest> requests_;
    std::vector<Entity> detailedPages_;
    ShadowSettings rasterShadows_{};
    bool rasterOnly_{};
    // Only deformed casters need a pose upload. Includes off-camera casters.
    std::vector<std::pair<Entity, ResourceHandle>> skinnedCasters_;
    std::vector<SpriteRenderItem> sprites_;
    std::vector<LightRenderItem> lights_;
    RenderView view_{};
    std::uint64_t worldId_{};

  public:
    void extract(const World &world, const Renderer &renderer, float aspectRatio = 16.0f / 9.0f,
                 const RenderView *overrideView = nullptr);
    void extract_raster(const World &, const Renderer &, const RasterExtraction &,
                        const RenderView *overrideView = nullptr);
    const std::vector<StaticPageRequest> &page_requests() const noexcept { return requests_; }
    const std::vector<Entity> &detail_pages() const noexcept { return detailedPages_; }
    const std::vector<math::Vec4> &shadow_bounds() const;
    bool has_deformed_shadow_casters() const noexcept { return deformedShadows_; }
    const std::vector<std::uint32_t> &shadow_masks(const ShadowSettings &,
                                                 const TextureDesc &) const noexcept;
    const std::vector<MeshRenderItem> &meshes() const noexcept {
        return meshes_;
    }
    const std::vector<ResourceHandle> &shadow_materials() const;
    const std::vector<MeshDraw> &shadow_meshes() const;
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
    // Raster extraction can omit off-screen geometry needed by secondary rays.
    bool is_raster_only() const noexcept { return rasterOnly_; }
    // Nonzero only for the independent ray output. Covers ordered draw
    // descriptors and material handles, never mutable buffer/texture contents.
    std::uint64_t geometry_revision() const noexcept { return geometryRevision_; }
    // The prefix contains ordinary ECS draws. Static page identity, order,
    // origin, eligibility or lifetime changes invalidate the suffix separately.
    std::size_t ray_dynamic_count() const noexcept { return rayDynamicCount_; }
    std::uint64_t static_geometry_revision() const noexcept { return staticGeometryRevision_; }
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
    using GpuBatchKey = std::array<std::uint32_t, 3>;
    struct GpuBatchHash {
        std::size_t operator()(const GpuBatchKey &key) const noexcept;
    };
    std::unordered_map<GpuBatchKey, GpuBatchResources, GpuBatchHash> gpuBatches_;
    ResourceHandle lightBuffer_{};
    BufferDesc lightBufferDescription_{};
    friend class BuiltinRenderFeatures;
    // One stable view per renderer. A moving camera continues using transient masks.
    struct LightTileCache {
        math::Mat4 projection{};
        math::Vec3 eye{};
        float nearPlane{}, farPlane{};
        std::uint64_t lightRevision{}, maskRevision{};
        std::size_t count{};
        bool depthBins{}, tiled{};
        ResourceHandle resident{};
    } lightTiles_;
    ResourceHandle prepare_light_tiles(Renderer &, RenderGraph &, const RenderView &,
                                       const std::vector<GpuLightData> &);
    ResourceHandle tiledLights_{};
    std::uint64_t tiledGeneration_{};
    std::vector<ShadowCascade> shadowCascades_;
    ResourceHandle shadowFrame_{}, shadowAtlas_{};
    std::uint64_t shadowGeneration_{0};

  public:
    void build(Renderer &renderer, const RenderScene &scene, ResourceHandle colorTarget,
               const TextureDesc &colorDescription, ResourceHandle depthTarget = {},
               const TextureDesc &depthDescription = {}, const GpuDrivenSettings &gpuDriven = {},
               RenderGraph *graphOverride = nullptr, const RenderView *viewOverride = nullptr,
               bool preserveDepth = false, float materialMipBias = 0,
               ResourceHandle surfaceInfo = {}, const PbrMaterialLibrary *surfaces = nullptr);
    void build_transparent(Renderer &, RenderGraph &, const RenderScene &, const RenderView &,
                           ResourceHandle source, ResourceHandle target, ResourceHandle depth,
                           bool oit);
    void build_shadows(Renderer &renderer, const RenderScene &scene, const ShadowSettings &settings,
                       ResourceHandle shadowPipeline, ResourceHandle shadowTarget,
                       const TextureDesc &shadowDescription, RenderGraph *graphOverride = nullptr,
                       const PbrMaterialLibrary *materials = nullptr,
                       detail::ShadowAtlasCache *cache = nullptr);
    void build_depth(Renderer &renderer, RenderGraph &graph, const RenderScene &scene,
                     const RenderView &view, ResourceHandle pipeline, ResourceHandle depth,
                     const TextureDesc &description, const PbrMaterialLibrary *materials = nullptr,
                     float materialMipBias = 0.0f, ResourceHandle pairedDepth = {},
                     const TextureDesc *pairedDescription = nullptr);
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
