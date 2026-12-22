#include "shinkou/platform/Window.h"
#include "shinkou/platform/Platform.h"

#include <algorithm>
#include <cstring>
#include <limits>
#if defined(SHINKOU_WITH_INPUT) && !defined(SHINKOU_PLATFORM_WINDOWS)
#include "shinkou_input/ShinkouInputApi.h"
#endif
#include <string>

#if defined(SHINKOU_PLATFORM_WINDOWS)
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Shell declarations depend on the core Win32 types; preserve this order.
// clang-format off
#include <windows.h>
#include <shellapi.h>
// clang-format on
#if defined(SHINKOU_WITH_IMGUI)
#include <backends/imgui_impl_win32.h>
#include <imgui.h>
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
#endif

namespace {
std::string utf8_from_wide(const std::wstring &value) {
    if (value.empty())
        return {};
    const int size =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(), size, nullptr,
                            nullptr) != size)
        return {};
    return result;
}

LRESULT CALLBACK ShinkouWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
#if defined(SHINKOU_WITH_IMGUI)
    // A background QA window receives explicitly targeted mouse coordinates.
    // Native leave notifications describe the foreground desktop in that mode,
    // so they must not erase the synthetic hover between scripted clicks.
    static const bool targetedQaMouse = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"SHINKOU_UI_QA_TARGETED_MOUSE", value, 2) == 1 &&
               value[0] == L'1' &&
               GetEnvironmentVariableW(L"SHINKOU_UI_QA_SNAPSHOT", nullptr, 0) > 1;
    }();
    if (ImGui::GetCurrentContext() && ImGui::GetIO().BackendPlatformUserData &&
        !(targetedQaMouse && (message == WM_MOUSELEAVE || message == WM_NCMOUSELEAVE)))
        ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam);
#endif
    if (message == WM_NCCREATE) {
        const auto *create = reinterpret_cast<const CREATESTRUCTW *>(lParam);
        SetLastError(ERROR_SUCCESS);
        if (!SetWindowLongPtrW(window, GWLP_USERDATA,
                               reinterpret_cast<LONG_PTR>(create->lpCreateParams)) &&
            GetLastError() != ERROR_SUCCESS)
            return FALSE;
    }
    auto *owner =
        reinterpret_cast<shinkou::platform::Window *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_COMMAND && HIWORD(wParam) == 0) {
        if (owner)
            owner->dispatch_menu_command(static_cast<std::uint32_t>(LOWORD(wParam)));
        return 0;
    }
    if (message == WM_SIZE) {
        if (owner)
            owner->set_client_size(static_cast<std::uint32_t>(LOWORD(lParam)),
                                   static_cast<std::uint32_t>(HIWORD(lParam)));
    }
    if (message == WM_DROPFILES) {
        const auto drop = reinterpret_cast<HDROP>(wParam);
        POINT point{};
        const bool hasPoint = drop != nullptr && DragQueryPoint(drop, &point) != FALSE;
        constexpr UINT kMaxDroppedFiles = 64;
        constexpr UINT kMaxPathCharacters = 32768;
        if (owner && drop && hasPoint) {
            const auto count =
                std::min(DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0), kMaxDroppedFiles);
            for (UINT index = 0; index < count; ++index) {
                const auto length = DragQueryFileW(drop, index, nullptr, 0);
                if (length == 0 || length >= kMaxPathCharacters)
                    continue;
                std::wstring widePath(static_cast<std::size_t>(length) + 1, L'\0');
                if (DragQueryFileW(drop, index, widePath.data(), length + 1) != length)
                    continue;
                widePath.resize(length);
                const auto path = utf8_from_wide(widePath);
                if (GetWindowLongPtrW(window, GWLP_USERDATA) != reinterpret_cast<LONG_PTR>(owner))
                    break;
                if (!path.empty())
                    owner->dispatch_file_drop(path, point.x, point.y);
            }
        }
        if (drop)
            DragFinish(drop);
        return 0;
    }
    if (message == WM_ERASEBKGND)
        return 1;
    if (message == WM_GETMINMAXINFO) {
        const auto result = DefWindowProcW(window, message, wParam, lParam);
        // A render surface may exceed the current monitor (remote/4K QA or
        // a large desktop). Keep maximize bounds native, lift tracking limits.
        auto *limits = reinterpret_cast<MINMAXINFO *>(lParam);
        limits->ptMaxTrackSize = {16384, 16384};
        return result;
    }
    if (message == WM_DPICHANGED) {
        const auto *rect = reinterpret_cast<const RECT *>(lParam);
        SetWindowPos(window, nullptr, rect->left, rect->top, rect->right - rect->left,
                     rect->bottom - rect->top, SWP_NOACTIVATE | SWP_NOZORDER);
        return 0;
    }
    if (message == WM_CLOSE && owner) {
        owner->request_close();
        return 0;
    }
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        if (owner)
            owner->notify_native_destroyed();
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
} // namespace
#endif

namespace shinkou::platform {
bool Window::create(const WindowConfig &config) {
    constexpr auto maxSize = static_cast<std::uint32_t>((std::numeric_limits<int>::max)());
    if (open_ || nativeHandle_ || !config.width || !config.height || config.width > maxSize ||
        config.height > maxSize || config.title.find('\0') != std::string::npos)
        return false;
#if defined(SHINKOU_PLATFORM_WINDOWS)
    // Opt into the native per-monitor coordinate space before creating the
    // first HWND. Without this, Windows virtualizes GetClientRect/WM_SIZE on
    // a 125%/150% display and the editor's logical layout, swapchain and
    // RenderView seam disagree by the DPI factor.
    using SetProcessDpiAwarenessContextFn = BOOL(WINAPI *)(HANDLE);
    if (const auto address =
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext")) {
        SetProcessDpiAwarenessContextFn setAwareness = nullptr;
        static_assert(sizeof(setAwareness) == sizeof(address));
        std::memcpy(&setAwareness, &address, sizeof(setAwareness));
        if (setAwareness) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 is -4 on Windows 10.
            (void)setAwareness(reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(-4)));
        }
    }
    static const wchar_t *className = L"ShinkouEngineWindow";
    static const bool registered = [] {
        WNDCLASSW windowClass{};
        windowClass.lpfnWndProc = ShinkouWindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = className;
        windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        if (RegisterClassW(&windowClass))
            return true;
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        WNDCLASSW existing{};
        return GetClassInfoW(windowClass.hInstance, className, &existing) &&
               existing.lpfnWndProc == ShinkouWindowProc;
    }();
    if (!registered)
        return false;
    const DWORD style = WS_OVERLAPPEDWINDOW;
    RECT frame{};
    if (!AdjustWindowRect(&frame, style, FALSE))
        return false;
    const auto outerWidth = std::int64_t(config.width) + frame.right - frame.left;
    const auto outerHeight = std::int64_t(config.height) + frame.bottom - frame.top;
    if (outerWidth > maxSize || outerHeight > maxSize)
        return false;
    const int titleSize =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, config.title.c_str(), -1, nullptr, 0);
    if (titleSize <= 0)
        return false;
    std::wstring title(static_cast<std::size_t>(titleSize), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, config.title.c_str(), -1, title.data(),
                            titleSize) != titleSize)
        return false;
    HWND window = CreateWindowExW(0, className, title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                                  int(outerWidth), int(outerHeight), nullptr, nullptr,
                                  GetModuleHandleW(nullptr), this);
    if (!window)
        return false;
    nativeHandle_ = window;
    open_ = true;
    width_ = config.width;
    height_ = config.height;
    if (config.visible) {
        ShowWindow(window, config.maximized ? SW_MAXIMIZE : SW_SHOW);
        UpdateWindow(window);
    }
    // WM_DROPFILES is intentionally used as a small native adapter. It
    // carries paths and client pixels only; validation, DPI conversion and
    // scene mutation remain in the editor layer.
    DragAcceptFiles(window, TRUE);
    RECT client{};
    if (GetClientRect(window, &client) && client.right > 0 && client.bottom > 0) {
        // The renderer consumes framebuffer pixels, not the logical outer
        // window size. Resolve the actual client extent once so the first
        // editor frame does not immediately recreate the swapchain.
        width_ = static_cast<std::uint32_t>(client.right - client.left);
        height_ = static_cast<std::uint32_t>(client.bottom - client.top);
    }
    return true;
#else
    if (config.vulkanSurface) {
#if defined(SHINKOU_WITH_INPUT) && defined(SHINKOU_WITH_VULKAN)
        nativeHandle_ = shinkou_window_create(config.title.c_str(), config.width, config.height,
                                               config.visible, config.maximized);
        if (!nativeHandle_)
            return false;
        open_ = true;
        width_ = config.width;
        height_ = config.height;
        process_events();
        return true;
#else
        return false;
#endif
    }
    nativeHandle_ = nullptr;
    open_ = true;
    width_ = config.width;
    height_ = config.height;
    return true;
#endif
}

void Window::process_events() {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
#if defined(SHINKOU_WITH_IMGUI)
        // Targeted QA drives every platform HWND through posted Win32 input.
        // Hardware leave events describe another foreground desktop in that
        // mode and must not erase the supplied mouse position in child windows.
        static const bool targetedQaMouse = [] {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(L"SHINKOU_UI_QA_TARGETED_MOUSE", value, 2) == 1 &&
                   value[0] == L'1' &&
                   GetEnvironmentVariableW(L"SHINKOU_UI_QA_SNAPSHOT", nullptr, 0) > 1;
        }();
        if (targetedQaMouse &&
            (message.message == WM_MOUSELEAVE || message.message == WM_NCMOUSELEAVE))
            continue;
#endif
        if (message.message == WM_QUIT) {
            open_ = false;
            break;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
#elif defined(SHINKOU_WITH_INPUT)
    if (nativeHandle_) {
        int w = static_cast<int>(width_), h = static_cast<int>(height_);
        const bool closing = shinkou_window_poll(nativeHandle_, &w, &h) != 0;
        set_client_size(std::max(w, 0), std::max(h, 0));
        if (closing)
            request_close();
    }
#endif
}

void Window::destroy() {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    if (nativeHandle_) {
        DragAcceptFiles(static_cast<HWND>(nativeHandle_), FALSE);
        DestroyWindow(static_cast<HWND>(nativeHandle_));
    }
#elif defined(SHINKOU_WITH_INPUT)
    if (nativeHandle_)
        shinkou_window_destroy(nativeHandle_);
#endif
    nativeHandle_ = nullptr;
    width_ = 0;
    height_ = 0;
    open_ = false;
    fileDropHandler_ = {};
    menuCommandHandler_ = {};
    closeHandler_ = {};
}

float Window::dpi_scale() const noexcept {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    if (nativeHandle_) {
        using GetDpiForWindowFn = UINT(WINAPI *)(HWND);
        static const GetDpiForWindowFn getDpi = [] {
            FARPROC address = GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
            GetDpiForWindowFn function = nullptr;
            static_assert(sizeof(function) == sizeof(address));
            std::memcpy(&function, &address, sizeof(function));
            return function;
        }();
        if (getDpi) {
            const auto dpi = getDpi(static_cast<HWND>(nativeHandle_));
            if (dpi)
                return std::max(0.25f, static_cast<float>(dpi) / 96.0f);
        }
    }
#elif defined(SHINKOU_WITH_INPUT)
    if (nativeHandle_)
        return std::max(0.25f, shinkou_window_scale(nativeHandle_));
#endif
    return 1.0f;
}
} // namespace shinkou::platform
