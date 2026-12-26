#pragma once

#include "shinkou/Math.h"
#include <cstddef>
#include <cstring>
#include <type_traits>

#if defined(__AVX2__) || defined(_M_AVX2)
#include <immintrin.h>
#define SHINKOU_MATH_HAS_AVX2 1
#else
#define SHINKOU_MATH_HAS_AVX2 0
#endif

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define SHINKOU_MATH_HAS_SSE2 1
#else
#define SHINKOU_MATH_HAS_SSE2 0
#endif

#if defined(_MSC_VER)
#define SHINKOU_MATH_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define SHINKOU_MATH_NOINLINE __attribute__((noinline))
#else
#define SHINKOU_MATH_NOINLINE
#endif

namespace shinkou::math {

inline constexpr bool SimdAvailable() noexcept {
    return SHINKOU_MATH_HAS_SSE2 != 0;
}
inline constexpr bool Avx2Available() noexcept {
    return SHINKOU_MATH_HAS_AVX2 != 0;
}

struct Vec3SoaConstView {
    const float *x{nullptr};
    const float *y{nullptr};
    const float *z{nullptr};
    std::size_t count{0};
    bool valid() const noexcept {
        return x != nullptr && y != nullptr && z != nullptr;
    }
};

struct Vec3SoaView {
    float *x{nullptr};
    float *y{nullptr};
    float *z{nullptr};
    std::size_t count{0};
    bool valid() const noexcept {
        return x != nullptr && y != nullptr && z != nullptr;
    }
};

namespace detail {
// A tiny projective coefficient can still matter at large coordinates. Use
// the affine kernel only when the bottom row is exactly [0, 0, 0, 1].
inline bool constant_unit_w(const Mat4 &m) noexcept {
    return m.m[3] == 0 && m.m[7] == 0 && m.m[11] == 0 && m.m[15] == 1;
}

#if SHINKOU_MATH_HAS_SSE2
struct Coordinates4 {
    __m128 x, y, z;
};

inline Coordinates4 load_four(const Vec3 *points, std::size_t i) noexcept {
    // Four packed Vec3s occupy exactly three registers. memcpy preserves
    // object aliasing and handles a source with only float alignment.
    static_assert(sizeof(Vec3) == 3 * sizeof(float) && std::is_trivially_copyable_v<Vec3>);
    const auto *data = reinterpret_cast<const unsigned char *>(points + i);
    __m128 a, b, c;
    std::memcpy(&a, data, sizeof(a));
    std::memcpy(&b, data + 16, sizeof(b));
    std::memcpy(&c, data + 32, sizeof(c));
    const auto ab = _mm_shuffle_ps(a, b, _MM_SHUFFLE(1, 0, 2, 1)); // y0 z0 y1 z1
    const auto bc = _mm_shuffle_ps(b, c, _MM_SHUFFLE(2, 1, 3, 2)); // x2 y2 x3 y3
    return {_mm_shuffle_ps(a, bc, _MM_SHUFFLE(2, 0, 3, 0)),
            _mm_shuffle_ps(ab, bc, _MM_SHUFFLE(3, 1, 2, 0)),
            _mm_shuffle_ps(ab, c, _MM_SHUFFLE(3, 0, 3, 1))};
}

inline void store_four(Vec3 *points, std::size_t i, Coordinates4 p) noexcept {
    const auto xy = _mm_shuffle_ps(p.x, p.y, _MM_SHUFFLE(2, 0, 2, 0)); // x0 x2 y0 y2
    const auto zx = _mm_shuffle_ps(p.z, p.x, _MM_SHUFFLE(3, 1, 2, 0)); // z0 z2 x1 x3
    const auto yz = _mm_shuffle_ps(p.y, p.z, _MM_SHUFFLE(3, 1, 3, 1)); // y1 y3 z1 z3
    const auto a = _mm_shuffle_ps(xy, zx, _MM_SHUFFLE(2, 0, 2, 0));
    const auto b = _mm_shuffle_ps(yz, xy, _MM_SHUFFLE(3, 1, 2, 0));
    const auto c = _mm_shuffle_ps(zx, yz, _MM_SHUFFLE(3, 1, 3, 1));
    auto *data = reinterpret_cast<unsigned char *>(points + i);
    std::memcpy(data, &a, sizeof(a));
    std::memcpy(data + 16, &b, sizeof(b));
    std::memcpy(data + 32, &c, sizeof(c));
}

inline Coordinates4 load_four(Vec3SoaConstView points, std::size_t i) noexcept {
    return {_mm_loadu_ps(points.x + i), _mm_loadu_ps(points.y + i), _mm_loadu_ps(points.z + i)};
}

inline void store_four(Vec3SoaView points, std::size_t i, Coordinates4 p) noexcept {
    _mm_storeu_ps(points.x + i, p.x);
    _mm_storeu_ps(points.y + i, p.y);
    _mm_storeu_ps(points.z + i, p.z);
}

enum class TransformMode { Direction, Affine, Projective };

template <TransformMode Mode, class Input, class Output>
inline void transform_four_wide(const Mat4 &matrix, Input input, Output output,
                                std::size_t end) noexcept {
    const Mat4 m = matrix;
    for (std::size_t i = 0; i < end; i += 4) {
        const auto p = load_four(input, i);
        const auto row = [&](int r) {
            const auto xy = _mm_add_ps(_mm_mul_ps(p.x, _mm_set1_ps(m.m[r])),
                                       _mm_mul_ps(p.y, _mm_set1_ps(m.m[r + 4])));
            const auto xyz = _mm_add_ps(xy, _mm_mul_ps(p.z, _mm_set1_ps(m.m[r + 8])));
            if constexpr (Mode == TransformMode::Direction)
                return xyz;
            return _mm_add_ps(xyz, _mm_set1_ps(m.m[r + 12]));
        };
        Coordinates4 result{row(0), row(1), row(2)};
        if constexpr (Mode == TransformMode::Projective) {
            const auto w = row(3);
            const auto one = _mm_set1_ps(1.0f);
            const auto valid = _mm_cmpgt_ps(_mm_andnot_ps(_mm_set1_ps(-0.f), w),
                                            _mm_set1_ps(Epsilon));
            const auto safe = _mm_or_ps(_mm_and_ps(valid, w), _mm_andnot_ps(valid, one));
            const auto inverseW = _mm_div_ps(one, safe);
            result.x = _mm_mul_ps(result.x, inverseW);
            result.y = _mm_mul_ps(result.y, inverseW);
            result.z = _mm_mul_ps(result.z, inverseW);
        }
        store_four(output, i, result);
    }
}

template <class Input, class Output>
inline std::size_t transform_points_sse(const Mat4 &matrix, Input input, Output output,
                                        std::size_t count) noexcept {
    const auto end = count / 4 * 4;
    if (constant_unit_w(matrix))
        transform_four_wide<TransformMode::Affine>(matrix, input, output, end);
    else
        transform_four_wide<TransformMode::Projective>(matrix, input, output, end);
    return end;
}
#endif
} // namespace detail

// Exact in-place input/output is safe. Each batch loads all coordinates before
// writing any of them. Other overlapping ranges are unsupported.
inline void TransformPointsSimd(const Mat4 &matrix, ConstArrayView<Vec3> input,
                                ArrayView<Vec3> output) noexcept {
    if (input.size() != output.size())
        return;
    std::size_t index = 0;
#if SHINKOU_MATH_HAS_SSE2
    index = detail::transform_points_sse(matrix, input.data(), output.data(), input.size());
#endif
    for (; index < input.size(); ++index)
        output[index] = TransformPoint(matrix, input[index]);
}

inline void TransformVectorsSimd(const Mat4 &matrix, ConstArrayView<Vec3> input,
                                 ArrayView<Vec3> output) noexcept {
    if (input.size() != output.size())
        return;
    std::size_t index = 0;
#if SHINKOU_MATH_HAS_SSE2
    index = input.size() / 4 * 4;
    detail::transform_four_wide<detail::TransformMode::Direction>(
        matrix, input.data(), output.data(), index);
#endif
    for (; index < input.size(); ++index)
        output[index] = TransformVector(matrix, input[index]);
}

inline void LerpSimd(ConstArrayView<Vec3> a, ConstArrayView<Vec3> b, ArrayView<Vec3> output,
                     float weight) noexcept {
    if (a.size() != b.size() || a.size() != output.size())
        return;
#if SHINKOU_MATH_HAS_SSE2
    const __m128 t = _mm_set1_ps(weight);
    const __m128 oneMinusT = _mm_set1_ps(1.0f - weight);
    const std::size_t simdCount = a.size() / 4 * 4;
    for (std::size_t index = 0; index < simdCount; index += 4) {
        const Vec3 &a0 = a[index + 0];
        const Vec3 &a1 = a[index + 1];
        const Vec3 &a2 = a[index + 2];
        const Vec3 &a3 = a[index + 3];
        const Vec3 &b0 = b[index + 0];
        const Vec3 &b1 = b[index + 1];
        const Vec3 &b2 = b[index + 2];
        const Vec3 &b3 = b[index + 3];
        const __m128 ax = _mm_set_ps(a3.x, a2.x, a1.x, a0.x),
                     ay = _mm_set_ps(a3.y, a2.y, a1.y, a0.y),
                     az = _mm_set_ps(a3.z, a2.z, a1.z, a0.z);
        const __m128 bx = _mm_set_ps(b3.x, b2.x, b1.x, b0.x),
                     by = _mm_set_ps(b3.y, b2.y, b1.y, b0.y),
                     bz = _mm_set_ps(b3.z, b2.z, b1.z, b0.z);
        const __m128 x = _mm_add_ps(_mm_mul_ps(ax, oneMinusT), _mm_mul_ps(bx, t));
        const __m128 y = _mm_add_ps(_mm_mul_ps(ay, oneMinusT), _mm_mul_ps(by, t));
        const __m128 z = _mm_add_ps(_mm_mul_ps(az, oneMinusT), _mm_mul_ps(bz, t));
        alignas(16) float xValues[4];
        alignas(16) float yValues[4];
        alignas(16) float zValues[4];
        _mm_storeu_ps(xValues, x);
        _mm_storeu_ps(yValues, y);
        _mm_storeu_ps(zValues, z);
        for (std::size_t lane = 0; lane < 4; ++lane)
            output[index + lane] = {xValues[lane], yValues[lane], zValues[lane]};
    }
    for (std::size_t index = simdCount; index < a.size(); ++index)
        output[index] = Lerp(a[index], b[index], weight);
#else
    for (std::size_t index = 0; index < a.size(); ++index)
        output[index] = Lerp(a[index], b[index], weight);
#endif
}

inline SHINKOU_MATH_NOINLINE void TransformPointsSoaSimd(const Mat4 &matrix, Vec3SoaConstView input,
                                                         Vec3SoaView output) noexcept {
    if (!input.valid() || !output.valid() || input.count != output.count)
        return;
    std::size_t index = 0;
#if SHINKOU_MATH_HAS_AVX2 && !defined(__MINGW32__)
    const Mat4 m = matrix;
    const bool affine = detail::constant_unit_w(m);
    const auto end = input.count / 8 * 8;
    for (; index < end; index += 8) {
        const auto x = _mm256_loadu_ps(input.x + index);
        const auto y = _mm256_loadu_ps(input.y + index);
        const auto z = _mm256_loadu_ps(input.z + index);
        const auto row = [&](int r) {
            const auto xy = _mm256_add_ps(_mm256_mul_ps(x, _mm256_set1_ps(m.m[r])),
                                          _mm256_mul_ps(y, _mm256_set1_ps(m.m[r + 4])));
            const auto xyz = _mm256_add_ps(xy, _mm256_mul_ps(z, _mm256_set1_ps(m.m[r + 8])));
            return _mm256_add_ps(xyz, _mm256_set1_ps(m.m[r + 12]));
        };
        auto resultX = row(0), resultY = row(1), resultZ = row(2);
        if (!affine) {
            const auto w = row(3);
            const auto one = _mm256_set1_ps(1.0f);
            const auto valid = _mm256_cmp_ps(_mm256_andnot_ps(_mm256_set1_ps(-0.f), w),
                                             _mm256_set1_ps(Epsilon), _CMP_GT_OQ);
            const auto inverseW = _mm256_div_ps(one, _mm256_blendv_ps(one, w, valid));
            resultX = _mm256_mul_ps(resultX, inverseW);
            resultY = _mm256_mul_ps(resultY, inverseW);
            resultZ = _mm256_mul_ps(resultZ, inverseW);
        }
        _mm256_storeu_ps(output.x + index, resultX);
        _mm256_storeu_ps(output.y + index, resultY);
        _mm256_storeu_ps(output.z + index, resultZ);
    }
#elif SHINKOU_MATH_HAS_SSE2
    index = detail::transform_points_sse(matrix, input, output, input.count);
#endif
    for (; index < input.count; ++index) {
        const Vec3 point = TransformPoint(matrix, {input.x[index], input.y[index], input.z[index]});
        output.x[index] = point.x;
        output.y[index] = point.y;
        output.z[index] = point.z;
    }
}

inline SHINKOU_MATH_NOINLINE void LerpSoaSimd(Vec3SoaConstView a, Vec3SoaConstView b,
                                              Vec3SoaView output, float weight) noexcept {
    if (!a.valid() || !b.valid() || !output.valid() || a.count != b.count ||
        a.count != output.count)
        return;
#if SHINKOU_MATH_HAS_AVX2 && !defined(__MINGW32__)
    const __m256 t = _mm256_set1_ps(weight), oneMinusT = _mm256_set1_ps(1.0f - weight);
    const std::size_t vectorCount = a.count / 8 * 8;
    for (std::size_t index = 0; index < vectorCount; index += 8) {
        _mm256_storeu_ps(output.x + index,
                         _mm256_add_ps(_mm256_mul_ps(_mm256_loadu_ps(a.x + index), oneMinusT),
                                       _mm256_mul_ps(_mm256_loadu_ps(b.x + index), t)));
        _mm256_storeu_ps(output.y + index,
                         _mm256_add_ps(_mm256_mul_ps(_mm256_loadu_ps(a.y + index), oneMinusT),
                                       _mm256_mul_ps(_mm256_loadu_ps(b.y + index), t)));
        _mm256_storeu_ps(output.z + index,
                         _mm256_add_ps(_mm256_mul_ps(_mm256_loadu_ps(a.z + index), oneMinusT),
                                       _mm256_mul_ps(_mm256_loadu_ps(b.z + index), t)));
    }
    for (std::size_t index = vectorCount; index < a.count; ++index) {
        output.x[index] = a.x[index] + (b.x[index] - a.x[index]) * weight;
        output.y[index] = a.y[index] + (b.y[index] - a.y[index]) * weight;
        output.z[index] = a.z[index] + (b.z[index] - a.z[index]) * weight;
    }
#elif SHINKOU_MATH_HAS_SSE2
    const __m128 t = _mm_set1_ps(weight), oneMinusT = _mm_set1_ps(1.0f - weight);
    const std::size_t vectorCount = a.count / 4 * 4;
    for (std::size_t index = 0; index < vectorCount; index += 4) {
        _mm_storeu_ps(output.x + index, _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(a.x + index), oneMinusT),
                                                   _mm_mul_ps(_mm_loadu_ps(b.x + index), t)));
        _mm_storeu_ps(output.y + index, _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(a.y + index), oneMinusT),
                                                   _mm_mul_ps(_mm_loadu_ps(b.y + index), t)));
        _mm_storeu_ps(output.z + index, _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(a.z + index), oneMinusT),
                                                   _mm_mul_ps(_mm_loadu_ps(b.z + index), t)));
    }
    for (std::size_t index = vectorCount; index < a.count; ++index) {
        output.x[index] = a.x[index] + (b.x[index] - a.x[index]) * weight;
        output.y[index] = a.y[index] + (b.y[index] - a.y[index]) * weight;
        output.z[index] = a.z[index] + (b.z[index] - a.z[index]) * weight;
    }
#else
    for (std::size_t index = 0; index < a.count; ++index) {
        output.x[index] = a.x[index] + (b.x[index] - a.x[index]) * weight;
        output.y[index] = a.y[index] + (b.y[index] - a.y[index]) * weight;
        output.z[index] = a.z[index] + (b.z[index] - a.z[index]) * weight;
    }
#endif
}

} // namespace shinkou::math

#undef SHINKOU_MATH_HAS_SSE2
#undef SHINKOU_MATH_HAS_AVX2
#undef SHINKOU_MATH_NOINLINE
