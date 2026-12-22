#include "shinkou/render/SkinDeformation.h"
#include <cmath>
#include <cstdio>
#include <limits>

namespace {
using shinkou::animation::SkinMatrix;
using shinkou::math::Vec3;

bool close(Vec3 a, Vec3 b) {
    return shinkou::math::LengthSquared(a - b) <= 1e-10f;
}

SkinMatrix diagonal(float x, float y, float z) {
    return {{{x, 0, 0, 0}, {0, y, 0, 0}, {0, 0, z, 0}}};
}
} // namespace

int main() {
    using shinkou::animation::SkinWeights;
    using shinkou::render::deform_pbr_vertex;
    using shinkou::render::PbrMeshVertex;

    const PbrMeshVertex source{{2, -1, 3}, {.25f, .75f}, {1, 2, 3}};
    SkinMatrix palette[8]{};
    SkinWeights weights;
    const auto unchanged = deform_pbr_vertex(source, weights, palette);
    if (!close(unchanged.position, source.position) || !close(unchanged.normal, source.normal) ||
        unchanged.uv.x != source.uv.x || unchanged.uv.y != source.uv.y)
        return 1;

    // The blended linear part has rows (2,1,0), (0,3,0), (0,0,-1).
    // Solve A^T n = (1,2,3) to obtain (0.5,0.5,-3) before normalization.
    palette[2] = {{{1, 0, 0, 4}, {0, 1, 0, -2}, {0, 0, 1, 0}}};
    palette[6] = {{{3, 2, 0, 0}, {0, 5, 0, 6}, {0, 0, -3, 2}}};
    weights = {{2, 6}, {.5f, .5f}, 2};
    const auto mixed = deform_pbr_vertex(source, weights, palette);
    if (!close(mixed.position, {5, -1, -2}) ||
        !close(mixed.normal, Vec3{1, 1, -6} * (1.f / std::sqrt(38.f))) ||
        mixed.uv.x != source.uv.x || mixed.uv.y != source.uv.y)
        return 2;

    weights.count = 8;
    for (unsigned i = 0; i < 8; ++i) {
        weights.joints[i] = static_cast<shinkou::animation::BoneIndex>(7 - i);
        weights.weights[i] = .125f;
        palette[i] = diagonal(1, 1, 1);
        palette[i].rows[0].w = static_cast<float>(i);
    }
    if (!close(deform_pbr_vertex(source, weights, palette).position, {5.5f, -1, 3}))
        return 3;

    weights = {{0}, {1}, 1};
    for (float scale : {1e-30f, 1.f, 1e30f}) {
        palette[0] = diagonal(2 * scale, -3 * scale, 4 * scale);
        const auto vertex = deform_pbr_vertex(source, weights, palette);
        if (!close(vertex.normal, Vec3{6, -8, 9} * (1.f / std::sqrt(181.f))))
            return 4;
    }
    palette[0] = diagonal(1, 1, 1e-9f);
    const auto nearSingular = deform_pbr_vertex(source, weights, palette);
    if (!close(nearSingular.normal, source.normal * (1.f / std::sqrt(14.f))))
        return 5;
    palette[0] = diagonal(1, 1, 1e-7f);
    if (!close(deform_pbr_vertex(source, weights, palette).normal, {0, 0, 1}))
        return 6;
    // Opposing rotations can produce a singular blend even for valid joints.
    weights = {{0, 1}, {.5f, .5f}, 2};
    palette[0] = diagonal(1, 1, 1);
    palette[1] = diagonal(-1, -1, 1);
    auto degenerate = source;
    degenerate.normal = {};
    if (!close(deform_pbr_vertex(degenerate, weights, palette).normal, {0, 1, 0}))
        return 7;
    degenerate.normal.x = std::numeric_limits<float>::quiet_NaN();
    if (!close(deform_pbr_vertex(degenerate, weights, palette).normal, {0, 1, 0}))
        return 8;
    std::puts("Skin deformation tests passed");
    return 0;
}
