#include "shinkou/debug/GameDebugOverlay.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <backends/imgui_impl_win32.h>
#include <imgui.h>
#include <windows.h>

namespace shinkou::debug {
GameDebugOverlay::~GameDebugOverlay() {
    shutdown();
}
bool GameDebugOverlay::initialize(render::Renderer &renderer, void *window) {
    if (!window || context_ || ImGui::GetCurrentContext() || renderer.imgui_ready() ||
        !renderer.capabilities().supportsImGui)
        return false;
    auto *context = ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    if (!ImGui_ImplWin32_Init(window)) {
        ImGui::DestroyContext(context);
        return false;
    }
    if (!renderer.initialize_imgui()) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(context);
        return false;
    }
    context_ = context;
    renderer_ = &renderer;
    return true;
}
void GameDebugOverlay::draw_stats(render::Renderer &renderer, void *window, ui::Rect pixels,
                                  bool startCollapsed) {
    if (!window || pixels.width < 168 || pixels.height < 72) {
        shutdown();
        return;
    }
    const auto dpi = std::max(1.f, GetDpiForWindow(static_cast<HWND>(window)) / 96.f);
    if (context_ && dpi != dpiScale_) {
        startCollapsed = collapsed_;
        shutdown();
    }
    if (!context_) {
        if (!initialize(renderer, window))
            return;
        collapsed_ = startCollapsed;
        dpiScale_ = dpi;
        ImFontConfig font;
        font.SizePixels = 14 * dpi;
        ImGui::GetIO().Fonts->AddFontDefault(&font);
        ImGui::GetStyle().ScaleAllSizes(dpi);
    }
    if (!begin_frame())
        return;
    const float margin = 8 * dpi;
    const float width = std::min(pixels.width - 2 * margin, (collapsed_ ? 164.f : 252.f) * dpi);
    const float height = std::min(pixels.height - 2 * margin, (collapsed_ ? 40.f : 116.f) * dpi);
    ImGui::SetNextWindowPos({pixels.x + pixels.width - margin - width, pixels.y + margin});
    ImGui::SetNextWindowSize({width, height});
    if (ImGui::Begin("##GameDiagnostics", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings)) {
        if (ImGui::Button(collapsed_ ? "Game diagnostics" : "Hide diagnostics", {-1, 0}))
            collapsed_ = !collapsed_;
        if (!collapsed_) {
            ImGui::Text("Frame  %llu", static_cast<unsigned long long>(renderer.stats().frames));
            ImGui::Text("%.1f FPS   %.2f ms", ImGui::GetIO().Framerate,
                        1000.f / std::max(1.f, ImGui::GetIO().Framerate));
            ImGui::Text("Viewport  %.0f x %.0f", pixels.width, pixels.height);
        }
    }
    ImGui::End();
    end_frame();
}
bool GameDebugOverlay::begin_frame() {
    if (!renderer_ || open_ || ImGui::GetCurrentContext() != context_ ||
        !renderer_->new_imgui_frame())
        return false;
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    open_ = true;
    return true;
}
void GameDebugOverlay::end_frame() {
    if (!open_ || ImGui::GetCurrentContext() != context_)
        return;
    ImGui::Render();
    renderer_->set_imgui_draw_data(ImGui::GetDrawData());
    open_ = false;
}
bool GameDebugOverlay::captures_mouse() const noexcept {
    return context_ && ImGui::GetCurrentContext() == context_ && ImGui::GetIO().WantCaptureMouse;
}
bool GameDebugOverlay::captures_keyboard() const noexcept {
    return context_ && ImGui::GetCurrentContext() == context_ && ImGui::GetIO().WantCaptureKeyboard;
}
void GameDebugOverlay::shutdown() {
    if (!context_)
        return;
    auto *previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(static_cast<ImGuiContext *>(context_));
    if (open_)
        ImGui::EndFrame();
    renderer_->set_imgui_draw_data(nullptr);
    renderer_->shutdown_imgui();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(static_cast<ImGuiContext *>(context_));
    if (previous != context_)
        ImGui::SetCurrentContext(previous);
    renderer_ = nullptr;
    context_ = nullptr;
    open_ = false;
}
} // namespace shinkou::debug
