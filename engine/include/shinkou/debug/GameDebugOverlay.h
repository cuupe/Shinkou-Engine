#pragma once
namespace shinkou::render {
class Renderer;
}
namespace shinkou::debug {
// Optional Win32 game overlay. Owns one ImGui context for the lifetime of a
// game window. Call end_frame before Renderer::submit and shutdown before
// destroying the renderer/window. No editor, scene or project is required.
class GameDebugOverlay final {
    render::Renderer *renderer_{};
    void *context_{};
    bool open_{};

  public:
    GameDebugOverlay() = default;
    ~GameDebugOverlay();
    GameDebugOverlay(const GameDebugOverlay &) = delete;
    GameDebugOverlay &operator=(const GameDebugOverlay &) = delete;
    bool initialize(render::Renderer &, void *window);
    bool begin_frame();
    void end_frame();
    bool captures_mouse() const noexcept;
    bool captures_keyboard() const noexcept;
    void shutdown();
};
} // namespace shinkou::debug
