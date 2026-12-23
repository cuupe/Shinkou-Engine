#include "shinkou/animation/AnimationOptimization.h"
#include <algorithm>
#include <cmath>
#include <type_traits>

namespace shinkou::animation {
namespace {
float distance(float a, float b) {
    return std::abs(a - b);
}
float distance(math::Vec3 a, math::Vec3 b) {
    return math::Length(a - b);
}
float distance(math::Quat a, math::Quat b) {
    a = math::Normalize(a);
    b = math::Normalize(b);
    if (math::Dot(a, b) < 0)
        b = -b;
    // Chord length retains precision for very small rotations.
    return 4.f * std::asin(std::min(1.f, .5f * std::sqrt(math::LengthSquared(a - b))));
}
template <class K>
std::size_t simplify(std::vector<K> &keys, Interpolation mode, float tolerance, float &error) {
    if (mode != Interpolation::Linear || keys.size() < 3 || !tolerance)
        return 0;
    using T = typename K::value_type;
    std::vector<unsigned char> keep(keys.size());
    keep.front() = 1;
    // Bound worst-case work on long noisy tracks. Each block shares an endpoint.
    std::pair<std::size_t, std::size_t> pending[256];
    for (size_t start = 0; start < keys.size() - 1; start += 256) {
        auto end = std::min(start + 256, keys.size() - 1);
        keep[end] = 1;
        unsigned n = 0;
        pending[n++] = {start, end};
        while (n) {
            auto [first, last] = pending[--n];
            auto &a = keys[first], &b = keys[last];
            float worst = 0;
            size_t split = first;
            for (size_t i = first + 1; i < last; ++i) {
                auto t = (keys[i].time - a.time) / (b.time - a.time);
                T value;
                if constexpr (std::is_same_v<T, math::Quat>)
                    value = math::Slerp(a.value, b.value, t);
                else
                    value = a.value * (1 - t) + b.value * t;
                auto d = distance(value, keys[i].value);
                if (!math::IsFinite(d)) {
                    split = i;
                    worst = std::numeric_limits<float>::infinity();
                    break;
                }
                if (d > worst) {
                    split = i;
                    worst = d;
                }
            }
            if (worst <= tolerance) {
                error = std::max(error, worst);
                continue;
            }
            keep[split] = 1;
            if (split > first + 1)
                pending[n++] = {first, split};
            if (last > split + 1)
                pending[n++] = {split, last};
        }
    }
    size_t write = 0;
    for (size_t i = 0; i < keys.size(); ++i)
        if (keep[i])
            keys[write++] = keys[i];
    const auto removed = keys.size() - write;
    if (removed) {
        keys.resize(write);
        keys.shrink_to_fit();
    }
    return removed;
}
} // namespace
bool reduce_keys(const Skeleton &s, const AnimationClip &source, KeyTolerance t, AnimationClip &out,
                 KeyReduction &report) {
    for (auto f : {t.position, t.rotationRadians, t.scale, t.curve})
        if (!math::IsFinite(f) || f < 0)
            return false;
    if (!source.valid_for(s))
        return false;
    AnimationClip next = source;
    KeyReduction result;
    for (size_t i = 0; i < next.track_count(); ++i) {
        if (!t.includeRoots && s.parents[i] == InvalidBone)
            continue;
        auto &track = next.track(i);
        result.removed += simplify(track.positions, track.positionInterpolation, t.position,
                                   result.positionError);
        result.removed += simplify(track.rotations, track.rotationInterpolation, t.rotationRadians,
                                   result.rotationError);
        result.removed +=
            simplify(track.scales, track.scaleInterpolation, t.scale, result.scaleError);
    }
    for (auto &curve : next.curves)
        result.removed += simplify(curve.keys, curve.interpolation, t.curve, result.curveError);
    if (!next.valid_for(s))
        return false;
    report = result;
    out = std::move(next);
    return true;
}
} // namespace shinkou::animation
