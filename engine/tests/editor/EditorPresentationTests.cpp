#include "../../src/editor/view/EditorProfiler.h"
#include "shinkou/World.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/components/GameUiComponents.h"
#include "shinkou/components/MotionComponents.h"
#include "shinkou/editor/EditorLayer.h"
#include "shinkou/input/InputSystem.h"
#if defined(SHINKOU_TEST_GAME_DEBUG)
#include <imgui.h>
#endif
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <iostream>
#include <stdexcept>
using namespace shinkou;
using namespace shinkou::editor;
namespace {
void require(bool b, const char *text) {
    if (!b)
        throw std::runtime_error(text);
}
class Input final : public input::IInputBackend {
  public:
    std::vector<input::InputEvent> queue, events_;
    input::MouseState mouse;
    std::vector<input::GamepadState> pads;
    bool initialize() override {
        return true;
    }
    void poll() override {
        events_ = std::move(queue);
        queue.clear();
    }
    float control_value(std::string_view) const override {
        return 0;
    }
    const input::MouseState &mouse_state() const override {
        return mouse;
    }
    const std::vector<input::GamepadState> &gamepads() const override {
        return pads;
    }
    const std::vector<input::InputEvent> &events() const override {
        return events_;
    }
};
} // namespace
int main() {
    try {
        const auto project =
            std::filesystem::temp_directory_path() /
            ("shinkou-editor-view-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(project / "assets");
        std::ofstream(project / "assets/clip.txt") << "asset drop fixture";
        World world;
        const auto root = world.create_object("Selected object").id();
        render::Renderer renderer;
        require(renderer.initialize(), "Null renderer failed");
        EditorLayer editor;
        editor.set_project_root(project.generic_string());
        editor.set_layout_path((project / "Saved/layout.json").generic_string());
        editor.set_ui_qa_enabled(true);
        editor.set_display_size(1600, 1000, 1);
        require(editor.initialize(true), "editor presenter failed");
#if defined(SHINKOU_TEST_GAME_DEBUG)
        require(ImGui::GetCurrentContext() == nullptr, "editor created an ImGui context");
#endif
        editor.select_object(root, world);
        auto backend = std::make_unique<Input>();
        auto *source = backend.get();
        input::InputSystem input(std::move(backend));
        require(input.initialize(), "input failed");
        FrameIndex frame = 0;
        auto tick = [&] {
            input.poll();
            editor.process_input(input, world);
            editor.prepare_frame(renderer, world);
            editor.draw(renderer, world, 1.f / 60, frame++);
        };
        auto click = [&](const std::string &id) {
            const auto &regions = editor.ui_interaction_regions();
            auto found = regions.find(id);
            require(found != regions.end(), ("missing region " + id).c_str());
            const auto r = found->second;
            input::InputEvent event;
            event.type = input::InputEventType::MouseButtonDown;
            event.control = "mouse:left";
            const auto scale = editor.ui_dpi_scale();
            event.position = {(r.x + r.width / 2) * scale, (r.y + r.height / 2) * scale};
            source->queue.push_back(event);
            tick();
            event.type = input::InputEventType::MouseButtonUp;
            source->queue.push_back(event);
            tick();
            tick();
        };
        for (int i = 0; i < 4; ++i)
            tick();
        require(editor.ui_command_count() > 0, "actual editor draw data was not generated");
        const auto x = editor.ui_interaction_regions().at("transform:position:X");
        const auto y = editor.ui_interaction_regions().at("transform:position:Y");
        const auto z = editor.ui_interaction_regions().at("transform:position:Z");
        require(x.x + x.width <= y.x && y.x + y.width <= z.x, "XYZ fields overlap");
        require(!renderer.imgui_ready() && editor.ui_labeled_control_count() > 0,
                "editor should paint its own text");
        auto &hud = world.create_object("Game HUD", ObjectStorage::Ecs);
        auto *rect = hud.add_component<components::GameUiRectTransform>();
        rect->anchorMin = rect->anchorMax = rect->pivot = {.5f, .5f};
        auto *button = hud.add_component<components::GameUiButton>();
        click("tab:game");
        require(editor.ui_interaction_regions().count("game.surface") &&
                    !editor.ui_interaction_regions().count("viewport.surface"),
                "game tab did not replace the scene view");
        click("game.surface");
        require(button->consume_click() && !button->consume_click(),
                "game surface should route one click to the HUD button");
        button->set_enabled(false);
        tick();
        click("game.surface");
        require(!button->consume_click(), "disabled HUD received input");
        click("tab:viewport");
        hud.destroy();
        click("transform:position:X");
        input::InputEvent change;
        change.type = input::InputEventType::TextInput;
        change.text = "2.5";
        source->queue.push_back(change);
        change.type = input::InputEventType::KeyDown;
        change.control = "key:Enter";
        source->queue.push_back(change);
        tick();
        auto position = [&]() {
            return world.find_object(root)
                ->get_component<components::TransformComponent>()
                ->local.position.x;
        };
        require(position() == 2.5f, "axis edit was not applied");
        click("toolbar.undo");
        require(position() == 0, "axis edit did not undo");
        click("toolbar.redo");
        require(position() == 2.5f, "axis edit did not redo");
        // Exercise real Inspector hit targets, including the popup overlay.
        auto &owner = *world.find_object(root);
        auto &target = owner.create_child("Aim target");
        auto *aim = owner.add_component<components::LookAtConstraintComponent>();
        const auto aimId = std::to_string(aim->id());
        tick();
        require(!editor.ui_interaction_regions().count(
                    "component.remove:" + std::to_string(owner.transform_component()->id())),
                "required transform has a remove control");
        click("field:" + aimId + ":mode");
        click("choice.option:1");
        require(aim->mode == components::LookAtConstraintComponent::Mode::PlanarXY,
                "enum popup did not commit a typed choice");
        std::size_t targetIndex = 0, index = 0;
        world.each_game_object([&](const GameObject &object) {
            ++index;
            if (&object == &target)
                targetIndex = index;
        });
        click("field:" + aimId + ":target");
        click("choice.option:" + std::to_string(targetIndex));
        require(aim->target.id == target.id(), "reference popup selected the wrong target");
        click("component.remove:" + aimId);
        require(!owner.has_component<components::LookAtConstraintComponent>(),
                "component removal control missed its instance");
        auto *animator = owner.add_component<components::AnimatorComponent>();
        const auto assetField = "field:" + std::to_string(animator->id()) + ":asset";
        tick();
        for (int attempt = 0; attempt < 100 &&
             !editor.ui_interaction_regions().count("asset:assets/clip.txt"); ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            tick();
        }
        const auto point = [&](const std::string &key) {
            const auto &regions = editor.ui_interaction_regions();
            require(regions.count(key) != 0, ("missing region " + key).c_str());
            const auto r = regions.at(key);
            return math::Vec2{r.x + r.width * .5f, r.y + r.height * .5f} * editor.ui_dpi_scale();
        };
        input::InputEvent drop;
        drop.control = "mouse:left";
        drop.position = point("asset:assets/clip.txt");
        drop.type = input::InputEventType::MouseButtonDown;
        source->queue.push_back(drop);
        tick();
        drop.position = point(assetField);
        drop.type = input::InputEventType::MouseMove;
        source->queue.push_back(drop);
        tick();
        drop.type = input::InputEventType::MouseButtonUp;
        source->queue.push_back(drop);
        tick();
        require(animator->asset == "assets/clip.txt", "asset drag did not reach the URI field");
        click("toolbar.play");
        require(editor.consume_simulation_step(),
                "play button did not dispatch the controller command");
        require(!editor.can_execute_action("simulation.step",world), "advance enabled while running");
        click("toolbar.pause");
        require(editor.can_execute_action("simulation.step",world), "advance disabled when paused");
        require(!editor.consume_simulation_step(),
                "pause button did not dispatch the controller command");
        click("toolbar.play");
        require(!editor.can_execute_action("simulation.step",world) && !editor.can_execute_action("simulation.pause",world), "inactive simulation accepted controls");
        click("assets.filter");
        input::InputEvent text;
        text.type = input::InputEventType::TextInput;
        text.text = "NEEDLE";
        source->queue.push_back(text);
        tick();
        require(editor.asset_browser().filter == "NEEDLE",
                "editor input did not update shared browser state");
        require(!editor.ui_interaction_regions().count("toolbar.step") &&
                    !editor.ui_interaction_regions().count("toolbar.settings") &&
                    !editor.ui_interaction_regions().count("toolbar.profiler"),
                "specialist controls leaked onto the scene toolbar");
        const auto originalView = editor.ui_interaction_regions().at("viewport.surface");
        editor.execute_command(EditorCommand::ProjectSettings, {}, world);
        tick();
        const auto withTool = editor.ui_interaction_regions().at("viewport.surface");
        require(originalView.width == withTool.width && originalView.height == withTool.height &&
                    !editor.ui_interaction_regions().count("tab:settings"),
                "settings displaced scene");

        click("settings.shortcuts");
        auto keyPress = [&](const std::string &key) {
            input::InputEvent ev;
            ev.type = input::InputEventType::KeyDown;
            ev.control = "key:" + key;
            source->queue.push_back(ev);
            ev.type = input::InputEventType::KeyUp;
            source->queue.push_back(ev);
            tick();
        };
        click("settings.binding:scene.new");
        keyPress("F5");
        require(editor.binding_label("scene.new") == "Ctrl+N" &&
                    editor.binding_label("simulation.play") == "F5" &&
                    !editor.consume_simulation_step(),
                "conflicting shortcut replaced a binding or triggered playback");
        keyPress("Escape");
        keyPress("F9");
        require(editor.binding_label("scene.new") == "Ctrl+N", "Escape did not cancel recording");
        click("settings.binding:scene.new");
        keyPress("F9");
        require(editor.binding_label("scene.new") == "F9", "shortcut capture failed");
        click("settings.save");
        click("settings.unbind:scene.new");
        require(editor.binding_label("scene.new").empty(), "shortcut clear failed");
        require(editor.reload_preferences() && editor.binding_label("scene.new") == "F9",
                "shortcut did not persist");
        click("settings.appearance");
        click("appearance.accent:1");
        const auto chosen = editor.editor_style().themeOverride.colors.at("accent");
        click("appearance.zoom:125");
        require(editor.ui_dpi_scale() == 1.25f, "live UI zoom did not take effect");
        click("appearance.zoom:100");
        click("settings.save");
        click("appearance.reset");
        require(editor.editor_style().themeOverride.colors.count("accent") == 0,
                "reset retained accent");
        require(editor.load_layout() &&
                    editor.editor_style().themeOverride.colors.at("accent") == chosen,
                "accent did not survive workspace reload");
        tick();
        click("settings.close");
        require(!editor.panel_visible("settings"), "closing preferences failed");
        editor.set_panel_visible("profiler", true);
        tick();
        require(editor.ui_interaction_regions().count("profiler.hold") != 0 &&
                    editor.ui_interaction_regions().at("viewport.surface").width ==
                        originalView.width,
                "profiler is missing or changed scene geometry");
        editor.set_panel_visible("profiler", false);
        tick();
        EditorProfiler recorder;
        std::vector<render::RenderPassTiming> passes{{"Scene", 3000000, 1000000, 3}};
        for (unsigned i = 1; i <= 300; ++i)
            recorder.push(i, float(i), 12, 2, passes, i, i+1);
        require(recorder.count == 240 && recorder.at(0).frame == 61 &&
                    recorder.percentile(95) == 288,
                "profiler ring or percentile incorrect");
        recorder.mark_displayed();
        recorder.push(301, 1, 0, 0, passes);
        recorder.select_displayed(2.f/239);
        passes.clear();
        recorder.push(302, 1, 0, 0, passes);
        const auto &chosenFrame = recorder.at(recorder.selection);
        require(recorder.held && chosenFrame.frame == 63 && chosenFrame.cpuMs == 3 &&
                    chosenFrame.gpuMs == 1 && chosenFrame.passes.size() == 1 &&
                    chosenFrame.hierarchySubmitted==63 && chosenFrame.hierarchyRows==64,
                "paused sample not retained");
        recorder.move(-10);
        require(recorder.selection == 0, "selection underflow");
        recorder.toggle();
        recorder.push(302, 4, 0, 0, passes);
        require(recorder.at(recorder.selection).frame == 302 &&
                    recorder.at(recorder.selection).gpuMs == 0,
                "profiler resume reused old GPU measurements");
        click("tab:assets");
        int customDraws = 0;
        require(
            editor.register_panel({"custom", "Custom", true,
                                   [&](EditorPanelContext &context) {
                                       require(&context.world == &world, "custom context wrong");
                                       require(context.canvas && context.bounds.width > 0,
                                               "custom panel has no native paint surface");
                                       context.canvas->text(context.bounds, "Custom", {1, 1, 1, 1});
                                       ++customDraws;
                                   }}),
            "custom panel registration failed");
        tick();
        tick();
        require(customDraws > 0, "registered panel did not use the shared presenter");
        for (float dpi : {1.25f, 1.5f, 2.f}) {
            editor.set_display_size(2000, 1300, dpi);
            tick();
            tick();
            const auto r = editor.ui_interaction_regions().at("assets.filter");
            require(r.width > 0 && r.height > 0, "DPI change lost input region");
            click("toolbar.play");
            require(editor.consume_simulation_step(), "DPI scaled hit test missed play");
            click("toolbar.play");
        }
        editor.shutdown(&renderer);
        require(!std::filesystem::exists(project / "Saved/layout.json.imgui.ini"),
                "editor persisted foreign GUI state");
        std::filesystem::remove_all(project);
        std::cout
            << "Actual editor controls, XYZ layout, shared state, custom panels and DPI passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
