#include "shinkou/render/DynamicResolution.h"
#include <cstdio>
#include <limits>

using namespace shinkou::render;

int main() {
    DynamicResolutionSettings settings{true, .625f, 16.f};
    if (!settings.valid(1.f) || settings.valid(.5f) || settings.valid(1.5f) ||
        settings.valid(std::numeric_limits<float>::quiet_NaN()))
        return 1;
    if (GpuTimeSample::from_passes(1, {3, 9}).nanoseconds != 12 ||
        GpuTimeSample::from_passes(2, {1, UINT64_MAX}).nanoseconds ||
        GpuTimeSample::from_passes(3, std::vector<std::uint64_t>(256, 1)).nanoseconds)
        return 2;
    DynamicResolutionController controller;
    float scale = 1.f;
    std::uint64_t frame = 0;
    const auto feed = [&](int count, std::uint64_t ns) {
        while (count-- > 0)
            scale = controller.observe({++frame, ns}, settings, scale, 1.f);
        return scale;
    };
    // Isolated spikes, missing queries and a repeated sample cannot trigger a resize.
    feed(10, 25'000'000);
    feed(1, 0);
    feed(11, 25'000'000);
    for (int i = 0; i < 100; ++i)
        scale = controller.observe({frame, 25'000'000}, settings, scale, 1.f);
    if (scale != 1.f || feed(1, 25'000'000) != .9375f)
        return 3;
    if (feed(30 + 59, 8'000'000) != .9375f || feed(1, 8'000'000) != 1.f)
        return 4;
    if (feed(600, 25'000'000) != settings.minScale || feed(100, 16'000'000) != settings.minScale)
        return 5;
    if (feed(900, 8'000'000) != 1.f || feed(100, 16'000'000) != 1.f)
        return 6;
    controller = {};
    if (feed(60, 8'000'000) != 1.f || feed(12, 25'000'000) != .9375f)
        return 8;
    settings.enabled = false;
    if (feed(200, 50'000'000) != .9375f)
        return 7;
    std::puts("Dynamic resolution tests passed");
}
