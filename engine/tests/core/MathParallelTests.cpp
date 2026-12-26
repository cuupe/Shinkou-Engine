#include "shinkou/MathGeometry.h"
#include "shinkou/MathParallel.h"
#include <atomic>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace {
bool near(float lhs, float rhs, float epsilon = 0.001f) { return std::abs(lhs - rhs) <= epsilon; }

using namespace shinkou::math;

bool matches(Vec3 value, Vec3 expected) {
    for (int axis = 0; axis < 3; ++axis) {
        const float a = value[axis], b = expected[axis];
        if (a == b || (std::isnan(a) && std::isnan(b)))
            continue;
        if (!std::isfinite(a) || !std::isfinite(b) ||
            std::abs(a - b) > 1.0e-5f * std::max(1.0f, std::abs(b)))
            return false;
    }
    return true;
}

bool check_batch(ParallelExecutor &executor, const Mat4 &matrix, std::size_t n,
                 std::size_t grain) {
    // Offset by one element so the SIMD input and output can be unaligned.
    const Vec3 guard{-7, 13, 42};
    std::vector<Vec3> input(n + 2, guard), output(n + 2, guard);
    std::vector<float> x(n + 2, guard.x), y(n + 2, guard.y), z(n + 2, guard.z);
    for (std::size_t i = 1; i <= n; ++i) {
        input[i] = {float(i) * .25f, 3 - float(i), float(i % 31) - 7};
        if (i == 1)
            input[i] = {1.0e8f, 1.0e-30f, 0};
        if (i == 2 || i == 3)
            input[i].z = i == 2 ? Epsilon : -Epsilon;
        if (i == 4)
            input[i].z = std::nextafter(Epsilon, 1.0f);
        if (i == 5)
            input[i].x = std::numeric_limits<float>::infinity();
        if (i == 6)
            input[i].y = std::numeric_limits<float>::quiet_NaN();
        x[i] = input[i].x;
        y[i] = input[i].y;
        z[i] = input[i].z;
    }
    auto inPlace = input;
    const ConstArrayView<Vec3> source{input.data() + 1, n};
    const ArrayView<Vec3> destination{output.data() + 1, n};
    const Vec3SoaConstView soa{x.data() + 1, y.data() + 1, z.data() + 1, n};
    const Vec3SoaView soaTarget{x.data() + 1, y.data() + 1, z.data() + 1, n};
    TransformPointsSimd(matrix, source, destination);
    ParallelTransformPoints(executor, matrix, {inPlace.data() + 1, n}, {inPlace.data() + 1, n},
                            grain);
    ParallelTransformPointsSoa(executor, matrix, soa, soaTarget, grain);
    for (std::size_t i = 0; i < n + 2; ++i) {
        const auto expected = i && i <= n ? TransformPoint(matrix, input[i]) : guard;
        if (!matches(output[i], expected) || !matches(inPlace[i], expected) ||
            !matches({x[i], y[i], z[i]}, expected))
            return false;
    }
    ParallelTransformVectors(executor, matrix, source, destination, grain);
    for (std::size_t i = 0; i < n + 2; ++i) {
        const auto expected = i && i <= n ? TransformVector(matrix, input[i]) : guard;
        if (!matches(output[i], expected))
            return false;
    }
    return true;
}

bool check_transform_ranges(ParallelExecutor &executor) {
    const auto affine = TransformMatrix({{2, -5, 7}, FromAxisAngle({1, 2, 3}, .7f), {-2, 3, .5f}});
    auto almostAffine = affine;
    almostAffine.m[3] = 1.0e-7f;
    auto invalid = affine;
    invalid.m[15] = std::numeric_limits<float>::quiet_NaN();
    for (const auto &m : {affine, almostAffine, Perspective(1, 1, .01f, 200), Mat4{}, invalid}) {
        for (std::size_t n = 0; n <= 19; ++n)
            if (!check_batch(executor, m, n, 9))
                return false;
        if (!check_batch(executor, m, 32771, 0) || !check_batch(executor, m, 257, 33))
            return false;
    }
    // The tiny projective coefficient changes W to 11 at this scale.
    auto projective = Mat4::Identity();
    projective.m[3] = 1.0e-7f;
    if (!matches(TransformPoint(projective, {1.0e8f, 11, 22}), {1.0e8f / 11, 1, 2}))
        return false;
    Vec3 sentinel{11, 22, 33};
    ParallelTransformPoints(executor, affine, {}, {});
    ParallelTransformPoints(executor, affine, {}, {&sentinel, 1});
    ParallelTransformPointsSoa(executor, affine, {}, {&sentinel.x, &sentinel.y, &sentinel.z, 1});
    if (!matches(sentinel, {11, 22, 33}))
        return false;
    std::atomic<int> ranges{0};
    std::vector<unsigned> hits(41);
    const auto track = [&](std::size_t begin, std::size_t end) {
        ++ranges;
        for (auto i = begin; i < end; ++i)
            ++hits.at(i);
    };
    executor.for_each_range(0, track, 8);
    executor.for_each_range(hits.size(), track, 8);
    return ranges.load() == 6 && std::all_of(hits.begin(), hits.end(), [](auto h) { return h == 1; });
}
}

int main() {
    using namespace shinkou::math;
    static_assert(std::is_trivially_copyable_v<Vec3>);
    static_assert(std::is_trivially_copyable_v<Vec4>);
    static_assert(sizeof(Mat4) == 64);

    Mat3 matrix = Mat3::Identity();
    matrix.m[0] = 2.0f; matrix.m[4] = 3.0f; matrix.m[8] = 4.0f;
    Mat3 inverse{};
    if (!Inverse(matrix, inverse) || !near((matrix * inverse).m[0], 1.0f) || !near((matrix * inverse).m[4], 1.0f) || !near((matrix * inverse).m[8], 1.0f)) return 1;

    const Aabb bounds{{-1, -1, -1}, {1, 1, 1}};
    float distance = 0.0f;
    Vec3 point{}, normal{};
    if (!RaycastAabb({{-3, 0, 0}, {1, 0, 0}}, bounds, distance, &point, &normal) || !near(distance, 2.0f) || !near(point.x, -1.0f) || !near(normal.x, -1.0f)) return 2;
    if (!RaycastSphere({{-3, 0, 0}, {1, 0, 0}}, {{0, 0, 0}, 1.0f}, distance, &point) || !near(distance, 2.0f)) return 3;
    if (!Contains(bounds, {0, 0, 0}) || !Intersects(bounds, Sphere{{2, 0, 0}, 1.0f})) return 4;
    const auto frustum = Frustum::FromMatrix(Mat4::Identity());
    if (!frustum.Contains({0, 0, 0}) || frustum.Contains({2, 0, 0})) return 5;

    constexpr std::size_t count = 10000;
    std::vector<Vec3> input(count), output(count), lerped(count);
    for (std::size_t index = 0; index < count; ++index) input[index] = {static_cast<float>(index), 1.0f, -2.0f};
    ParallelExecutor executor({2, 64, true});
    if (!check_transform_ranges(executor)) {
        std::cerr << "SIMD batch result, tail, in-place update or range scheduling failed\n";
        return 62;
    }
    for (int iteration = 0; iteration < 8; ++iteration) {
        ParallelTransformPoints(executor, Translation({2, 3, 4}), {input.data(), input.size()}, {output.data(), output.size()});
        ParallelLerp(executor, {input.data(), input.size()}, {output.data(), output.size()}, {lerped.data(), lerped.size()}, 0.5f);
    }
    if (!near(output[123].x, 125.0f) || !near(output[123].y, 4.0f) || !near(lerped[123].z, 0.0f)) return 6;
    ParallelTransformVectors(executor, Mat4::Identity(), {input.data(), input.size()}, {output.data(), output.size()}, 64);
    ParallelLerpSimd(executor, {input.data(), input.size()}, {output.data(), output.size()}, {lerped.data(), lerped.size()}, 0.5f, 64);
    if (!near(output[123].x, input[123].x) || !near(lerped[123].x, input[123].x)) return 61;

    const Mat4 simdMatrix = TransformMatrix({{2, -1, 3}, FromAxisAngle({0, 1, 0}, Pi * 0.25f), {2, 1, 0.5f}});
    std::vector<Vec3> simdOutput(count);
    TransformPointsSimd(simdMatrix, {input.data(), input.size()}, {simdOutput.data(), simdOutput.size()});
    for (std::size_t index : {std::size_t{0}, std::size_t{123}, count - 1}) {
        const Vec3 expected = TransformPoint(simdMatrix, input[index]);
        if (!near(simdOutput[index].x, expected.x) || !near(simdOutput[index].y, expected.y) || !near(simdOutput[index].z, expected.z)) return 7;
    }
    std::vector<Vec3> vectorOutput(count), lerpSimdOutput(count);
    TransformVectorsSimd(simdMatrix, {input.data(), input.size()}, {vectorOutput.data(), vectorOutput.size()});
    for (std::size_t index = 0; index < count; ++index) lerpSimdOutput[index] = Lerp(input[index], output[index], 0.25f);
    for (std::size_t index : {std::size_t{0}, std::size_t{123}, count - 1}) {
        const Vec3 expectedVector = TransformVector(simdMatrix, input[index]);
        const Vec3 expectedLerp = Lerp(input[index], output[index], 0.25f);
        if (!near(vectorOutput[index].x, expectedVector.x) || !near(vectorOutput[index].y, expectedVector.y) || !near(vectorOutput[index].z, expectedVector.z) ||
            !near(lerpSimdOutput[index].x, expectedLerp.x) || !near(lerpSimdOutput[index].y, expectedLerp.y) || !near(lerpSimdOutput[index].z, expectedLerp.z)) return 71;
    }
    TransformPointsSimd(simdMatrix, {input.data(), input.size()}, {input.data(), input.size()});
    for (std::size_t index : {std::size_t{0}, std::size_t{123}, count - 1}) {
        const Vec3 originalPoint{static_cast<float>(index), 1.0f, -2.0f};
        const Vec3 expected = TransformPoint(simdMatrix, originalPoint);
        if (!near(input[index].x, expected.x) || !near(input[index].y, expected.y) || !near(input[index].z, expected.z)) return 72;
    }
    std::vector<float> soaX(count), soaY(count), soaZ(count), soaOutX(count), soaOutY(count), soaOutZ(count), soaLerpX(count), soaLerpY(count), soaLerpZ(count);
    for (std::size_t index = 0; index < count; ++index) { soaX[index] = static_cast<float>(index); soaY[index] = 1.0f; soaZ[index] = -2.0f; }
    TransformPointsSoaSimd(simdMatrix, {soaX.data(), soaY.data(), soaZ.data(), count}, {soaOutX.data(), soaOutY.data(), soaOutZ.data(), count});
    ParallelLerpSoa(executor, {soaX.data(), soaY.data(), soaZ.data(), count}, {soaOutX.data(), soaOutY.data(), soaOutZ.data(), count}, {soaLerpX.data(), soaLerpY.data(), soaLerpZ.data(), count}, 0.5f, 64);
    for (std::size_t index : {std::size_t{0}, std::size_t{123}, count - 1}) {
        const Vec3 expected = TransformPoint(simdMatrix, {static_cast<float>(index), 1.0f, -2.0f});
        if (!near(soaOutX[index], expected.x) || !near(soaOutY[index], expected.y) || !near(soaOutZ[index], expected.z) ||
            !near(soaLerpX[index], (static_cast<float>(index) + expected.x) * 0.5f)) return 73;
    }

    const Obb unitBox{Transform{{0, 0, 0}, Quat::Identity(), {1, 1, 1}}, {1, 1, 1}};
    const Obb touchingBox{Transform{{1.5f, 0, 0}, Quat::Identity(), {1, 1, 1}}, {1, 1, 1}};
    const Obb separatedBox{Transform{{3.1f, 0, 0}, Quat::Identity(), {1, 1, 1}}, {1, 1, 1}};
    if (!Intersects(unitBox, touchingBox) || Intersects(unitBox, separatedBox)) return 8;
    if (!Contains(unitBox, {0.5f, 0.5f, 0.5f}) || Intersects(unitBox, Sphere{{3, 0, 0}, 0.5f})) return 9;
    if (!Intersects(unitBox, Sphere{{1.4f, 0, 0}, 0.5f})) return 10;
    if (!RaycastObb({{-3, 0, 0}, {1, 0, 0}}, unitBox, distance, &point, &normal) ||
        !near(distance, 2.0f) || !near(point.x, -1.0f) || !near(normal.x, -1.0f)) return 11;

    const Vec3 large = Normalize(Vec3{1.0e30f, 1.0e30f, 0.0f});
    if (!near(Length(large), 1.0f)) return 12;
    const Mat4 invalidProjection = Perspective(0.0f, 0.0f, -1.0f, -2.0f);
    if (invalidProjection.m[0] != 1.0f || invalidProjection.m[5] != 1.0f || invalidProjection.m[10] != 1.0f || invalidProjection.m[15] != 1.0f) return 13;

    std::atomic<std::size_t> visited{0};
    executor.for_each(count, [&](std::size_t) { visited.fetch_add(1, std::memory_order_relaxed); }, 64);
    if (visited.load(std::memory_order_relaxed) != count) return 14;

    std::atomic<std::size_t> concurrentVisits{0};
    std::thread first([&] { executor.for_each(2048, [&](std::size_t) { concurrentVisits.fetch_add(1, std::memory_order_relaxed); }, 32); });
    std::thread second([&] { executor.for_each(2048, [&](std::size_t) { concurrentVisits.fetch_add(1, std::memory_order_relaxed); }, 32); });
    first.join();
    second.join();
    if (concurrentVisits.load(std::memory_order_relaxed) != 4096) return 15;

    std::atomic<std::size_t> nestedVisits{0};
    executor.for_each(512, [&](std::size_t index) {
        if (index == 0) executor.for_each(256, [&](std::size_t) { nestedVisits.fetch_add(1, std::memory_order_relaxed); }, 16);
    }, 16);
    if (nestedVisits.load(std::memory_order_relaxed) != 256) return 16;

    // All three participants enter nested work simultaneously. A waiter that
    // cannot help the queue deadlocks when both workers are in child jobs.
    std::atomic<unsigned> entered{0};
    std::atomic<unsigned> saturatedVisits{0};
    executor.for_each(3, [&](std::size_t) {
        entered.fetch_add(1, std::memory_order_release);
        while (entered.load(std::memory_order_acquire) != 3)
            std::this_thread::yield();
        executor.for_each(16, [&](std::size_t) {
            saturatedVisits.fetch_add(1, std::memory_order_relaxed);
        }, 1);
    }, 1);
    if (saturatedVisits.load(std::memory_order_relaxed) != 48) return 161;

    // Exercise completion while a submitter transitions into its wait.
    for (unsigned iteration = 0; iteration < 1000; ++iteration) {
        std::atomic<unsigned> completions{0};
        executor.for_each(3, [&](std::size_t) {
            completions.fetch_add(1, std::memory_order_relaxed);
        }, 1);
        if (completions.load(std::memory_order_relaxed) != 3) return 162;
    }

    bool caught = false;
    try {
        executor.for_each(256, [&](std::size_t index) {
            if (index == 3) throw std::runtime_error("math worker failure");
        }, 1);
    } catch (const std::runtime_error&) {
        caught = true;
    }
    if (!caught) return 17;

    ParallelExecutor serial({0, 1, false});
    std::size_t serialSum = 0;
    serial.for_each(32, [&](std::size_t index) { serialSum += index; });
    if (serialSum != 496) return 18;
    serial.shutdown();
    if (!serial.is_shutdown()) return 19;
    std::cout << "math parallel tests passed\n";
    return 0;
}
