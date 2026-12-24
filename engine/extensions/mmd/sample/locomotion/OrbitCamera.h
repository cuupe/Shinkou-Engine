#pragma once
#include "shinkou/Math.h"
#include <memory>

namespace shinkou::locomotion {
// The rig works without a window. Attaching only supplies relative mouse input.
class OrbitCamera {
    struct Mouse;
    std::unique_ptr<Mouse> mouse_;
    float yaw_{}, remainingYaw_{};
    float pitch_{.235f}, targetPitch_{pitch_};
    float radius_{44.f}, targetRadius_{radius_};
    bool enabled_{true};

    void cancel(bool restorePointer) noexcept;

  public:
    OrbitCamera();
    ~OrbitCamera();
    OrbitCamera(const OrbitCamera &) = delete;
    OrbitCamera &operator=(const OrbitCamera &) = delete;

    bool attach(void *window);
    void set_enabled(bool enabled) noexcept;
    void rotate(float yawRadians, float pitchRadians) noexcept;
    void zoom(float wheelSteps) noexcept;
    void update(float seconds) noexcept;
    float yaw() const noexcept {
        return yaw_;
    }
    math::Transform transform(float aspect) const noexcept;
};
} // namespace shinkou::locomotion
