#pragma once
#include "shinkou/render/RenderTypes.h"
#include <mutex>
#include <vector>

namespace shinkou::render::detail {
// Immutable after publication. This stream never refers to a ray scene,
// device allocation or ECS page, even while a copied scene is in flight.
struct StaticCasterStream {
    struct Run {
        MeshDraw draw;
        ResourceHandle surface;
        unsigned views;
        std::uint32_t first, count;
    };
    std::vector<math::Vec4> translations;
    std::vector<Run> runs;

    mutable std::once_flag expanded;
    mutable std::vector<MeshDraw> draws;
    mutable std::vector<ResourceHandle> materials;
    mutable std::vector<math::Vec4> bounds;

    void materialize() const {
        std::call_once(expanded, [&] {
            // A failed allocation leaves call_once retryable. Do not append
            // a second copy of partially expanded ranges on a retry.
            draws.clear();
            materials.clear();
            draws.reserve(translations.size());
            materials.reserve(translations.size());
            // Compact runs always carry explicit tile masks, never the
            // sentinel that would require a conservative world-space sphere.
            bounds.resize(translations.size());
            for (const auto &run : runs) {
                materials.insert(materials.end(), run.count, run.surface);
                for (std::uint32_t i = 0; i < run.count; ++i) {
                    const auto &t = translations[run.first + i];
                    auto &draw = draws.emplace_back(run.draw);
                    draw.transform.m[12] = t.x;
                    draw.transform.m[13] = t.y;
                    draw.transform.m[14] = t.z;
                }
            }
        });
    }
};
} // namespace shinkou::render::detail
