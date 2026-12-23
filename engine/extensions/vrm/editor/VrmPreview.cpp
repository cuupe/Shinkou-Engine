#include "VrmPreview.h"
#include "shinkou/editor/EditorGltfPreview.h"
#include "shinkou/vrm/Humanoid.h"
namespace shinkou::vrm {
namespace {
editor::GltfPreviewProfile profile(std::string_view suffix) noexcept {
    if (suffix == ".vrm")
        return {true, true, true, read_humanoid};
    if (suffix == ".vrma")
        return {true, false, false, read_humanoid};
    // VRM metadata may also be embedded in regular glTF files.
    return {false, false, false, read_humanoid};
}
} // namespace
bool install_preview() noexcept {
    return editor::install_gltf_preview_resolver(profile);
}
} // namespace shinkou::vrm
