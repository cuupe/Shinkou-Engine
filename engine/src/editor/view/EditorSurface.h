#pragma once
#include "EditorDamage.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/ui/Render.h"

namespace shinkou::editor {
// The CPU canvas contains only editor chrome. Scene, game and model preview
// stay on the GPU and are sampled by the final graph pass.
class EditorSurface final {
    struct Raster;
    std::unique_ptr<Raster> raster_;
    render::ResourceHandle vertex_{}, fragment_{}, pipeline_{}, sampler_{}, texture_{};
    render::TextureUpdate pixels_;
    EditorDamage damage_;
    unsigned width_{}, height_{};
    std::uint64_t generation_{};
    std::size_t uploaded_{};
    unsigned patches_{}, idleFrames_{};

  public:
    std::size_t uploaded_bytes() const {
        return uploaded_;
    }
    unsigned patches() const {
        return patches_;
    }
    EditorSurface();
    ~EditorSurface();
    bool submit(render::Renderer &, const ui::UiRenderList &, unsigned width, unsigned height);
    void release(render::Renderer &);
};
} // namespace shinkou::editor
