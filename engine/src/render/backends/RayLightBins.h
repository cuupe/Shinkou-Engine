#pragma once
#include "shinkou/render/RenderScene.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace shinkou::render::ray_detail {
// Reflections can hit points outside the camera frustum. Intersect three
// independent world-space slab masks there, then retain the exact range,
// cone and visibility tests in DxrLighting.hlsl. No list can overflow.
struct RayLightBins {
    static constexpr unsigned bins = 64, threshold = 32, limit = 256;
    using Mask = std::array<std::uint32_t, limit / 32>;
    static void append(std::vector<GpuLightData> &lights) {
        if (lights.size() < threshold || lights.size() > limit)
            return;
        const unsigned count = static_cast<unsigned>(lights.size());
        // Root SRVs don't carry a length. Always emit the tag for this count
        // range, with zero scale for dense or numerically unsafe data.
        lights.emplace_back();
        float lo[3]{}, hi[3]{}, scale[3]{};
        bool any = false;
        for (unsigned i = 0; i < count; ++i) {
            const auto &light = lights[i];
            if (light.position[3] < .5f)
                continue;
            const float r = light.parameters[0];
            if (!std::isfinite(r) || r < .001f || r > 1.e15f)
                return;
            for (unsigned a = 0; a < 3; ++a) {
                const float p = light.position[a];
                if (!std::isfinite(p))
                    return;
                lo[a] = any ? std::min(lo[a], p - r) : p - r;
                hi[a] = any ? std::max(hi[a], p + r) : p + r;
            }
            any = true;
        }
        if (!any)
            return;
        for (unsigned a = 0; a < 3; ++a) {
            const float span = hi[a] - lo[a];
            // A complete guard slab on both sides must cover float roundoff,
            // including the GPU's fused multiply and sphere range comparison.
            const float magnitude = std::max(std::abs(lo[a]), std::abs(hi[a]));
            if (!std::isfinite(span) || !(span > bins * 32 * std::numeric_limits<float>::epsilon() * magnitude))
                return;
            scale[a] = bins / span;
            if (!std::isfinite(scale[a]))
                return;
        }
        std::array<Mask, 3 * bins> masks{};
        unsigned occupied = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto &light = lights[i];
            for (unsigned a = 0; a < 3; ++a) {
                unsigned first = 0, last = bins - 1;
                if (light.position[3] >= .5f) {
                    const float p = light.position[a], r = light.parameters[0];
                    const auto cell = [&](float x) {
                        return unsigned(std::clamp((x - lo[a]) * scale[a], 0.f, float(bins - 1)));
                    };
                    first = std::max(1u, cell(p - r)) - 1;
                    last = std::min(bins - 1, cell(p + r) + 1);
                }
                occupied += last - first + 1;
                for (unsigned j = first; j <= last; ++j)
                    masks[a * bins + j][i / 32] |= 1u << (i % 32);
            }
        }
        if (occupied >= 3 * bins * count * 4 / 5)
            return;
        lights.resize(count + 1 + masks.size());
        auto &tag = lights[count];
        std::copy_n(lo, 3, tag.position);
        std::copy_n(scale, 3, tag.direction);
        for (unsigned i = 0; i < masks.size(); ++i) {
            auto &record = lights[count + 1 + i];
            // Raw words, never interpreted arithmetically as floats. Each
            // axis needs two 16-byte loads instead of four converted loads.
            static_assert(sizeof(Mask) == sizeof(record.position) + sizeof(record.direction));
            std::memcpy(static_cast<void *>(&record), masks[i].data(), sizeof(Mask));
        }
    }
};
} // namespace shinkou::render::ray_detail
