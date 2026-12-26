#pragma once
#include "shinkou/components/GameUiComponents.h"

namespace shinkou::components {
// These document components contain no backend handles or callbacks. The game
// provides the debug renderer. Disabling its component leaves the HUD intact.
class GameUiText final : public Component {
  public:
    std::string text{"HUD"};
    float x{16}, y{16}, size{16};
    std::string_view type_name() const noexcept override {
        return "GameUI.Text";
    }
    void define_properties(PropertyBuilder &p) override {
        p.add("text", &text);
        p.add("x", &x, PropertyFlags::Serialized, 0, 8192, 1);
        p.add("y", &y, PropertyFlags::Serialized, 0, 8192, 1);
        p.add("size", &size, PropertyFlags::Serialized, 8, 96, 1);
    }
};
class GameUiMeter final : public Component {
  public:
    float value{.65f}, x{16}, y{46}, width{180}, height{10};
    std::string_view type_name() const noexcept override {
        return "GameUI.Meter";
    }
    void define_properties(PropertyBuilder &p) override {
        p.add("value", &value, PropertyFlags::Serialized, 0, 1, .01);
        p.add("x", &x, PropertyFlags::Serialized, 0, 8192, 1);
        p.add("y", &y, PropertyFlags::Serialized, 0, 8192, 1);
        p.add("width", &width, PropertyFlags::Serialized, 1, 4096, 1);
        p.add("height", &height, PropertyFlags::Serialized, 1, 256, 1);
    }
};
class ImGuiDebugComponent final : public Component {
  public:
    bool startCollapsed{true};
    std::string_view type_name() const noexcept override {
        return "GameUI.ImGui";
    }
    void define_properties(PropertyBuilder &p) override {
        p.add("startCollapsed", &startCollapsed);
    }
};
inline void register_game_ui(World &world) {
    world.register_component_type<GameUiText>("GameUI.Text");
    world.register_component_type<GameUiMeter>("GameUI.Meter");
    world.register_component_type<ImGuiDebugComponent>("GameUI.ImGui");
}
// Compatibility entry point for draw-only loops. Interactive hosts should
// retain their own GameUiRuntime so each viewport has independent capture.
inline GameUiState render_game_ui(const World &world, const std::vector<ObjectId> &owners,
                                  ui::UiRenderList &list, ui::Rect box) {
    static thread_local GameUiRuntime runtime;
    return runtime.render(world, owners, list, box);
}
} // namespace shinkou::components
