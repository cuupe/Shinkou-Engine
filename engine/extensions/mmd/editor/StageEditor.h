#pragma once
#include <filesystem>
namespace shinkou {
class World;
namespace editor {
class EditorLayer;
}
namespace mmd {
bool install_stage_editor(World &, editor::EditorLayer &, std::filesystem::path assets,
                          std::filesystem::path soloMotion);
}
} // namespace shinkou
