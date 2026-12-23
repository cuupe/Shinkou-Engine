#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace shinkou::editor {

// A worker publishes an immutable snapshot. The generation and source stamp
// let the editor discard stale completions after selection or file changes.
template <class Snapshot> struct EditorPreviewResult {
    std::uint64_t generation{0};
    std::uint64_t sourceStamp{0};
    std::string path;
    std::shared_ptr<const Snapshot> snapshot{};
    std::string error;
};

} // namespace shinkou::editor
