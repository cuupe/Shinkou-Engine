#pragma once

#include "shinkou/render/RenderGraph.h"
#include "shinkou/render/RenderScene.h"
#include <functional>

namespace shinkou::render {
using PreviousObjectTransforms = std::unordered_map<Entity, math::Mat4, EntityHash>;

// Rigid and deformed mesh motion in normalized top-left UV coordinates.
// Previous vertex streams belong to the scene's deformation resources.
// History is supplied by the caller and committed only after frame success.
class MotionVectorRenderer {
    friend class StandardRenderPipeline;
    using PreviousTransform = std::function<const math::Mat4 *(const MeshRenderItem &)>;
    bool record_with_lookup(Renderer &, RenderGraph &, const RenderScene &, const RenderView &,
                            const math::Mat4 &, const PreviousTransform &, bool historyValid,
                            ResourceHandle target, ResourceHandle depth);
    ResourceHandle vertex_{}, fragment_{}, pipeline_{};
    ResourceHandle skinnedVertex_{}, skinnedPipeline_{};
    ResourceHandle instancedVertex_{}, instancedPipeline_{};
    ResourceHandle translationVertex_{}, translationPipeline_{};
    ResourceHandle backgroundVertex_{}, backgroundFragment_{}, backgroundPipeline_{}, sampler_{};
    std::string error_;
    bool ensure_skinned_pipeline(Renderer &renderer);
    bool ensure_instanced_pipeline(Renderer &renderer, bool translation);

  public:
    bool initialize(Renderer &renderer);
    bool record(Renderer &renderer, RenderGraph &graph, const RenderScene &scene,
                const RenderView &currentView, const math::Mat4 &previousViewProjection,
                const PreviousObjectTransforms &previousObjects, bool historyValid,
                ResourceHandle target, ResourceHandle depth);
    void release(Renderer &renderer);
    const std::string &last_error() const noexcept {
        return error_;
    }
};
} // namespace shinkou::render
