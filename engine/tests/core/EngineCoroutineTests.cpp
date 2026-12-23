#include "shinkou/Engine.h"
#include "shinkou/coroutines/Coroutine.h"
#include <iostream>
#include <limits>
#include <vector>

using namespace shinkou::coroutines;
namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
Task<void> pipeline(std::vector<int>& order, int& destroyed) {
    struct Guard { int& value; ~Guard() { ++value; } } guard{destroyed};
    order.push_back(1);
    co_await yield(Phase::LateUpdate);
    order.push_back(3);
    co_await yield(Phase::EndOfFrame);
    order.push_back(5);
    co_await sleep_for(1000);
}
}
int main() {
    try {
        shinkou::EngineConfig config;
        config.renderBackend = shinkou::render::BackendApi::Null;
        config.window.visible = false;
        config.window.width = config.window.height = 32;
        config.audio.startDevice = false;
        config.logging.file = config.logging.console = false;
        std::cerr << "construct engine\n";
        shinkou::Engine engine(config);
        std::vector<int> order;
        int destroyed = 0;
        auto handle = engine.coroutines().spawn(pipeline(order, destroyed));
        engine.world().add_system([&](auto&, auto) { order.push_back(2); });
        engine.set_render_callback([&](auto&, auto&, auto, auto) { order.push_back(4); });
        std::cerr << "initialize engine\n";
        require(engine.initialize(), "hidden null-backend engine failed to initialize");
#if defined(_WIN32)
        require(engine.files().list("project://").ok(), "engine did not expose the project VFS mount");
#endif
        std::cerr << "tick engine\n";
        engine.tick(0.016f);
        require(order == std::vector<int>({1, 2, 3, 4, 5}), "engine coroutine phases are not aligned with world/render stages");
        require(engine.coroutines().frame() == 1, "engine did not advance scheduler frame");
        const auto buffer = engine.renderer().create_buffer({64, 16});
        require(static_cast<bool>(buffer), "persistent buffer creation failed");
        std::cerr << "shutdown engine\n";
        engine.shutdown();
        require(!engine.renderer().capabilities().deviceReady, "engine shutdown retained the renderer backend");
        require(handle.status() == Status::Cancelled && destroyed == 1, "engine shutdown did not synchronously destroy suspended frames");
        require(engine.coroutines().stats().active == 0, "engine shutdown retained tasks");
        auto pending = engine.coroutines().spawn(pipeline(order, destroyed));
        engine.shutdown();
        require(pending.status() == Status::Cancelled && destroyed == 1, "shutdown before initialization executed a pending body");
        order.clear();
        require(engine.initialize(), "engine failed to restart");
        require(engine.renderer().capabilities().deviceReady && engine.renderer().stats().resourceCreates == 1 &&
                engine.renderer().resource_description(buffer), "renderer restart did not restore persistent resources");
        engine.tick(0.016f);
        require(engine.frame_index() == 1 && order == std::vector<int>({2, 4}), "restarted engine did not render a frame");
        const auto previousTime = engine.coroutines().time(Clock::Unscaled);
        std::vector<shinkou::Seconds> renderedDeltas;
        engine.set_render_callback([&](auto &, auto &, auto delta, auto) {
            renderedDeltas.push_back(delta);
        });
        engine.tick(-1.0f);
        engine.tick(std::numeric_limits<shinkou::Seconds>::quiet_NaN());
        require(engine.frame_index() == 3 && renderedDeltas == std::vector<shinkou::Seconds>{0, 0} &&
                    engine.last_delta_seconds() == 0.0f &&
                    engine.coroutines().time(Clock::Unscaled) == previousTime,
                "invalid frame deltas escaped into the scheduler or render callback");
        engine.shutdown();
        std::cout << "engine coroutine lifecycle passed\n";
        std::cerr << "destroy engine\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
