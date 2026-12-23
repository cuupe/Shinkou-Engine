#pragma once

#include "shinkou/render/StandardRenderPipeline.h"

namespace shinkou::mmd {
class Stage {
    render::ResourceHandle vertices_{}, indices_{};
    std::vector<Entity> surfaces_;
    Entity key_{}, left_{}, right_{};
    std::array<Entity,4> beams_{};
    bool solo_{};

  public:
    bool create(render::Renderer &, render::StandardRenderPipeline &, World &,
                const std::array<math::Vec3,3> &platforms, bool solo);
    void light(World &, float seconds, math::Vec3 focus = {0,10,0},
               float keyStrength = 1.f, float neonStrength = 1.f);
    void set_pose(World &, const math::Transform &, bool visible);
    void release(render::Renderer &);
};
} // namespace shinkou::mmd
