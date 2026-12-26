#include "shinkou/platform/FrameThread.h"
#include "shinkou/platform/Platform.h"
#include "shinkou/platform/Window.h"

#if defined(SHINKOU_PLATFORM_WINDOWS)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstring>
#endif

namespace shinkou::platform {

FrameThreadScope::~FrameThreadScope() noexcept {
    set_active(false);
}

void FrameThreadScope::update(const Window &window) noexcept {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    const auto hwnd = static_cast<HWND>(window.native_handle());
    set_active(hwnd && window.width() && window.height() && GetForegroundWindow() == hwnd &&
               !IsIconic(hwnd));
#else
    (void)window;
#endif
}

#if defined(SHINKOU_PLATFORM_WINDOWS) && defined(THREAD_POWER_THROTTLING_EXECUTION_SPEED)
namespace {
template <typename T> T kernel_function(const char *name) noexcept {
    const auto proc = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
    T fn = nullptr;
    static_assert(sizeof(fn) == sizeof(proc));
    std::memcpy(&fn, &proc, sizeof(fn));
    return fn;
}
} // namespace
#endif

void FrameThreadScope::set_active(bool active) noexcept {
    if (active == active_)
        return;
    active_ = active;
#if defined(SHINKOU_PLATFORM_WINDOWS) && defined(THREAD_POWER_THROTTLING_EXECUTION_SPEED)
    // No changes to affinity, priority, other threads or the system power plan.
    static const auto query = kernel_function<decltype(&GetThreadInformation)>("GetThreadInformation");
    static const auto set = kernel_function<decltype(&SetThreadInformation)>("SetThreadInformation");
    if (!query || !set || (!active && !changed_))
        return;

    const auto thread = GetCurrentThread();
    constexpr ULONG speed = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    THREAD_POWER_THROTTLING_STATE state{THREAD_POWER_THROTTLING_CURRENT_VERSION, 0, 0};
    if (!query(thread, ThreadPowerThrottling, &state, sizeof(state)))
        return;
    // Only take ownership of the OS-managed default. A host may have already
    // requested EcoQoS or changed policy while the loop was running.
    if (state.StateMask || state.ControlMask != (active ? 0u : speed)) {
        changed_ = false;
        return;
    }
    state.ControlMask = active ? speed : 0u;
    changed_ = set(thread, ThreadPowerThrottling, &state, sizeof(state)) && active;
#else
    (void)changed_;
#endif
}

} // namespace shinkou::platform
