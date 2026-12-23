#pragma once
#include <algorithm>
#include <string>
#include <string_view>

namespace shinkou::editor {
class EditorSurface;
// Native ownership and painting only. Actions run during the editor tick, never in WndProc.
struct EditorToolWindow {
    void *handle{};
    EditorSurface *surface{};
    unsigned width{}, height{};
    float dpi{1};
    bool closing{}, minimized{}, dirty{true};
    std::string caption;

    EditorToolWindow() = default;
    EditorToolWindow(const EditorToolWindow &) = delete;
    EditorToolWindow &operator=(const EditorToolWindow &) = delete;
    ~EditorToolWindow();
    float effective_scale(float userScale) const {
        // Keep controls reachable even when a zoomed tool moves to a smaller monitor.
        return std::clamp(std::min({dpi * userScale, width / 520.f, height / 440.f}), .25f, 8.f);
    }
    bool open(void *owner, EditorSurface &, std::string_view role);
    void title(std::string_view value);
    void activate();
    void show();
};
} // namespace shinkou::editor
