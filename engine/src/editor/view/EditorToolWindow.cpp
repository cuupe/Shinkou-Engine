#include "EditorToolWindow.h"
#include "EditorSurface.h"
#include <algorithm>
#ifdef SHINKOU_PLATFORM_WINDOWS
#include <windows.h>
#endif

namespace shinkou::editor {
#ifdef SHINKOU_PLATFORM_WINDOWS
namespace {
LRESULT CALLBACK tool_proc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    auto *tool = reinterpret_cast<EditorToolWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        tool =
            static_cast<EditorToolWindow *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(tool));
        tool->handle = hwnd;
        tool->dpi = GetDpiForWindow(hwnd) / 96.f;
    }
    if (!tool)
        return DefWindowProcW(hwnd, message, w, l);
    switch (message) {
    case WM_CLOSE:
        tool->closing = true;
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_NCDESTROY:
        tool->handle = nullptr;
        tool->closing = true;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        auto dc = BeginPaint(hwnd, &ps);
        if (!tool->surface->blit(dc))
            FillRect(dc, &ps.rcPaint, GetSysColorBrush(COLOR_WINDOW));
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_PRINT:
        if (!(l & PRF_CLIENT))
            break;
        [[fallthrough]];
    case WM_PRINTCLIENT:
        return tool->surface->blit(reinterpret_cast<void *>(w)) ? 1 : 0;
    case WM_SIZE:
        tool->minimized = w == SIZE_MINIMIZED;
        tool->width = LOWORD(l);
        tool->height = HIWORD(l);
        tool->dirty = true;
        return 0;
    case WM_GETMINMAXINFO: {
        auto &size = reinterpret_cast<MINMAXINFO *>(l)->ptMinTrackSize;
        size.x = LONG(580 * tool->dpi);
        size.y = LONG(430 * tool->dpi);
        return 0;
    }
    case WM_DPICHANGED: {
        tool->dpi = HIWORD(w) / 96.f;
        const auto &r = *reinterpret_cast<RECT *>(l);
        SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        tool->dirty = true;
        return 0;
    }
    }
    return DefWindowProcW(hwnd, message, w, l);
}
} // namespace
bool EditorToolWindow::open(void *parent, EditorSurface &backing, std::string_view role) {
    const auto owner = static_cast<HWND>(parent);
    const auto app = GetModuleHandleW(nullptr);
    constexpr auto name = L"Shinkou.Editor.Tool";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = app;
    wc.lpszClassName = name;
    wc.lpfnWndProc = tool_proc;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(owner, GCLP_HICON));
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;
    surface = &backing;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor))
        return false;
    const auto &area = monitor.rcWork;
    const auto scale = GetDpiForWindow(owner) / 96.f;
    const auto w =
        std::min(area.right - area.left, LONG((role == "settings" ? 880 : 1070) * scale));
    const auto h = std::min(area.bottom - area.top, LONG((role == "settings" ? 650 : 712) * scale));
    const auto x = (area.left + area.right - w) / 2, y = (area.top + area.bottom - h) / 2;
    handle = CreateWindowExW(0, name, L"Shinkou", WS_OVERLAPPEDWINDOW, x, y, w, h, owner, nullptr,
                             app, this);
    if (!handle)
        return false;
    RECT client{};
    GetClientRect(static_cast<HWND>(handle), &client);
    width = client.right;
    height = client.bottom;
    return true;
}
void EditorToolWindow::title(std::string_view value) {
    if (!handle || value == caption)
        return;
    caption = value;
    std::wstring title(value.size(), 0);
    title.resize(MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), title.data(),
                                     int(title.size())));
    SetWindowTextW(static_cast<HWND>(handle), title.c_str());
}
void EditorToolWindow::activate() {
    if (!handle)
        return;
    auto hwnd = static_cast<HWND>(handle);
    if (IsIconic(hwnd))
        ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
}
void EditorToolWindow::show() {
    auto hwnd = static_cast<HWND>(handle);
    if (!closing && !IsWindowVisible(hwnd))
        ShowWindow(hwnd, SW_SHOW);
}
EditorToolWindow::~EditorToolWindow() {
    if (handle)
        DestroyWindow(static_cast<HWND>(handle));
}
#else
EditorToolWindow::~EditorToolWindow() = default;
bool EditorToolWindow::open(void *, EditorSurface &, std::string_view) {
    return false;
}
void EditorToolWindow::title(std::string_view) {
}
void EditorToolWindow::activate() {
}
void EditorToolWindow::show() {
}
#endif
} // namespace shinkou::editor
