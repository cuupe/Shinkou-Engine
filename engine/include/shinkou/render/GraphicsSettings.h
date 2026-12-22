#pragma once
#include "shinkou/render/StandardRenderPipeline.h"
#include <string_view>

namespace shinkou::render {
struct GraphicsSettings {
    StandardRenderPipelineDesc pipeline{};
    bool vsync{true};
    bool hdr{false};
    AdapterFilter adapter{};
    bool enableRayTracing{false};
    unsigned frameLimit{60};

    bool requests_dlss() const noexcept {
        return pipeline.antiAliasing.mode == AntiAliasing::DLAA ||
               pipeline.antiAliasing.mode == AntiAliasing::DLSS ||
               (pipeline.antiAliasing.mode == AntiAliasing::Default &&
                pipeline.dlss >= DlssMode::Quality && pipeline.dlss <= DlssMode::DLAA);
    }
};

// Load a complete profile. An invalid document leaves the destination unchanged.
bool parse_graphics_settings(std::string_view json, GraphicsSettings &settings, std::string &error);
} // namespace shinkou::render
