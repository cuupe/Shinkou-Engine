#pragma once

#include "shinkou/animation/Animation.h"

namespace shinkou::animation {

struct BlendPoint {
    math::Vec2 parameter{};
    const AnimationClip *clip{};
};

struct BlendTriangle {
    std::size_t a{}, b{}, c{};
};

struct BlendWeights {
    struct Sample {
        const AnimationClip *clip{};
        float weight{};
    };
    std::array<Sample, 3> samples{};
    std::size_t count{};
};

// Allocate one entry per bone for each playback. No temporary poses are required.
using BlendSpaceCursors = std::vector<std::array<SampleCursor, 3>>;

// Skeleton and clip assets are borrowed and immutable. Share a bound space across actors.
class BlendSpace {
    const Skeleton *skeleton_{};
    std::vector<BlendPoint> points_;
    std::vector<BlendTriangle> triangles_;

  public:
    const Skeleton *skeleton() const noexcept { return skeleton_; }
    // 1D points are sorted by x at bind time. Duplicate x coordinates are invalid.
    bool bind_1d(const Skeleton &skeleton, std::vector<BlendPoint> points);
    // Supply triangles as indices into points, in either winding. First match wins on overlap.
    bool bind_2d(const Skeleton &skeleton, std::vector<BlendPoint> points,
                 std::vector<BlendTriangle> triangles);

    // Outside the domain, project onto the nearest segment. Invalid input yields count == 0.
    BlendWeights weights(math::Vec2 parameter) const noexcept;
    // Clamp normalized time to [0, 1] and sample that phase of every contributing clip.
    // Both output buffers and cursors must be sized for the bound skeleton.
    bool sample(math::Vec2 parameter, float normalizedTime, Pose &output,
                BlendSpaceCursors &cursors) const noexcept;
};

} // namespace shinkou::animation
