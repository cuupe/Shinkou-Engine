#pragma once

#include "shinkou/editor/EditorModelPreview.h"

namespace shinkou::data {
class Value;
}
namespace shinkou::editor {
// Install the host's resolver once before starting preview workers. It and all
// callbacks must be process-lifetime functions, safe for concurrent reads.
struct GltfPreviewProfile {
    bool binaryContainer{}, neutralMaterial{}, skipUnanimatedZeroMorphs{};
    bool (*readHumanoid)(const data::Value &, std::size_t,
                         std::vector<std::pair<std::string, std::size_t>> &, std::string &){};
};
using GltfPreviewResolver = GltfPreviewProfile (*)(std::string_view lowerSuffix) noexcept;
bool install_gltf_preview_resolver(GltfPreviewResolver) noexcept;
GltfPreviewProfile gltf_preview_profile(std::string_view lowerSuffix) noexcept;

// Bounded glTF 2.0 provider seam. The current implementation accepts JSON
// glTF with project-contained buffers and GLB with one embedded BIN chunk. It
// publishes the same immutable mesh snapshot as OBJ and bounded image
// artifacts, so the preview scene and retained UI do not care which container
// supplied the geometry.
EditorModelPreviewResult load_editor_gltf_preview(const FileSystemService &files,
                                                  std::string_view relativePath,
                                                  std::uint64_t generation,
                                                  std::uint64_t sourceStamp,
                                                  const std::atomic_bool *cancel = nullptr);

} // namespace shinkou::editor
