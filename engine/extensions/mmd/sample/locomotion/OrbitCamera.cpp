#include "OrbitCamera.h"
#include <algorithm>
#include <cmath>
// clang-format off
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
// clang-format on

namespace shinkou::locomotion {
struct OrbitCamera::Mouse {
    OrbitCamera &rig;
    HWND window{};
    POINT origin{}, anchor{};
    HCURSOR cursor{};
    bool dragging{};

    explicit Mouse(OrbitCamera &owner) : rig(owner) {
    }
    ~Mouse() {
        end(true);
        if (window)
            RemoveWindowSubclass(window, receive, reinterpret_cast<UINT_PTR>(this));
    }
    void begin(LPARAM position) noexcept {
        if (dragging || GetForegroundWindow() != window || GetCapture())
            return;
        origin = {GET_X_LPARAM(position), GET_Y_LPARAM(position)};
        if (!ClientToScreen(window, &origin))
            return;
        SetCapture(window);
        if (GetCapture() != window)
            return;
        anchor = origin;
        cursor = SetCursor(nullptr);
        dragging = true;
    }
    void end(bool restore) noexcept {
        if (!dragging)
            return;
        dragging = false;
        if (GetCapture() == window) {
            if (restore && GetForegroundWindow() == window)
                SetCursorPos(origin.x, origin.y);
            ReleaseCapture();
        }
        SetCursor(cursor);
    }
    // Read once per frame instead of feeding synthetic WM_MOUSEMOVE events back
    // into the orbit. Keep the cursor away from the edges even on a long turn.
    void sample(bool recenter) noexcept {
        if (!dragging)
            return;
        POINT p;
        RECT client;
        if (GetForegroundWindow() != window || GetCapture() != window || !GetCursorPos(&p) ||
            !GetClientRect(window, &client) || !client.bottom || !client.right) {
            end(false);
            return;
        }
        const float sensitivity = 3.f / std::max(360L, client.bottom);
        rig.rotate(float(p.x - anchor.x) * sensitivity, float(p.y - anchor.y) * sensitivity);
        if (!recenter)
            return;
        POINT center{client.right / 2, client.bottom / 2};
        if (!ClientToScreen(window, &center) || !MonitorFromPoint(center, MONITOR_DEFAULTTONULL))
            center = origin;
        if (p.x == center.x && p.y == center.y) {
            anchor = center;
        } else if (!SetCursorPos(center.x, center.y) || !GetCursorPos(&anchor)) {
            end(true);
        }
    }
    static LRESULT CALLBACK receive(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR id,
                                    DWORD_PTR data) {
        auto &self = *reinterpret_cast<Mouse *>(data);
        switch (msg) {
        case WM_RBUTTONDOWN:
            if (self.rig.enabled_)
                self.begin(l);
            break;
        case WM_RBUTTONUP:
            self.sample(false);
            self.end(true);
            return 0;
        case WM_MOUSEWHEEL:
            if (GetForegroundWindow() == hwnd)
                self.rig.zoom(float(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA);
            return 0;
        case WM_SETCURSOR:
            if (self.dragging) {
                SetCursor(nullptr);
                return TRUE;
            }
            break;
        case WM_CAPTURECHANGED:
            if (self.dragging)
                self.rig.cancel(false);
            break;
        case WM_KILLFOCUS:
        case WM_CANCELMODE:
        case WM_ENTERSIZEMOVE:
            self.rig.cancel(false);
            break;
        case WM_NCDESTROY:
            self.rig.cancel(false);
            RemoveWindowSubclass(hwnd, receive, id);
            self.window = nullptr;
            break;
        }
        return DefSubclassProc(hwnd, msg, w, l);
    }
};

OrbitCamera::OrbitCamera() = default;
OrbitCamera::~OrbitCamera() = default;

bool OrbitCamera::attach(void *window) {
    if (!window || mouse_)
        return false;
    auto mouse = std::make_unique<Mouse>(*this);
    const auto id = reinterpret_cast<UINT_PTR>(mouse.get());
    if (!SetWindowSubclass(static_cast<HWND>(window), Mouse::receive, id, id))
        return false;
    mouse->window = static_cast<HWND>(window);
    mouse_ = std::move(mouse);
    return true;
}
void OrbitCamera::cancel(bool restorePointer) noexcept {
    if (mouse_)
        mouse_->end(restorePointer);
    remainingYaw_ = 0;
    targetPitch_ = pitch_;
    targetRadius_ = radius_;
}
void OrbitCamera::set_enabled(bool enabled) noexcept {
    enabled_ = enabled;
    if (!enabled)
        cancel(true);
}
void OrbitCamera::rotate(float dx, float dy) noexcept {
    if (!enabled_ || !math::IsFinite(dx) || !math::IsFinite(dy))
        return;
    // Smooth the outstanding motion rather than two wrapped angles. Dragging
    // through +/- pi must keep the same direction, including large flicks.
    if (math::IsFinite(remainingYaw_ + dx))
        remainingYaw_ += dx;
    targetPitch_ = std::clamp(targetPitch_ + dy, -.05f, 1.2f);
}
void OrbitCamera::zoom(float steps) noexcept {
    if (enabled_ && math::IsFinite(steps))
        targetRadius_ = std::clamp(targetRadius_ * std::exp(-.14f * std::clamp(steps, -16.f, 16.f)),
                                   18.f, 84.f);
}
void OrbitCamera::update(float dt) noexcept {
    if (!enabled_ || !math::IsFinite(dt) || dt <= 0)
        return;
    if (mouse_)
        mouse_->sample(true);
    const float blend = 1.f - std::exp(-42.f * dt);
    const float step = remainingYaw_ * blend;
    yaw_ = std::remainder(yaw_ + step, math::TwoPi);
    remainingYaw_ -= step;
    pitch_ += (targetPitch_ - pitch_) * blend;
    radius_ += (targetRadius_ - radius_) * (1.f - std::exp(-16.f * dt));
}
math::Transform OrbitCamera::transform(float aspect) const noexcept {
    // Keep the original framing at 16:9. Even on a narrow viewport the camera
    // stays above the floor and inside the parapet at radius 135.
    const float scale = math::IsFinite(aspect) && aspect > 0 ? std::max(1.f, 1.35f / aspect) : 1.f;
    const float distance = std::min(115.f, radius_ * scale);
    const float height = 9.f + std::max(0.f, 30.f - distance) * .3f;
    const auto rotation =
        math::FromAxisAngle({0, 1, 0}, yaw_) * math::FromAxisAngle({1, 0, 0}, pitch_);
    return {math::Vec3{0, height, 0} + math::Rotate(rotation, {0, 0, -distance}), rotation};
}
} // namespace shinkou::locomotion
