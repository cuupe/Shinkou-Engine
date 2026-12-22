#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace shinkou::render {
struct DynamicResolutionSettings {
    bool enabled{false};
    float minScale{0.5f};
    float targetGpuMs{16.67f};

    bool valid(float maxScale) const noexcept {
        return minScale >= 0.25f && minScale <= 1.f && targetGpuMs >= 1.f &&
               targetGpuMs <= 100.f && (!enabled || (minScale <= maxScale && maxScale <= 1.f));
    }
};

// Delayed, already resolved pass timings. No CPU frame time or present wait.
struct GpuTimeSample {
    std::uint64_t frame{};
    std::uint64_t nanoseconds{};

    static GpuTimeSample from_passes(std::uint64_t frame,
                                     const std::vector<std::uint64_t> &passes) noexcept {
        // Both query pools hold 512 timestamps. A full pool may be truncated.
        if (passes.size() >= 256)
            return {frame, 0};
        std::uint64_t total = 0;
        for (const auto duration : passes) {
            if (duration > 1'000'000'000u - total)
                return {frame, 0};
            total += duration;
        }
        return {frame, total};
    }
};

// The caller owns the committed scale. A failed resize must not advance it.
class DynamicResolutionController {
    std::uint64_t lastFrame_{};
    double filteredMs_{};
    unsigned over_{}, under_{}, cooldown_{};

    void clear_window() noexcept {
        filteredMs_ = 0;
        over_ = under_ = 0;
    }

  public:
    float observe(GpuTimeSample sample, const DynamicResolutionSettings &settings,
                  float current, float ceiling) noexcept {
        if (!settings.enabled || !settings.valid(ceiling) || !sample.frame ||
            sample.frame <= lastFrame_)
            return current;
        if (sample.frame != lastFrame_ + 1)
            clear_window();
        lastFrame_ = sample.frame;
        if (!sample.nanoseconds || sample.nanoseconds > 1'000'000'000u) {
            clear_window();
            return current;
        }
        if (cooldown_) {
            --cooldown_;
            return current;
        }
        const double ms = sample.nanoseconds * 1e-6;
        filteredMs_ = filteredMs_ ? filteredMs_ + (ms - filteredMs_) * 0.125 : ms;
        over_ = filteredMs_ > settings.targetGpuMs * 1.08 ? over_ + 1 : 0;
        under_ = filteredMs_ < settings.targetGpuMs * 0.80 ? under_ + 1 : 0;
        if (over_ < 12 && under_ < 60)
            return current;
        const float step = over_ ? -0.0625f : 0.0625f;
        clear_window();
        const auto next = std::clamp(current + step, settings.minScale, ceiling);
        if (next != current)
            cooldown_ = 30;
        return next;
    }
};
} // namespace shinkou::render
