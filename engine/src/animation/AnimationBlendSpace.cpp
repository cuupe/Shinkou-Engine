#include "shinkou/animation/AnimationBlendSpace.h"
#include "AnimationInternal.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace shinkou::animation {
namespace {

bool valid_points(const Skeleton &skeleton, const std::vector<BlendPoint> &points) noexcept {
    if (points.empty())
        return false;
    for (const auto &point : points)
        if (!math::IsFinite(point.parameter.x) || !math::IsFinite(point.parameter.y) ||
            !point.clip || !point.clip->valid_for(skeleton))
            return false;
    return true;
}

// Bind validation excludes degenerate rotations. The weighted sum has at least
// the dominant weight along its reference quaternion, so its norm is >= 1/3.
math::Quat unit_orientation(math::Quat q) noexcept {
    return q * (1.0f / std::sqrt(math::LengthSquared(q)));
}

// Promote before subtracting. Even opposite finite float endpoints can exceed float range.
struct Point {
    double x, y;
    Point(math::Vec2 p) noexcept : x(p.x), y(p.y) {
    }
    Point(double x, double y) noexcept : x(x), y(y) {
    }
    Point operator-(Point other) const noexcept {
        return {x - other.x, y - other.y};
    }
};

double dot(Point a, Point b) noexcept {
    return a.x * b.x + a.y * b.y;
}

double area(Point a, Point b, Point c) noexcept {
    const Point ab = b - a, ac = c - a;
    return ab.x * ac.y - ab.y * ac.x;
}

void contribute(BlendWeights &result, const BlendPoint &point, double weight) noexcept {
    const float w = static_cast<float>(weight);
    if (!(w > 0))
        return;
    for (std::size_t i = 0; i < result.count; ++i) {
        if (result.samples[i].clip == point.clip) {
            result.samples[i].weight += w;
            return;
        }
    }
    result.samples[result.count++] = {point.clip, w};
}

BlendWeights segment(const BlendPoint &a, const BlendPoint &b, double fraction) noexcept {
    BlendWeights result;
    contribute(result, a, 1 - fraction);
    contribute(result, b, fraction);
    return result;
}

BlendWeights nearest_edge(const std::vector<BlendPoint> &points,
                          const std::vector<BlendTriangle> &triangles, Point query) noexcept {
    BlendWeights result;
    Point closest{0, 0};
    const auto visit = [&](std::size_t i, std::size_t j) {
        const Point a = points[i].parameter, b = points[j].parameter;
        const Point edge = b - a;
        const double t = std::clamp(dot(query - a, edge) / dot(edge, edge), 0.0, 1.0);
        const Point p{a.x * (1 - t) + b.x * t, a.y * (1 - t) + b.y * t};
        // Compare squared distances after cancelling the common |query|^2 term.
        const Point midpoint{(p.x + closest.x) * 0.5, (p.y + closest.y) * 0.5};
        if (!result.count || dot(p - closest, query - midpoint) > 0) {
            closest = p;
            result = segment(points[i], points[j], t);
        }
    };
    for (const auto &triangle : triangles) {
        visit(triangle.a, triangle.b);
        visit(triangle.b, triangle.c);
        visit(triangle.c, triangle.a);
    }
    return result;
}
} // namespace

bool BlendSpace::bind_1d(const Skeleton &skeleton, std::vector<BlendPoint> points) {
    if (!valid_points(skeleton, points))
        return false;
    std::sort(points.begin(), points.end(), [](const BlendPoint &a, const BlendPoint &b) {
        return a.parameter.x < b.parameter.x;
    });
    for (std::size_t i = 1; i < points.size(); ++i)
        if (points[i - 1].parameter.x == points[i].parameter.x)
            return false;
    points_ = std::move(points);
    triangles_.clear();
    skeleton_ = &skeleton;
    return true;
}

bool BlendSpace::bind_2d(const Skeleton &skeleton, std::vector<BlendPoint> points,
                         std::vector<BlendTriangle> triangles) {
    if (triangles.empty() || !valid_points(skeleton, points))
        return false;
    for (const auto &t : triangles) {
        if (t.a >= points.size() || t.b >= points.size() || t.c >= points.size())
            return false;
        const Point a = points[t.a].parameter, b = points[t.b].parameter, c = points[t.c].parameter;
        const double scale = std::max({dot(b - a, b - a), dot(c - a, c - a), dot(c - b, c - b)});
        if (std::abs(area(a, b, c)) <= 32 * std::numeric_limits<double>::epsilon() * scale)
            return false;
    }
    points_ = std::move(points);
    triangles_ = std::move(triangles);
    skeleton_ = &skeleton;
    return true;
}

BlendWeights BlendSpace::weights(math::Vec2 parameter) const noexcept {
    if (points_.empty() || !math::IsFinite(parameter.x) || !math::IsFinite(parameter.y))
        return {};
    if (triangles_.empty()) {
        const auto upper = std::upper_bound(
            points_.begin(), points_.end(), parameter.x,
            [](float x, const BlendPoint &point) { return x < point.parameter.x; });
        if (upper == points_.begin())
            return segment(points_.front(), points_.front(), 0);
        if (upper == points_.end())
            return segment(points_.back(), points_.back(), 0);
        const auto &lower = *(upper - 1);
        const double x = lower.parameter.x;
        return segment(lower, *upper, (parameter.x - x) / (upper->parameter.x - x));
    }
    for (const auto &t : triangles_) {
        const Point a = points_[t.a].parameter, b = points_[t.b].parameter;
        const Point c = points_[t.c].parameter;
        const double wa = area(b, c, parameter), wb = area(c, a, parameter);
        const double wc = area(a, b, parameter);
        if (std::min({wa, wb, wc}) < 0 && std::max({wa, wb, wc}) > 0)
            continue;
        const double sum = wa + wb + wc;
        if (sum == 0)
            continue;
        BlendWeights result;
        contribute(result, points_[t.a], wa / sum);
        contribute(result, points_[t.b], wb / sum);
        contribute(result, points_[t.c], wc / sum);
        return result;
    }
    return nearest_edge(points_, triangles_, parameter);
}

void detail::dominant_first(BlendWeights &blend) noexcept {
    // Anchor the quaternion hemisphere on the strongest contributing clip.
    for (std::size_t i = 1; i < blend.count; ++i)
        if (blend.samples[i].weight > blend.samples[0].weight)
            std::swap(blend.samples[0], blend.samples[i]);
}
math::Transform detail::sample_mixture(const Skeleton &skeleton, const BlendWeights &blend,
                                       std::size_t bone, float phase,
                                       SampleCursor *cursors) noexcept {
    const auto read = [&](std::size_t i) {
        return detail::sample_bone(skeleton, *blend.samples[i].clip, bone,
                                   phase * blend.samples[i].clip->duration(), cursors[i]);
    };
    const auto first = read(0);
    if (blend.count == 1) {
        return first;
    }
    const float w = blend.samples[0].weight;
    const auto reference = unit_orientation(first.rotation);
    math::Transform result{first.position * w, reference * w, first.scale * w};
    for (std::size_t i = 1; i < blend.count; ++i) {
        const auto next = read(i);
        const float weight = blend.samples[i].weight;
        const auto q = unit_orientation(next.rotation);
        result.position += next.position * weight;
        result.scale += next.scale * weight;
        const float signedWeight = math::Dot(reference, q) < 0 ? -weight : weight;
        result.rotation = result.rotation + q * signedWeight;
    }
    result.rotation = unit_orientation(result.rotation);
    return result;
}
bool BlendSpace::sample(math::Vec2 parameter, float normalizedTime, Pose &output,
                        BlendSpaceCursors &cursors) const noexcept {
    const auto count = cursors.size();
    if (!skeleton_ || !math::IsFinite(normalizedTime) || count != skeleton_->bone_count() ||
        output.local.size() != count || output.model.size() != count ||
        (!skeleton_->bindPose.empty() && skeleton_->bindPose.size() != count))
        return false;
    auto blend = weights(parameter);
    if (!blend.count)
        return false;
    detail::dominant_first(blend);
    const float phase = math::Clamp01(normalizedTime);
    for (std::size_t i = 0; i < blend.count; ++i)
        if (blend.samples[i].clip->track_count() != count)
            return false;
    for (std::size_t bone = 0; bone < count; ++bone)
        output.local[bone] =
            detail::sample_mixture(*skeleton_, blend, bone, phase, cursors[bone].data());
    detail::build_models(*skeleton_, output);
    return true;
}
} // namespace shinkou::animation
