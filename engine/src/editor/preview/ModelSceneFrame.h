#pragma once

#include "shinkou/Math.h"
#include <array>

namespace shinkou::editor {

// Shared constant-buffer layout for model thumbnails and the editor scene.
struct ModelSceneFrame {
    math::Mat4 viewProjection{math::Mat4::Identity()};
    std::array<float, 4> cameraPositionAndFlags{};
};
static_assert(sizeof(ModelSceneFrame) == 20 * sizeof(float));

} // namespace shinkou::editor
