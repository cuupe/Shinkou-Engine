#pragma once
#include "shinkou/render/Renderer.h"
#include "shinkou/ui/Render.h"
#include <array>

namespace shinkou::editor {
// The CPU canvas contains only editor chrome. Scene, game and model preview
// stay on the GPU and are sampled by the final graph pass.
class EditorSurface final {
    struct Raster;
    std::unique_ptr<Raster> raster_;
    render::ResourceHandle vertex_{}, fragment_{}, pipeline_{}, sampler_{}, texture_{};
    render::TextureUpdate pixels_;
    std::uint64_t painted_{};

  public:
    EditorSurface();
    ~EditorSurface();
    bool submit(render::Renderer &, const ui::UiRenderList &, unsigned width, unsigned height);
    void release(render::Renderer &);
};
} // namespace shinkou::editor
