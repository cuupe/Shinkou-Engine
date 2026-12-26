#pragma once

#include "shinkou/animation/Skinning.h"
#include "shinkou/render/RenderScene.h"
#include <memory>

namespace shinkou::render {

enum class SkinningMode { Automatic, Cpu, Compute };

// One instance per view. The source vertex buffer and binding are immutable assets.
// Only the binding is shared with the caller. Pose references are never retained.
class SkinningRenderer {
    friend class RenderScene;
    friend class StandardRenderPipeline;
    struct JointBox {
        math::Aabb box{};
        bool used{};
    };
    struct SharedStream {
        ResourceHandle handle{};
        std::size_t references{};
        // One rest-space box per influencing joint, plus the unweighted points.
        std::vector<JointBox> bounds;
    };
    struct Instance {
        std::shared_ptr<const animation::SkinBinding> binding;
        SharedStream *stream{};
        math::Vec3 center{};
        float radius{};
        ResourceHandle source{}, packed{}, paletteBuffer{}, outputs[2]{};
        std::vector<animation::SkinMatrix> palette, scratch;
        std::vector<std::uint8_t> uploadBytes;
        std::uint64_t generation{};
        unsigned committed{};
        bool hasPose{}, dirty{}, valid{}, pending{};
    };
    std::unordered_map<Entity, Instance, EntityHash> instances_;
    std::unordered_map<std::uint32_t,
                       std::unordered_map<const animation::SkinBinding *, SharedStream>>
        streams_;
    ResourceHandle shader_{}, pipeline_{};
    bool requireCpuVertices_{}, pending_{};
    std::uint64_t worldId_{};
    std::string error_;

    bool fail(std::string message);
    bool ensure_compute(Renderer &);
    bool update_palette(Instance &, const animation::Pose &);
    static void build_bounds(SharedStream &, const BufferDesc &, const animation::SkinBinding &);
    static void update_bounds(Instance &);
    void destroy(Renderer &, Instance &);
    void resolve(MeshRenderItem &, std::uint64_t generation) const;
    bool record(Renderer &, Instance &, ResourceHandle output);

  public:
    SkinningRenderer() = default;
    SkinningRenderer(const SkinningRenderer &) = delete;
    SkinningRenderer &operator=(const SkinningRenderer &) = delete;

    // An optional first pose is validated before retiring a live streamed mesh.
    bool bind(Renderer &, Entity mesh, ResourceHandle source,
              std::shared_ptr<const animation::SkinBinding>, SkinningMode = SkinningMode::Automatic,
              const animation::Pose *initialPose = nullptr);
    bool set_pose(Entity mesh, const animation::Pose &);
    bool unbind(Renderer &, Entity mesh);
    bool uses_compute(Entity mesh) const noexcept;
    // For custom graphs. StandardRenderPipeline::build_world handles this automatically.
    bool extract(Renderer &, const World &, RenderScene &, float aspectRatio,
                 const RenderView *overrideView = nullptr, bool includeOffscreen = true,
                 const RasterExtraction *raster = nullptr);
    void complete_frame(bool submitted);
    void release(Renderer &);
    const std::string &last_error() const noexcept {
        return error_;
    }
};
} // namespace shinkou::render
