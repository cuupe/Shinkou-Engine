#include "shinkou/components/GameUi.h"
#include "shinkou/editor/EditorDocument.h"
#include "shinkou/input/InputSystem.h"
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;
using Event = input::InputEventType;
using Draw = ui::DrawCommandType;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

input::InputEvent event(Event type, float x, float y, float dpi = 1) {
    input::InputEvent ev;
    ev.type = type;
    ev.control = "mouse:left";
    ev.position = {x * dpi, y * dpi};
    return ev;
}

void interaction(ObjectStorage storage) {
    World world;
    auto &parent = world.create_object("buttons", storage);
    const auto other = storage == ObjectStorage::Ecs ? ObjectStorage::Regular : ObjectStorage::Ecs;
    auto &first = parent.create_child("first", other);
    auto &second = parent.create_child("second", storage);
    auto *group = parent.add_component<GameUiLayoutGroup>();
    auto *back = parent.add_component<GameUiPanel>();
    auto *a = first.add_component<GameUiButton>();
    auto *b = second.add_component<GameUiButton>();
    CHECK(group && back && a && b && has_game_ui(parent) && is_game_ui_type("GameUI.Panel"));
    group->padding = {10, 5, 10, 5};
    group->cellSize = {80, 24};
    group->gap = {4, 4};
    GameUiRuntime runtime;
    ui::UiRenderList list;
    constexpr ui::Rect viewport{20, 10, 200, 120};
    auto render = [&] {
        list.clear();
        runtime.render(world, list, viewport);
    };
    render();
    CHECK(runtime.visible_count() == 3 && list.size() == 5);
    CHECK(runtime.bounds(first.id()).x == 30 && runtime.bounds(first.id()).y == 15 &&
          runtime.bounds(first.id()).width == 180 && runtime.bounds(second.id()).y == 43);
    CHECK(!runtime.process_input(world, event(Event::MouseButtonDown, 31, 41)));
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 31, 44, 1.25f), 1.25f));
    CHECK(runtime.captures_pointer());
    render();
    CHECK(list.commands()[3].color.r == b->pressed.r);
    CHECK(runtime.process_input(world, event(Event::MouseButtonUp, 31, 44, 1.25f), 1.25f));
    CHECK(b->consume_click() && !b->consume_click() && !a->consume_click());
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 31, 16)));
    CHECK(runtime.process_input(world, event(Event::MouseButtonUp, 31, 44)));
    CHECK(!a->consume_click() && !b->consume_click());
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 31, 16)));
    runtime.process_input(world, event(Event::FocusLost, 0, 0));
    CHECK(!runtime.captures_pointer() && !runtime.process_input(world, event(Event::MouseButtonUp, 31, 16)));
    CHECK(!a->consume_click());
    group->mode = GameUiLayoutGroup::Mode::Row;
    render();
    CHECK(runtime.bounds(first.id()).height == 110 && runtime.bounds(second.id()).x == 114);
    first.set_active(false);
    render();
    CHECK(runtime.visible_count() == 2 && runtime.bounds(second.id()).x == 30);
    first.set_active(true);
    group->mode = GameUiLayoutGroup::Mode::Grid;
    group->columns = 1;
    group->scroll.y = 10;
    render();
    CHECK(runtime.bounds(first.id()).height == 24 && runtime.bounds(first.id()).y == 5);
    CHECK(!runtime.process_input(world, event(Event::MouseButtonDown, 32, 12)));
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 32, 16)));
    const auto oldId = a->id();
    CHECK(first.remove_component(oldId));
    runtime.paint(world, list); // old snapshot must never dereference freed components
    auto *replacement = first.add_component<GameUiButton>();
    CHECK(!runtime.process_input(world, event(Event::MouseButtonUp, 32, 16)));
    CHECK(!replacement->consume_click() && !runtime.captures_pointer());
    CHECK(first.set_storage(storage));
    render();
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 32, 16)));
    replacement->set_enabled(false);
    render();
    CHECK(!runtime.captures_pointer() && runtime.bounds(second.id()).y == 33);
    second.set_parent(nullptr);
    render();
    CHECK(runtime.bounds(second.id()).y == viewport.y);
    parent.set_active(false);
    render();
    CHECK(runtime.visible_count() == 1);
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 32, 16)));
    second.destroy();
    render();
    CHECK(!runtime.captures_pointer() && !runtime.visible_count() && list.empty());
}

void slider_and_layers(ObjectStorage storage) {
    World world;
    auto &lower = world.create_object("back", storage);
    auto &top = world.create_object("top", storage);
    auto *behind = lower.add_component<GameUiButton>();
    auto *slider = top.add_component<GameUiSlider>();
    auto *rect = top.add_component<GameUiRectTransform>();
    rect->anchorMin = rect->anchorMax = rect->pivot = {.5f, .5f};
    rect->size = {100, 20};
    GameUiRuntime runtime;
    ui::UiRenderList list;
    runtime.render(world, list, {0, 0, 200, 40});
    CHECK(runtime.bounds(top.id()).x == 50 && runtime.bounds(top.id()).y == 10);
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 75, 15)));
    CHECK(slider->value == .25f && slider->consume_changed() && !slider->consume_changed());
    CHECK(runtime.process_input(world, event(Event::MouseMove, 400, 100)));
    CHECK(slider->value == 1);
    CHECK(runtime.process_input(world, event(Event::MouseButtonUp, -20, 10)));
    CHECK(slider->value == 0 && !behind->consume_click() && !runtime.captures_pointer());
    slider->step = .25f;
    slider->vertical = true;
    slider->minimum = -1;
    slider->maximum = 1;
    runtime.layout(world, {0, 0, 400, 40});
    CHECK(runtime.bounds(top.id()).x == 150);
    CHECK(runtime.process_input(world, event(Event::MouseButtonDown, 200, 14)));
    CHECK(slider->value == .5f);
    CHECK(runtime.process_input(world, event(Event::MouseButtonUp, 200, 50)));
    CHECK(slider->value == -1);
    slider->value = std::numeric_limits<float>::infinity();
    runtime.layout(world, {0, 0, 400, 40});
    CHECK(!runtime.process_input(world, event(Event::MouseButtonDown, 200, 14)));
    CHECK(!runtime.process_input(world, event(Event::MouseButtonDown, 20, 14), 0));
    runtime.clear();
    CHECK(!runtime.visible_count());
}

std::shared_ptr<const ui::UiImageSnapshot> sample_image() {
    auto snap = std::make_shared<ui::UiImageSnapshot>();
    snap->revision = 1;
    snap->width = 4;
    snap->height = 2;
    snap->bgraPremultiplied.assign(4 * 2 * 4, 255);
    return snap;
}

void document_and_images(ObjectStorage storage) {
    World world;
    auto &root = world.create_object("panel", storage);
    root.add_component<GameUiPanel>();
    auto *t = root.add_component<GameUiRectTransform>();
    t->anchorMax = {1, 1};
    t->size = {-20, -20};
    t->offset = {10, 10};
    auto *group = root.add_component<GameUiLayoutGroup>();
    group->mode = GameUiLayoutGroup::Mode::Grid;
    group->cellSize = {80, 80};
    const auto childStorage = storage == ObjectStorage::Ecs ? ObjectStorage::Regular : ObjectStorage::Ecs;
    auto &child = root.create_child("Image", childStorage);
    auto *image = child.add_component<GameUiImage>();
    auto *button = child.add_component<GameUiButton>();
    button->label = "Play";
    auto *slider = root.create_child("Volume").add_component<GameUiSlider>();
    slider->value = .25f;
    slider->vertical = true;
    CHECK(image->set_property("asset", AssetRef{"ui/buttons.png"}));
    const auto pixels = sample_image();
    CHECK(!image->bind("ui/previous.png", pixels) && !image->bind(nullptr));
    CHECK(image->bind("ui/buttons.png", pixels) && image->snapshot() == pixels);
    GameUiRuntime runtime;
    ui::UiRenderList list;
    runtime.render(world, list, {0, 0, 260, 180});
    CHECK(runtime.bounds(root.id()).width == 240);
    const auto &cmd = list.commands();
    CHECK(cmd[2].type == Draw::Image && cmd[2].imageSnapshot == pixels &&
          cmd[2].rect.height == 40 && cmd[2].rect.y == 30);
    image->fit = GameUiImage::Fit::Cover;
    list.clear();
    runtime.render(world, list, {0, 0, 260, 180});
    CHECK(cmd[1].type == Draw::BeginClip && cmd[3].type == Draw::Image &&
          cmd[3].rect.width == 160 && cmd[5].type == Draw::EndClip);
    image->asset.uri = "ui/new.png";
    CHECK(!image->snapshot() && !image->bind("ui/buttons.png", pixels));
    struct Images final : GameUiImageSource {
        int calls{};
        std::shared_ptr<const ui::UiImageSnapshot> resolve(const std::string &path) override {
            ++calls;
            return path == "ui/new.png" ? sample_image() : nullptr;
        }
    } images;
    list.clear();
    runtime.paint(world, list, &images);
    CHECK(images.calls == 1 && cmd[3].type == Draw::Image && !image->snapshot());
    CHECK(image->bind(pixels));
    list.clear();
    runtime.paint(world, list, &images);
    CHECK(images.calls == 1 && cmd[3].imageSnapshot == pixels);
    editor::EditorDocument doc, parsed;
    std::string json, error;
    ObjectId id{};
    CHECK(editor::EditorDocument::capture(world, root.id(), doc, error));
    CHECK(doc.to_json(json, error) && editor::EditorDocument::from_json(json, parsed, error));
    CHECK(parsed.restore(world, id, error));
    auto *owner = world.find_object(id);
    CHECK(owner && owner->storage() == storage && owner->children().front()->storage() == childStorage);
    CHECK(owner->get_component<GameUiLayoutGroup>()->mode == GameUiLayoutGroup::Mode::Grid);
    auto &icon = *owner->children().front();
    auto *copy = icon.get_component<GameUiImage>();
    CHECK(copy && !copy->snapshot() && copy->asset.uri == "ui/new.png" &&
          copy->fit == GameUiImage::Fit::Cover);
    CHECK(icon.get_component<GameUiButton>()->label == "Play");
    CHECK(owner->children()[1]->get_component<GameUiSlider>()->vertical);
    list.clear();
    runtime.render(world, list, {0, 0, 260, 180});
    CHECK(runtime.visible_count() == 3);
}

void legacy_and_virtualization() {
    World world;
    auto &legacy = world.create_object("old HUD");
    legacy.add_component<GameUiText>()->text = "HP";
    legacy.add_component<GameUiMeter>()->value = .5f;
    legacy.add_component<ImGuiDebugComponent>()->startCollapsed = false;
    auto &owner = world.create_object("grid");
    auto *grid = owner.add_component<GameUiLayoutGroup>();
    grid->gap = {};
    grid->cellSize = {50, 20};
    for (int i = 0; i < 2500; ++i)
        owner.create_child("cell", i & 1 ? ObjectStorage::Ecs : ObjectStorage::Regular)
            .add_component<GameUiButton>();
    ui::UiRenderList list;
    const auto hud = render_game_ui(world, {legacy.id()}, list, {10, 20, 500, 500});
    CHECK(hud.debug && !hud.collapsed && list.size() == 3);
    CHECK(list.commands()[0].text == "HP" && list.commands()[0].rect.x == 26 &&
          list.commands()[2].rect.width == 90);
    GameUiRuntime runtime;
    list.clear();
    grid->scroll.y = 18000;
    legacy.set_active(false);
    runtime.render(world, list, {0, 0, 200, 100});
    CHECK(runtime.visible_count() == 6 && list.size() == 10);
    grid->mode = GameUiLayoutGroup::Mode::Grid;
    grid->columns = 100;
    grid->scroll = {2510, 120};
    list.clear();
    runtime.render(world, list, {0, 0, 200, 100});
    CHECK(runtime.visible_count() == 26);
    int depth = 0;
    for (const auto &item : list.commands()) {
        depth += item.type == Draw::BeginClip;
        depth -= item.type == Draw::EndClip;
        CHECK(depth >= 0);
    }
    CHECK(!depth);
    grid->scroll.x = std::numeric_limits<float>::max();
    runtime.layout(world, {0, 0, 200, 100});
    CHECK(runtime.visible_count() == 1);
    runtime.layout(world, {});
    CHECK(!runtime.visible_count());
}
} // namespace

int main() {
    try {
        for (auto storage : {ObjectStorage::Regular, ObjectStorage::Ecs}) {
            interaction(storage);
            slider_and_layers(storage);
            document_and_images(storage);
        }
        legacy_and_virtualization();
        std::cout << "Game UI component tests passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
