#include "shinkou/MathParallel.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <vector>

namespace {
using namespace shinkou::math;
using Clock = std::chrono::steady_clock;

template <class Transform, class Read>
bool measure(const char *name, const std::vector<Vec3> &reference, Transform transform, Read read) {
    std::array<double, 21> durations{};
    volatile float sample = 0;
    for (int i = -3; i < static_cast<int>(durations.size()); ++i) {
        const auto begin = Clock::now();
        transform();
        const auto elapsed = std::chrono::duration<double>(Clock::now() - begin).count();
        if (i >= 0)
            durations[i] = elapsed;
        sample = read((i + 3) * 521u % reference.size()).x;
    }
    (void)sample;
    std::sort(durations.begin(), durations.end());
    const auto median = durations[durations.size() / 2];
    float maxError = 0;
    for (std::size_t i = 0; i < reference.size(); ++i) {
        const auto result = read(i);
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(result[axis]))
                return false;
            const float expected = reference[i][axis];
            maxError = std::max(maxError, std::abs(result[axis] - expected) /
                                              std::max(1.0f, std::abs(expected)));
        }
    }
    std::cout << "  " << name << " Mpoints/s=" << reference.size() / median / 1.0e6
              << " max_scaled_error=" << maxError << '\n';
    return maxError <= 1.0e-5f;
}

bool run(ParallelExecutor &executor, std::size_t count, const Mat4 &matrix) {
    std::vector<Vec3> input(count), output(count), reference(count);
    std::vector<float> x(count), y(count), z(count), ox(count), oy(count), oz(count);
    for (std::size_t i = 0; i < count; ++i) {
        x[i] = static_cast<float>(i & 1023u);
        y[i] = static_cast<float>(i & 63u) - 32;
        z[i] = static_cast<float>(i & 127u) + 1;
        input[i] = {x[i], y[i], z[i]};
        reference[i] = TransformPoint(matrix, input[i]);
    }
    const ConstArrayView<Vec3> source{input.data(), count};
    const ArrayView<Vec3> target{output.data(), count};
    const Vec3SoaConstView soaSource{x.data(), y.data(), z.data(), count};
    const Vec3SoaView soaTarget{ox.data(), oy.data(), oz.data(), count};
    auto read = [&](std::size_t i) { return output[i]; };
    auto readSoa = [&](std::size_t i) { return Vec3{ox[i], oy[i], oz[i]}; };
    std::cout << "points=" << count << " affine=" << IsAffine(matrix, 0.0f) << '\n';
    return measure("scalar", reference, [&] {
               for (std::size_t i = 0; i < count; ++i)
                   output[i] = TransformPoint(matrix, input[i]);
           }, read) &&
           measure("simd", reference, [&] { TransformPointsSimd(matrix, source, target); }, read) &&
           measure("parallel", reference, [&] {
               ParallelTransformPoints(executor, matrix, source, target);
           }, read) &&
           measure("simd SoA", reference, [&] {
               TransformPointsSoaSimd(matrix, soaSource, soaTarget);
           }, readSoa) &&
           measure("parallel SoA", reference, [&] {
               ParallelTransformPointsSoa(executor, matrix, soaSource, soaTarget);
           }, readSoa);
}
} // namespace

int main() {
    ParallelExecutor executor;
    std::cout << "simd=" << SimdAvailable() << " workers=" << executor.worker_count()
              << " samples=21\n";
    const Mat4 affine =
        TransformMatrix({{2, -1, 3}, FromAxisAngle({0, 1, 0}, Pi * 0.25f), {2, 1, 0.5f}});
    const auto projection = Perspective(Pi / 3, 16.0f / 9.0f, 0.1f, 1024);
    for (auto count : {16387u, 1048579u})
        if (!run(executor, count, affine) || !run(executor, count, projection))
            return 1;
    return 0;
}
