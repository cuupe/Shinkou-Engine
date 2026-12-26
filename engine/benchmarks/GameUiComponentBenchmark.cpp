#include "shinkou/components/GameUi.h"
#include "shinkou/input/InputSystem.h"
#include <algorithm>
#include <chrono>
#include <iostream>

// Measures the retained command producer without a rendering backend.
// Each frame scrolls a row-aligned window across a mixed-storage grid.
bool benchmark_game_ui(std::size_t count, std::size_t frames) {
    using namespace shinkou;
    using namespace shinkou::components;
    using Clock = std::chrono::steady_clock;
    if (!count || !frames)
        return false;
    World world;
    world.reserve(count + 1);
    auto &grid = world.create_object("Inventory");
    auto *layout = grid.add_component<GameUiLayoutGroup>();
    layout->mode = GameUiLayoutGroup::Mode::Grid;
    layout->columns = 8;
    layout->cellSize = {96, 32};
    layout->gap = {};
    for (std::size_t i = 0; i < count; ++i) {
        auto &owner = grid.create_child({}, (i & 1) ? ObjectStorage::Regular : ObjectStorage::Ecs);
        owner.add_component<GameUiButton>()->label = "Select";
    }
    constexpr std::size_t visibleRows = 10;
    constexpr ui::Rect view{0, 0, 8 * 96, visibleRows * 32};
    GameUiRuntime runtime;
    ui::UiRenderList list(8 * visibleRows * 2);
    input::InputEvent move;
    move.type = input::InputEventType::MouseMove;
    const std::size_t rows = (count + 7) / 8;
    const auto windows = rows > visibleRows ? 1 + rows - visibleRows : 1;
    for (const float dpi : {1.f, 1.25f}) {
        list.set_dpi_scale(dpi);
        move.position = {12 * dpi, 15 * dpi};
        Clock::duration layoutTime{}, inputTime{}, paintTime{};
        std::size_t visited = 0;
        constexpr std::size_t warmup = 8;
        for (std::size_t i = 0; i < warmup + frames; ++i) {
            const auto firstRow = (i * 13) % windows;
            layout->scroll.y = float(firstRow * 32);
            const auto expected = std::min(8 * visibleRows, count - 8 * firstRow);
            const auto start = Clock::now();
            runtime.layout(world, view);
            const auto arranged = Clock::now();
            const auto handled = runtime.process_input(world, move, dpi);
            const auto routed = Clock::now();
            list.clear();
            runtime.paint(world, list);
            const auto painted = Clock::now();
            if (!handled || runtime.visible_count() != expected + 1 || list.size() != expected * 2 ||
                list.commands().front().color.r != .16f || list.commands().back().text != "Select")
                return false;
            if (i >= warmup) {
                layoutTime += arranged - start;
                inputTime += routed - arranged;
                paintTime += painted - routed;
                visited += expected;
            }
        }
        const auto micros = [frames](Clock::duration time) {
            return std::chrono::duration<double, std::micro>(time).count() / frames;
        };
        std::cout << "GameUI/Grid dpi=" << dpi << " buttons=" << count
                  << " visible/frame=" << double(visited) / frames
                  << " layout_us=" << micros(layoutTime) << " input_us=" << micros(inputTime)
                  << " paint_us=" << micros(paintTime)
                  << " visible_items/s=" << visited / std::chrono::duration<double>(
                         layoutTime + inputTime + paintTime).count() << " validated\n";
    }
    return true;
}
