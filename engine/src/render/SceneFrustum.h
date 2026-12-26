#pragma once
#include "shinkou/Math.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace shinkou::render::detail {
struct ViewFrustum {
    std::array<math::Vec4, 6> planes;
    math::Vec4 roundoff;

    ViewFrustum() = default;
    explicit ViewFrustum(const math::Mat4 &matrix) noexcept {
        const auto row = [&](int i) {
            return math::Vec4{matrix(i, 0), matrix(i, 1), matrix(i, 2), matrix(i, 3)};
        };
        const auto x = row(0), y = row(1), z = row(2), w = row(3);
        // Column vectors, -w <= x,y <= w and 0 <= z <= w for all native backends.
        // The generic math frustum uses -w <= z and would miss the near plane.
        planes = {w + x, w - x, w + y, w - y, z, w - z};
        // Bound clip-space roundoff before cancellation in w-z at long view distances.
        const auto uncertainty = [&](int column) {
            return 8.0f * std::numeric_limits<float>::epsilon() *
                   std::max({std::abs(matrix(0, column)), std::abs(matrix(1, column)),
                             std::abs(matrix(2, column)), std::abs(matrix(3, column))});
        };
        roundoff = {uncertainty(0), uncertainty(1), uncertainty(2), uncertainty(3)};
    }

    bool intersects(const math::Mat4 &model, math::Vec3 localCenter, float radius) const noexcept {
        if (!math::IsAffine(model, 0.0f))
            return true;
        const auto center = math::TransformVector4(model, {localCenter.x, localCenter.y,
                                                           localCenter.z, 1.0f});
        const auto tolerance = math::Dot(roundoff, {std::abs(center.x), std::abs(center.y),
                                                     std::abs(center.z), 1.0f});
        if (!math::IsFinite(tolerance))
            return true;
        for (const auto &plane : planes) {
            const float distance = math::Dot(plane, center) + tolerance;
            if (distance >= 0)
                continue;
            // Only centers outside the plane need the projected radius r * |A^T n|.
            // This also covers nonuniform scale, reflection and parent-induced shear.
            const math::Vec3 normal{plane.x, plane.y, plane.z};
            const auto projection = [&](int column) {
                return radius * math::Dot(normal, {model(0, column), model(1, column),
                                                    model(2, column)});
            };
            const math::Vec3 extent{projection(0), projection(1), projection(2)};
            if (distance * distance > math::LengthSquared(extent))
                return false;
        }
        return true;
    }
};
} // namespace shinkou::render::detail
