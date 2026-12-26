#include "shinkou/platform/FrameThread.h"
#include "shinkou/platform/Window.h"
#include <cstdio>
#include <type_traits>
#if defined(_WIN32)
#include <windows.h>
#endif

using namespace shinkou::platform;
static_assert(!std::is_copy_constructible_v<FrameThreadScope>);
static_assert(!std::is_move_constructible_v<FrameThreadScope>);

int main() {
    Window inactive; // No native window or message loop.
#if defined(_WIN32) && defined(THREAD_POWER_THROTTLING_EXECUTION_SPEED)
    using State = THREAD_POWER_THROTTLING_STATE;
    const auto read = [](State &s) {
        s = {THREAD_POWER_THROTTLING_CURRENT_VERSION, 0, 0};
        return GetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &s, sizeof(s));
    };
    State initial{}, current{};
    if (!read(initial))
        return 0; // Unsupported on this OS.
    const auto restored = [&] {
        return read(current) && current.ControlMask == initial.ControlMask &&
               current.StateMask == initial.StateMask;
    };
#endif
    {
        FrameThreadScope outer;
        outer.set_active(true);
        outer.set_active(true);
#if defined(_WIN32) && defined(THREAD_POWER_THROTTLING_EXECUTION_SPEED)
        State active{};
        if (!read(active))
            return 1;
        if ((initial.ControlMask || initial.StateMask) && !restored())
            return 2;
        std::printf("Frame thread policy %lu/%lu -> %lu/%lu\n", initial.ControlMask,
                    initial.StateMask, active.ControlMask, active.StateMask);
#endif
        {
            FrameThreadScope nested;
            nested.set_active(true);
        }
#if defined(_WIN32) && defined(THREAD_POWER_THROTTLING_EXECUTION_SPEED)
        if (!read(current) || current.ControlMask != active.ControlMask ||
            current.StateMask != active.StateMask)
            return 3;
#endif
        outer.update(inactive);
#if defined(_WIN32) && defined(THREAD_POWER_THROTTLING_EXECUTION_SPEED)
        if (!restored())
            return 4;
#endif
        outer.set_active(true);
    }
#if defined(_WIN32) && defined(THREAD_POWER_THROTTLING_EXECUTION_SPEED)
    if (!restored())
        return 5;
#endif
    return 0;
}
