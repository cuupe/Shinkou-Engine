#include "shinkou/debug/GameDebugOverlay.h"
#include "shinkou/render/Renderer.h"
#include <backends/imgui_impl_win32.h>
#include <imgui.h>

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
