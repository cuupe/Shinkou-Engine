#pragma once

#include "shinkou/animation/Skinning.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <algorithm>
#include <cmath>

namespace shinkou::render {

// Input weights and palette indices have already been validated by SkinBinding.
// Position and normal are returned in character model space. The draw applies world space.
inline PbrMeshVertex deform_pbr_vertex(const PbrMeshVertex &source,
                                       const animation::SkinWeights &weights,
                                       const animation::SkinMatrix *palette) noexcept {
    if (!weights.count)
        return source;

    math::Vec4 rows[3]{};
    for (std::size_t i = 0; i < weights.count; ++i) {
        const auto &joint = palette[weights.joints[i]];
        for (int r = 0; r < 3; ++r)
            rows[r] += joint.rows[r] * weights.weights[i];
    }
    const math::Vec4 p{source.position.x, source.position.y, source.position.z, 1};
    PbrMeshVertex result = source;
    result.position = {math::Dot(rows[0], p), math::Dot(rows[1], p), math::Dot(rows[2], p)};

    // Scale the linear part before testing the determinant so changing asset units
    // does not change the singularity decision. Translation has no effect on normals.
    float scale = 0;
    for (const auto &row : rows)
        scale = std::max({scale, std::abs(row.x), std::abs(row.y), std::abs(row.z)});
    if (scale > 0 && math::IsFinite(scale)) {
        const auto linear = [scale](math::Vec4 row) {
            return math::Vec3{row.x / scale, row.y / scale, row.z / scale};
        };
        const auto a = linear(rows[0]), b = linear(rows[1]), c = linear(rows[2]);
        const auto cofactor = math::Cross(b, c);
        const float determinant = math::Dot(a, cofactor);
        if (std::abs(determinant) > 1e-8f && math::IsFinite(determinant)) {
            // Cofactor rows give det(A) A^-T. Preserve orientation for mirrored joints.
            const math::Vec3 n{math::Dot(cofactor, source.normal),
                               math::Dot(math::Cross(c, a), source.normal),
                               math::Dot(math::Cross(a, b), source.normal)};
            const float length2 = math::LengthSquared(n);
            if (length2 > 1e-20f && math::IsFinite(length2)) {
                result.normal = n * ((determinant < 0 ? -1.f : 1.f) / std::sqrt(length2));
                return result;
            }
        }
    }
    const float length2 = math::LengthSquared(source.normal);
    result.normal = length2 > 1e-20f && math::IsFinite(length2)
                        ? source.normal * (1.f / std::sqrt(length2))
                        : math::Vec3{0, 1, 0};
    return result;
}

} // namespace shinkou::render
