#pragma once

#include "shinkou/render/StandardRenderPipeline.h"

namespace shinkou::anime {
// Numeric values are private to AnimeForward.hlsl.
enum class SurfaceShading : std::uint8_t { Cloth = 1, Skin, Face, Hair, Feature, Metal, Ink };
// Fixed small rigs can avoid the extra shader registers for tiled lookup.
enum class LightSelection : std::uint8_t { Automatic, Linear };

// Select this program explicitly for each stylized draw. Other draws in the
// same opaque pass can use ordinary PBR or another forward program.
render::ForwardMaterialProgram forward_program(SurfaceShading, LightSelection = LightSelection::Automatic);
render::ResourceHandle create_material(render::Renderer &, render::StandardRenderPipeline &,
                                       render::PbrMaterialDesc, SurfaceShading,
                                       LightSelection = LightSelection::Automatic);

// Optional head-space control for SurfaceShading::Face materials. The eye
// separation sets the scale. The rest face looks along -Z with Y up.
struct AnimeFacePose {
    math::Vec3 eyeCenter{};
    float eyeSpacing{};
    math::Quat rotation{};
};

// A material is unique to a character. Bind again after replacing a material.
// Reuses the same staging bytes on every pose update.
class AnimeFaceBinding {
    render::BufferUpdate update_;

  public:
    bool bind(const render::Renderer &, render::ResourceHandle material);
    bool update(render::Renderer &, const AnimeFacePose &);
};
} // namespace shinkou::anime
