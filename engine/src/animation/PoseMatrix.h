#pragma once
#include "shinkou/Math.h"
#if !defined(SHINKOU_ANIMATION_SCALAR) &&                                                          \
    (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#include <emmintrin.h>
#define SHINKOU_POSE_SSE2 1
#endif
namespace shinkou::animation::detail {
// All matrices here are affine. Keep the full linear basis to preserve shear,
// non-uniform scale and reflections. Column-major, four rows per SIMD lane group.
inline math::Mat4 pose_matrix(const math::Transform &t, const math::Mat4 *parent) noexcept {
    auto m = math::Rotation(t.rotation);
    for (int row = 0; row < 3; ++row) {
        m.m[row] *= t.scale.x;
        m.m[4 + row] *= t.scale.y;
        m.m[8 + row] *= t.scale.z;
    }
    m.m[12] = t.position.x;
    m.m[13] = t.position.y;
    m.m[14] = t.position.z;
    if (!parent)
        return m;
#ifdef SHINKOU_POSE_SSE2
    static_assert(alignof(math::Mat4) >= 16);
    const auto x = _mm_load_ps(parent->m), y = _mm_load_ps(parent->m + 4),
               z = _mm_load_ps(parent->m + 8);
    for (int i = 0; i < 16; i += 4) {
        auto col =
            _mm_add_ps(_mm_mul_ps(x, _mm_set1_ps(m.m[i])), _mm_mul_ps(y, _mm_set1_ps(m.m[i + 1])));
        col = _mm_add_ps(col, _mm_mul_ps(z, _mm_set1_ps(m.m[i + 2])));
        if (i == 12)
            col = _mm_add_ps(col, _mm_load_ps(parent->m + 12));
        _mm_store_ps(m.m + i, col);
    }
    return m;
#else
    return *parent * m;
#endif
}
} // namespace shinkou::animation::detail
#undef SHINKOU_POSE_SSE2
