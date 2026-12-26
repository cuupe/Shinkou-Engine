#pragma once

#include "shinkou/mmd/Pmx.h"
#include "shinkou/anime/AnimePipeline.h"
#include "shinkou/render/StandardRenderPipeline.h"

namespace shinkou::mmd {
// One CPU-deformed vertex stream and one immutable index stream per character.
// The World must outlive release(). The pipeline owns the material resources.
class MmdMesh {
    World *world_{};
    render::BufferUpdate upload_;
    render::ResourceHandle indices_{}, alternate_{};
    std::vector<Entity> draws_;
    std::vector<render::ResourceHandle> textures_, materials_;
    struct InkVertex {
        std::uint32_t source;
        float width;
        math::Vec2 uv;
    };
    std::vector<InkVertex> ink_;
    std::vector<anime::AnimeFaceBinding> faces_;
    void pack_vertices(const std::vector<render::PbrMeshVertex> &, std::vector<std::uint8_t> &) const;

  public:
    MmdMesh() = default;
    MmdMesh(const MmdMesh &) = delete;
    MmdMesh &operator=(const MmdMesh &) = delete;
    MmdMesh(MmdMesh &&other) noexcept;

    bool create(render::Renderer &, render::StandardRenderPipeline &, World &,
                const std::filesystem::path &pmxPath, const PmxModel &model,
                const std::vector<render::PbrMeshVertex> &initialVertices, std::string &error,
                bool outline = true);
    bool update(render::Renderer &, const std::vector<render::PbrMeshVertex> &vertices,
                const anime::AnimeFacePose &face);
    // Snapshot the retained pose on the render thread. Only prepare_update
    // runs on workers and it writes exclusively to this mesh's staging data.
    enum class PoseUpdate { Invalid, Stationary, Packed };
    const render::BufferDesc *current_pose(const render::Renderer &) const;
    PoseUpdate prepare_update(const render::BufferDesc *current,
                              const std::vector<render::PbrMeshVertex> &vertices);
    bool submit_update(render::Renderer &, const anime::AnimeFacePose &, PoseUpdate);
    void set_pose(const math::Transform &, bool visible);
    void release(render::Renderer &);
};
} // namespace shinkou::mmd
