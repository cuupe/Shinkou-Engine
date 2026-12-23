#pragma once
#include "shinkou/input/InputSystem.h"

namespace shinkou::editor {
// Queue client coordinates and Unicode from the editor HWND. The game input
// system keeps polling normally. Each editor frame consumes exactly one source.
class EditorWindowInput final {
    void *window_{};
    std::vector<input::InputEvent> queue_;
    std::vector<input::InputEvent> frame_;
    wchar_t highSurrogate_{};

  public:
    EditorWindowInput() = default;
    EditorWindowInput(const EditorWindowInput &) = delete;
    EditorWindowInput &operator=(const EditorWindowInput &) = delete;
    ~EditorWindowInput();
    void attach(void *);
    void receive(unsigned, std::uintptr_t, std::intptr_t);
    const std::vector<input::InputEvent> &poll(const input::InputSystem &fallback) {
        if (!window_)
            return fallback.events();
        frame_.clear();
        frame_.swap(queue_);
        return frame_;
    }
};
} // namespace shinkou::editor
