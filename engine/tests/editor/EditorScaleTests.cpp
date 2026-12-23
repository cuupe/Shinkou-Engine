#include "../../src/editor/view/EditorDamage.h"
#include "shinkou/World.h"
#include "shinkou/components/PrimitiveMeshComponent.h"
#include "shinkou/editor/EditorLayer.h"
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace shinkou;
using namespace shinkou::editor;
namespace {
void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
void invalidation() {
    EditorDamage damage;
    ui::UiRenderList list;
    constexpr int width = 3840, height = 2160;
    auto paint = [&](float x, float clip, const char *label) {
        list.clear();
        list.set_dpi_scale(1.25f);
        list.rect({0, 0, 3100, 1800}, {0, 0, 0, 1});
        list.begin_clip({0, 0, clip, 200});
        list.begin_clip({0, 0, 2600, 160});
        list.line({x, 30}, {x + 15, 31}, {1, 1, 1, 1}, 4);
        list.text({x, 45, 110, 24}, label, {1, 1, 1, 1});
        list.end_clip();
        list.end_clip();
    };
    auto covers = [](const auto &boxes, int x, int y) {
        for (auto b : boxes)
            if (b.left <= x && x < b.right && b.top <= y && y < b.bottom)
                return true;
        return false;
    };
    paint(20, 2600, "A");
    check(damage.update(list, width, height, 4).front().area() == width * height,
          "initial image incomplete");
    check(damage.update(list, width, height, 4).empty(), "stable surface uploaded");
    paint(1700, 2600, "B");
    const auto &changes = damage.update(list, width, height, 4);
    std::int64_t area = 0;
    for (auto b : changes)
        area += b.area();
    check(covers(changes, 26, 38) && covers(changes, 2126, 60) && area < width * height / 30,
          "move must clear old bounds and repaint new ones locally");
    paint(1700, 700, "B");
    check(covers(damage.update(list, width, height, 4), 2126, 60),
          "shrinking clip left stale pixels");
    paint(1700, 700, "invisible");
    check(damage.update(list, width, height, 4).empty(), "invisible edit invalidated pixels");
    list.set_dpi_scale(2.5f);
    check(damage.update(list, width, height, 4).front().area() == width * height,
          "DPI must invalidate even if physical size is unchanged");
    list.clear();
    auto &removed = damage.update(list, width, height, 1);
    check(removed.size() == 1 && removed.front().area() == width * height,
          "removed content was not cleared");
    damage.invalidate();
    check(!damage.update(list, width, height, 1).empty(), "failed update was not retried");
    check(damage.update(list, 800, 600, 1).front().area() == 800 * 600,
          "resize invalidation failed");
}
void large_browser() {
    std::vector<FileEntry> entries;
    for (int i = 0; i < 100000; ++i) {
        auto name = "Model" + std::to_string(i) + ".glb";
        entries.push_back({"assets/" + name, name});
    }
    EditorAssetBrowser browser;
    browser.directory = "assets";
    browser.publish(EditorAssetBrowser::build_index(entries), 1);
    browser.refresh(entries, 1);
    check(browser.rows().size() == 100000, "browser dropped entries");
    auto start = std::chrono::steady_clock::now();
    for (const auto *q : {"m", "MO", "Model9", "Model99", "Model99999."}) {
        browser.filter = q;
        browser.refresh(entries, 1);
    }
    check(browser.rows().size() == 1 && browser.rows()[0].sourceIndex == 99999,
          "narrow query or case folding failed");
    std::cout << "100000 assets / five queries in "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                     .count()
              << " ms\n";
    browser.filter = "Model99";
    browser.refresh(entries, 1);
    check(browser.rows().size() == 1111, "shortening a query lost matching assets");
    std::swap(entries[8], entries[99999]);
    browser.filter = "Model99999.";
    browser.refresh(entries, 2);
    check(browser.rows().size() == 1 && browser.rows()[0].sourceIndex == 8,
          "reindexed query used the previous source indices");
}
void large_scene() {
    const auto project =
        std::filesystem::temp_directory_path() /
        ("shinkou-scale-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    World world;
    world.reserve(100001);
    auto &root = world.create_object("Root");
    for (int i = 0; i < 100000; ++i)
        root.create_child("Node " + std::to_string(i));
    auto &a = *root.children().front(), &b = *root.children().back();
    render::Renderer renderer;
    check(renderer.initialize(), "headless renderer");
    EditorLayer editor;
    editor.set_project_root(project.generic_string());
    editor.set_layout_path((project / "layout.json").generic_string());
    editor.set_display_size(3840, 2160, 2);
    check(editor.initialize(true), "editor startup");
    FrameIndex index = 0;
    auto tick = [&]() {
        renderer.begin_graph();
        editor.prepare_frame(renderer, world);
        editor.draw(renderer, world, 1.f / 60, index++);
    };
    tick();
    auto stats = editor.ui_performance();
    check(stats.hierarchyRows == 100001 && stats.hierarchySubmitted < 70 &&
              editor.ui_command_count() < 1300,
          "large hierarchy paint not bounded");
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 48; ++i) {
        editor.select_object(i % 2 ? a.id() : b.id(), world);
        tick();
    }
    std::cout << "100001 hierarchy rows / " << stats.hierarchySubmitted << " visible / "
              << editor.ui_command_count() << " commands / "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                         .count() /
                     48
              << " ms mean headless select + draw\n";
    check(editor.ui_performance().hierarchyRebuilds == stats.hierarchyRebuilds,
          "selection rebuilt the tree");
    a.add_component<components::PrimitiveMeshComponent>();
    tick();
    check(editor.ui_performance().sceneCandidates == 1, "new mesh not indexed");
    a.remove_component<components::PrimitiveMeshComponent>();
    b.add_component<components::PrimitiveMeshComponent>();
    tick();
    check(editor.ui_performance().sceneCandidates == 1, "same-count component replacement lost");
    b.get_component<components::PrimitiveMeshComponent>()->set_enabled(false);
    tick();
    check(editor.ui_performance().sceneCandidates == 0, "index retained stale enabled state");
    b.remove_component<components::PrimitiveMeshComponent>();
    tick();
    check(editor.ui_performance().sceneCandidates == 0, "removed mesh retained");
    check(editor.ui_performance().hierarchyRebuilds == stats.hierarchyRebuilds,
          "component edits invalidated unrelated rows");

    // A directory can become a file between navigation and the worker scan.
    // A previous, unchanged scope must still restore its visible rows.
    std::filesystem::create_directories(project / "stable");
    std::filesystem::create_directories(project / "pending");
    check(editor.file_system().write_text_atomic("stable/one.txt", "example"), "seed scope");
    auto wait_for = [&](auto ready, const char *description) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do {
            tick();
            if (ready())
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } while (std::chrono::steady_clock::now() < deadline);
        throw std::runtime_error(description);
    };
    auto oneRow = [&] { return editor.asset_browser().rows().size() == 1; };
    editor.set_asset_directory("stable");
    wait_for(oneRow, "initial folder did not load");
    editor.set_asset_directory("pending");
    std::filesystem::remove(project / "pending");
    check(editor.file_system().write_text_atomic("pending", "changed type"), "replace folder");
    wait_for([&] { return editor.last_status().find("File scan incomplete") == 0; },
             "worker did not report incomplete scan");
    editor.set_asset_directory("stable");
    wait_for(oneRow, "returning from incomplete scope lost unchanged index");
    editor.shutdown(&renderer);
    std::filesystem::remove_all(project);
}
} // namespace
int main() {
    try {
        invalidation();
        large_browser();
        large_scene();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
