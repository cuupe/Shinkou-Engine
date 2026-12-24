#pragma once
#include "shinkou/render/StandardRenderPipeline.h"
namespace shinkou::locomotion {
// A periodic running surface and two distant, parallax-scrolled skylines.
class Court {
    render::ResourceHandle vertices_{}, indices_{};
    struct Part {
        Entity entity;
        math::Vec3 tangent;
        float parallax;
    };
    std::vector<Part> parts_;

  public:
    void create(render::Renderer &, render::StandardRenderPipeline &, World &);
    void follow(World &, math::Vec3);
    void release(render::Renderer &);
};
} // namespace shinkou::locomotion
