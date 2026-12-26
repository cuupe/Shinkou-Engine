#pragma once
#include "shinkou/render/BuiltinShaders.h"
#include "shinkou/render/RenderFeatureGraphBuilder.h"
#include "shinkou/render/Renderer.h"
#include <array>
#include <memory>
#include <string_view>

namespace shinkou::render {

struct FilmSettings {
    float focusDistance{8}, focusHalfRange{.5f}, maxBlurPixels{}, aperture{1};
    unsigned samples{12};
    float vignette{}, chromaticAberrationPixels{};
    ResourceHandle gradingLut{};
    float gradingStrength{}, lutDomain{1};
    // Use a separate near/far gather before applying the camera response.
    bool layeredDof{};
    bool enabled() const noexcept {
        return maxBlurPixels!=0 || vignette!=0 || chromaticAberrationPixels!=0 || gradingStrength!=0;
    }
    bool valid() const noexcept;
};

// Renderer-owned native programs for the standard image-processing stages.
// Scene geometry and clustered culling retain their explicit stage executors.
class BuiltinRenderFeatures {
    std::vector<ResourceHandle> owned_;
    std::array<ResourceHandle, 8> pipelines_{};
    std::array<ResourceHandle, 6> expandedPipelines_{};
    std::array<ResourceHandle, 2> histogramPipelines_{};
    // Executors can outlive install(). Share immutable layouts across all
    // stages instead of copying the program library into every callback.
    struct ProgramLayouts {
        std::array<PipelineDesc, 8> base{};
        std::array<PipelineDesc, 6> expanded{};
        std::array<PipelineDesc, 2> histogram{}, aa{};
        std::array<TextureDesc, 2> lookup{};
    };
    std::shared_ptr<const ProgramLayouts> layouts_;
    ResourceHandle sampler_{}, black_{}, white_{}, motionPack_{};
    PipelineDesc motionPackDesc_{};
    std::array<PipelineDesc, 2> rayCompositeDesc_{};
    std::array<ResourceHandle, 2> rayComposite_{};
    ResourceHandle fogIntegral_{}, fogResolve_{};
    ResourceHandle copy_{}, resolveOit_{}, film_{};
    struct ScreenPrograms {
        ResourceHandle reduce{}, trace{}, velocity{}, neighbor{}, blur{}, split{}, gather{}, merge{};
    } screen_;
    bool install_layered_dof(Renderer &, RenderFeatureGraphDesc &, const FilmSettings &);
    bool image_program(Renderer &, ResourceHandle &, const char *, const char *format = "rgba16f",
                       bool dual = false);
    SamplerDesc samplerDescription_{};
    TextureDesc blackDescription_{}, whiteDescription_{};
    AntiAliasingSettings aa_{};
    std::array<ResourceHandle, 2> aaPipelines_{}, lookup_{};
    std::string error_;

  public:
    bool initialize(Renderer &renderer, std::string presentationFormat = "rgba8",
                    DisplayEncoding encoding = DisplayEncoding::SDR,
                    AntiAliasingSettings aa = {});
    void release(Renderer &renderer);
    bool install(RenderFeatureGraphDesc &description) const;
    bool install_screen(Renderer &, RenderFeatureGraphDesc &, bool tileMotion);
    bool install_film(Renderer &, RenderFeatureGraphDesc &, const FilmSettings &);
    bool prepare_transparency(Renderer &, bool oit);
    void composite(Renderer &, RenderGraph &, ResourceHandle source, ResourceHandle target,
                   ResourceHandle accumulated = {}, bool clear = false) const;
    bool install_fog(Renderer &, RenderFeatureGraphDesc &, const ForwardRenderer &,
                     std::size_t lightCount, bool halfResolution = true);
    bool install_ray_lighting(Renderer &, RenderFeatureGraphDesc &, TextureDesc lighting,
                              bool spatialFilter = false, std::shared_ptr<class DxrLighting> transfer = {});
    ResourceHandle pack_motion(RenderGraph &graph, ResourceHandle motion, std::uint32_t width,
                               std::uint32_t height) const;
    const std::string &last_error() const noexcept {
        return error_;
    }
};

// Persistent ping-pong history. Advance only after a successful submission.
// Resize and invalidate reset feedback, so no uninitialized history is read.
class TemporalRenderHistory {
    std::array<ResourceHandle, 2> textures_{};
    TextureDesc description_{};
    std::uint32_t readIndex_{0};
    bool valid_{false};

  public:
    bool resize(Renderer &renderer, std::uint32_t width, std::uint32_t height);
    void release(Renderer &renderer);
    void invalidate() noexcept {
        valid_ = false;
    }
    void advance() noexcept {
        if (textures_[0] && textures_[1]) {
            readIndex_ ^= 1;
            valid_ = true;
        }
    }
    bool valid() const noexcept {
        return valid_;
    }
    ResourceHandle input() const noexcept {
        return textures_[readIndex_];
    }
    ResourceHandle output() const noexcept {
        return textures_[readIndex_ ^ 1];
    }
    const TextureDesc &description() const noexcept {
        return description_;
    }
    void configure(PostProcessStageDesc &stage,
                   PostProcessStageKind kind = PostProcessStageKind::TAA) const;
};
} // namespace shinkou::render
