#pragma once
#include "shinkou/World.h"
#include "shinkou/ui/Render.h"
#include <algorithm>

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
struct GameUiState {
    bool debug{}, collapsed{true};
};
inline GameUiState render_game_ui(const World &world, const std::vector<ObjectId> &owners,
                                  ui::UiRenderList &list, ui::Rect box) {
    GameUiState state;
    for (auto id : owners) {
        const auto *o = world.find_object(id);
        if (!o || !o->active_in_hierarchy())
            continue;
        if (auto *t = o->get_component<GameUiText>(); t && t->enabled()) {
            ui::Rect bounds{box.x + t->x, box.y + t->y, std::max(0.f, box.width - t->x),
                            t->size * 1.6f};
            list.text(bounds, t->text, {1, 1, 1, 1}, t->size);
        }
        if (auto *m = o->get_component<GameUiMeter>(); m && m->enabled()) {
            ui::Rect bounds{box.x + m->x, box.y + m->y, m->width, m->height};
            list.rect(bounds, {.04f, .06f, .1f, .9f}, 2);
            bounds.width *= m->value;
            if (bounds.width > 0)
                list.rect(bounds, {.17f, .8f, .79f, 1}, 2);
        }
        if (auto *g = o->get_component<ImGuiDebugComponent>(); g && g->enabled() && !state.debug)
            state = {true, g->startCollapsed};
    }
    return state;
}
} // namespace shinkou::components
