#pragma once

namespace shinkou::platform {

class Window;

// Local to the calling thread. Request latency-sensitive scheduling only
// while producing frames, preserving explicit host scheduling policies.
// Unsupported systems keep their normal scheduling.
class FrameThreadScope final {
  public:
    FrameThreadScope() = default;
    ~FrameThreadScope() noexcept;
    FrameThreadScope(const FrameThreadScope &) = delete;
    FrameThreadScope &operator=(const FrameThreadScope &) = delete;

    // For windowed loops. Release the hint when minimized or unfocused.
    void update(const Window &window) noexcept;
    // For custom loops with their own pause/focus checks or offscreen playback.
    void set_active(bool active) noexcept;

  private:
    bool active_{};
    bool changed_{};
};

} // namespace shinkou::platform
