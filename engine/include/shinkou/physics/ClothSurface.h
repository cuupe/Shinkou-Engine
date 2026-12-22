#pragma once
#include "shinkou/Math.h"
#include <cstdint>
#include <vector>

namespace shinkou::physics {

// A skinned surface with local inertia, stretch constraints and moving
// capsule contacts. All positions are in the same (usually model) space.
class ClothSurface {
  public:
    struct Node {
        math::Vec3 rest;
        float mobility; // zero pins the particle to its target
        float thickness;
    };
    struct Capsule {
        math::Vec3 a, b;
        float radius;
    };
    struct Report {
        std::size_t contacts{}, insideBefore{}, insideAfter{};
        float depthBefore{}, depthAfter{};
    };
    bool bind(const std::vector<Node> &, const std::vector<std::uint32_t> &triangles);
    void reset() noexcept { last_ = -1; }
    bool solve(double seconds, const std::vector<math::Vec3> &targets,
               const std::vector<Capsule> &, float travel, math::Vec3 gravity);
    const std::vector<math::Vec3> &positions() const noexcept { return positions_; }
    const Report &report() const noexcept { return report_; }
    std::size_t edges() const noexcept { return edges_.size(); }

  private:
    struct Edge { std::uint32_t a,b; float rest, share; };
    std::vector<Node> nodes_;
    std::vector<Edge> edges_;
    std::vector<math::Vec3> positions_, velocity_, previous_, goals_;
    std::vector<unsigned char> retry_;
    double last_{-1};
    Report report_{};
};
} // namespace shinkou::physics
