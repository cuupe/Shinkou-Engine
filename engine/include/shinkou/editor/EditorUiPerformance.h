#pragma once
#include <cstddef>
#include <cstdint>
namespace shinkou::editor {
struct EditorUiPerformance {
    std::size_t hierarchyRows{0};
    std::size_t hierarchySubmitted{0};
    std::uint64_t hierarchyRebuilds{0};
    std::size_t qaRegions{0};
    bool qaEnabled{false};
    std::size_t sceneCandidates{0};
    std::size_t uploadBytes{0};
    unsigned uploadRegions{0};
};
} // namespace shinkou::editor
