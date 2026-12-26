#pragma once
#include "DlssApiV2.h"
#include "shinkou/render/Renderer.h"
#include <array>
#include <stdexcept>
#include <variant>

namespace shinkou::render {

// Graph resources are the sole source of native handles. Camera data and scalar
// settings use the V2 structures with all pointer fields left null.
struct DlssGraphImages {
    ResourceHandle color{}, depth{}, motion{}, output{};
    ResourceHandle hudless{}, ui{};
    ResourceHandle diffuseAlbedo{}, specularAlbedo{}, normals{}, roughness{};
    ResourceHandle specularHitDistance{}, diffuseHitDistance{};
};

using DlssEffectFrame = std::variant<ngx::GenerationFrame, ngx::ReconstructionFrame>;
class DlssGraphBackend {
    static DlssGraphBackend *get(Renderer &renderer) noexcept {
        return renderer.initialized_ ? dynamic_cast<DlssGraphBackend *>(renderer.backend_.get())
                                     : nullptr;
    }

  public:
    static unsigned features(Renderer &renderer) noexcept {
        auto *api = get(renderer);
        return api ? api->dlss_features() : 0;
    }
    static bool input_size(Renderer &renderer, unsigned quality, unsigned w, unsigned h,
                           unsigned &iw, unsigned &ih) {
        auto *api = get(renderer);
        return api && api->reconstruction_size(quality, w, h, iw, ih);
    }
    static bool release(Renderer &renderer, ngx::Feature feature) {
        auto *api = get(renderer);
        return !api || api->release_dlss_effect(feature);
    }
    virtual bool release_dlss_effect(ngx::Feature) = 0;
    virtual ~DlssGraphBackend() = default;
    virtual unsigned dlss_features() const noexcept = 0;
    virtual bool reconstruction_size(unsigned quality, unsigned width, unsigned height,
                                     unsigned &inputWidth, unsigned &inputHeight) = 0;
    virtual ngx::Result record_dlss_effect(const DlssGraphImages &, DlssEffectFrame) = 0;
};

// Probe DlssGraphBackend::features(renderer) before building a pass. Each
// feature owns one view history. ResetHistory is required for camera cuts.

inline std::size_t add_dlss_effect(RenderGraph &graph, const DlssGraphImages &images,
                                   const DlssEffectFrame &parameters) {
    const bool generation = std::holds_alternative<ngx::GenerationFrame>(parameters);
    const auto &frame =
        std::visit([](const auto &p) -> const ngx::D3D12Inputs & { return p.inputs; }, parameters);
    if (!images.color || !images.depth || !images.motion || !images.output ||
        (!generation && (!images.diffuseAlbedo || !images.specularAlbedo || !images.normals)))
        throw std::invalid_argument("DLSS effect missing required inputs");
    const char *name = generation ? "dlss_generation" : "dlss_reconstruction";
    for (const auto &pass : graph.passes())
        if (pass.name == name)
            throw std::invalid_argument("only one view per DLSS effect is supported");
    std::vector<ResourceAccess> accesses;
    const auto bind = [&](ResourceHandle h, bool full, bool output = false) {
        if (!h)
            return;
        const auto *node = graph.find_resource(h);
        const auto *t = node ? std::get_if<TextureDesc>(&node->description) : nullptr;
        if (!t || t->sampleCount != 1 || t->layers != 1 || t->depth != 1 ||
            t->width != (full ? frame.outputWidth : frame.width) ||
            t->height != (full ? frame.outputHeight : frame.height) ||
            (output ? !t->storage : h.id == images.output.id))
            throw std::invalid_argument("invalid DLSS texture size, usage or alias");
        for (auto &a : accesses)
            if (a.resource.id == h.id)
                return;
        accesses.push_back({h, output ? ResourceUsage::StorageWrite : ResourceUsage::ShaderRead});
    };
    bind(images.color, generation);
    bind(images.depth, false);
    bind(images.motion, false);
    bind(images.output, true, true);
    if (generation) {
        bind(images.hudless, true);
        bind(images.ui, true);
    } else {
        bind(images.diffuseAlbedo, false);
        bind(images.specularAlbedo, false);
        bind(images.normals, false);
        bind(images.roughness, false);
        bind(images.specularHitDistance, false);
        bind(images.diffuseHitDistance, false);
    }
    return graph.add_pass(
        name, std::move(accesses),
        [images, parameters](IRenderBackend &backend, const auto &) {
            auto *api = dynamic_cast<DlssGraphBackend *>(&backend);
            auto result =
                api ? api->record_dlss_effect(images, parameters) : ngx::Result::Unsupported;
            if (result != ngx::Result::Recorded)
                throw std::runtime_error("DLSS effect unavailable or rejected, status " +
                                         std::to_string(unsigned(result)));
        },
        RenderQueue::Graphics, true, false);
}
} // namespace shinkou::render
