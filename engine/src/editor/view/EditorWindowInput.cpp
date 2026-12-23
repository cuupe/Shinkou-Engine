#include "EditorWindowInput.h"
#include "shinkou/editor/EditorActions.h"
#ifdef SHINKOU_PLATFORM_WINDOWS
// clang-format off
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
// clang-format on
namespace shinkou::editor {
namespace {
LRESULT CALLBACK editor_input(HWND window, UINT message, WPARAM w, LPARAM l, UINT_PTR id,
                              DWORD_PTR data) {
    auto *input = reinterpret_cast<EditorWindowInput *>(data);
    input->receive(message, w, l);
    if (message == WM_NCDESTROY)
        RemoveWindowSubclass(window, editor_input, id);
    return DefSubclassProc(window, message, w, l);
}
EditorKey translate(WPARAM vk) {
    if (vk >= 'A' && vk <= 'Z')
        return EditorKey(unsigned(EditorKey::A) + vk - 'A');
    if (vk >= '0' && vk <= '9')
        return EditorKey(unsigned(EditorKey::Digit0) + vk - '0');
    if (vk >= VK_F1 && vk <= VK_F12)
        return EditorKey(unsigned(EditorKey::F1) + vk - VK_F1);
    switch (vk) {
    case VK_CONTROL:
        return EditorKey::Control;
    case VK_MENU:
        return EditorKey::Alt;
    case VK_SHIFT:
        return EditorKey::Shift;
    case VK_BACK:
        return EditorKey::Backspace;
    case VK_DELETE:
        return EditorKey::Delete;
    case VK_RETURN:
        return EditorKey::Enter;
    case VK_ESCAPE:
        return EditorKey::Escape;
    case VK_TAB:
        return EditorKey::Tab;
    case VK_SPACE:
        return EditorKey::Space;
    case VK_OEM_COMMA:
        return EditorKey::Comma;
    case VK_OEM_PERIOD:
        return EditorKey::Period;
    case VK_HOME:
        return EditorKey::Home;
    case VK_END:
        return EditorKey::End;
    case VK_LEFT:
        return EditorKey::Left;
    case VK_RIGHT:
        return EditorKey::Right;
    case VK_UP:
        return EditorKey::Up;
    case VK_DOWN:
        return EditorKey::Down;
    default:
        return EditorKey::None;
    }
}
} // namespace
void EditorWindowInput::attach(void *window) {
    if (window &&
        SetWindowSubclass(static_cast<HWND>(window), editor_input, reinterpret_cast<UINT_PTR>(this),
                          reinterpret_cast<DWORD_PTR>(this)))
        window_ = window;
}
EditorWindowInput::~EditorWindowInput() {
    if (window_)
        RemoveWindowSubclass(static_cast<HWND>(window_), editor_input,
                             reinterpret_cast<UINT_PTR>(this));
}
void EditorWindowInput::receive(unsigned msg, std::uintptr_t w, std::intptr_t l) {
    using Type = input::InputEventType;
    input::InputEvent event;
    auto hwnd = static_cast<HWND>(window_);
    if (msg == WM_NCDESTROY) {
        window_ = nullptr;
        return;
    }
    if (msg == WM_MOUSEMOVE || msg == WM_MOUSEWHEEL ||
        (msg >= WM_LBUTTONDOWN && msg <= WM_MBUTTONUP)) {
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (msg == WM_MOUSEWHEEL) {
            ScreenToClient(hwnd, &pt);
            event.type = Type::MouseWheel;
            event.delta.y = float(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA;
        } else if (msg == WM_MOUSEMOVE)
            event.type = Type::MouseMove;
        else {
            bool up = msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP;
            event.type = up ? Type::MouseButtonUp : Type::MouseButtonDown;
            event.control = msg <= WM_LBUTTONDBLCLK   ? "mouse:left"
                            : msg <= WM_RBUTTONDBLCLK ? "mouse:right"
                                                      : "mouse:middle";
            if (!up)
                SetCapture(hwnd);
            else if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) && GetCapture() == hwnd)
                ReleaseCapture();
        }
        event.position = {float(pt.x), float(pt.y)};
    } else if (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
        auto k = translate(w);
        if (k == EditorKey::None)
            return;
        event.type = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN ? Type::KeyDown : Type::KeyUp;
        event.control = "key:" + editor_key_name(k);
        event.repeat = (l & (1LL << 30)) != 0;
    } else if (msg == WM_CHAR && w >= 32 && w != 127) {
        if (w >= 0xd800 && w < 0xdc00) {
            highSurrogate_ = wchar_t(w);
            return;
        }
        const wchar_t chars[] = {highSurrogate_, wchar_t(w)};
        const bool pair = highSurrogate_ && w >= 0xdc00 && w <= 0xdfff;
        highSurrogate_ = 0;
        char utf8[4];
        auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, chars + (pair ? 0 : 1),
                                         pair ? 2 : 1, utf8, 4, nullptr, nullptr);
        if (!count)
            return;
        event.type = Type::TextInput;
        event.text.assign(utf8, count);
    } else if (msg == WM_KILLFOCUS || msg == WM_CANCELMODE) {
        highSurrogate_ = 0;
        event.type = Type::FocusLost;
    } else
        return;
    queue_.push_back(std::move(event));
}
} // namespace shinkou::editor
#else
namespace shinkou::editor {
EditorWindowInput::~EditorWindowInput() = default;
void EditorWindowInput::attach(void *) {
}
} // namespace shinkou::editor
#endif
