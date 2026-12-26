#pragma once
#include "shinkou/Math.h"
#include <algorithm>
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
        // contacts counts projections over all substeps. Penetrations count
        // particle / capsule pairs inside the unpadded collision surface.
        std::size_t contacts{}, insideBefore{}, insideAfter{};
        float depthBefore{}, depthAfter{};
        // Vertex/triangle candidates, corrections and deepest corrected overlap.
        std::size_t selfCandidates{}, selfContacts{};
        float selfDepth{};
        // Interior edge pair tests and corrections are reported separately.
        std::size_t selfEdgeCandidates{}, selfEdgeContacts{};
        float selfEdgeDepth{};
        // CCD projections accumulated over this solve. Earliest normalized
        // time of impact in the sampled interval, or 1 when none was needed.
        std::size_t ccdCandidates{}, ccdCapsuleContacts{}, ccdFaceContacts{}, ccdEdgeContacts{};
        float ccdFirstTime{1};
        // The last substep, including material thickness. Pair counts are
        // final violations above tolerance, not a count of solver actions.
        struct LayerResiduals {
            bool measured{}, stalled{};
            unsigned passes{};
            std::size_t capsulePairs{}, facePairs{}, edgePairs{}, sweepPairs{};
            float initialDepth{}, depth{}, tolerance{};
            bool converged() const noexcept { return measured && depth <= tolerance; }
        } layers;
    };
    bool bind(const std::vector<Node> &, const std::vector<std::uint32_t> &triangles);
    void reset() noexcept { last_ = -1; previousCapsules_.clear(); }
    // Opt in to two-sided vertex/triangle contacts. One to three of the
    // existing constraint passes resolve them, always before capsule projection.
    void set_self_collision_enabled(bool enabled, unsigned passes = 1) noexcept {
        selfPasses_ = enabled ? std::clamp(passes, 1u, 3u) : 0u;
    }
    bool self_collision_enabled() const noexcept { return selfPasses_ != 0; }
    // Supplement vertex/triangle contacts with edge interiors. Only active
    // while self collision is enabled. The preference survives a rebind.
    void set_self_edge_collision_enabled(bool enabled) noexcept { selfEdgeEnabled_ = enabled; }
    // Sweep between consecutive positive-time samples. Keep the same capsule
    // order across calls. Reset on identity changes, teleports or reordering.
    void set_continuous_collision_enabled(bool enabled) noexcept {
        if (continuous_ != enabled)
            previousCapsules_.clear();
        continuous_ = enabled;
    }
    bool continuous_collision_enabled() const noexcept { return continuous_; }
    // Reconcile layer, capsule and swept constraints after normal projection.
    // Zero passes measures the unrefined pose. Tolerance is relative to travel.
    void set_contact_refinement_enabled(bool enabled, unsigned maxPasses = 24,
                                        float relativeTolerance = 1.e-4f) noexcept {
        refine_ = enabled;
        refinementPasses_ = std::min(maxPasses, 64u);
        refinementTolerance_ = std::isfinite(relativeTolerance) && relativeTolerance > 0
                                   ? relativeTolerance : 1.e-4f;
    }
    // Targets may alias positions(). Capsule order determines projection order.
    bool solve(double seconds, const std::vector<math::Vec3> &targets,
               const std::vector<Capsule> &, float travel, math::Vec3 gravity);
    const std::vector<math::Vec3> &positions() const noexcept { return positions_; }
    const Report &report() const noexcept { return report_; }
    std::size_t edges() const noexcept { return edges_.size(); }

  private:
    struct Edge { std::uint32_t a,b; float limit, share; };
    struct Particle { float mobility, thickness; };
    struct PreparedCapsule {
        math::Vec3 a, axis, lo, hi;
        float radius, inverseLengthSquared;
        math::Vec3 separation(math::Vec3 point) const;
    };
    struct CapsuleRange {
        math::Vec3 lo, hi;
        float radius;
        std::size_t first, end, skip; // skip indexes the next range after this subtree
    };
    void build_ranges(std::size_t first, std::size_t end);
    void group_particles(const std::vector<Node> &nodes);
    void prepare_self_collision();
    void project_self_collision();
    void project_vertex_face(std::uint32_t i, std::uint32_t a, std::uint32_t b, std::uint32_t c);
    void project_self_edges();
    void project_edge_pair(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d);
    bool prepare_capsules(const std::vector<Capsule> &, const std::vector<Capsule> *start);
    bool sweep_capsule(std::size_t i, std::size_t j);
    void sweep_self(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d, bool edges);
    struct ContactPlane {
        std::uint32_t ids[4];
        float weights[4];
        math::Vec3 normal;
        float margin;
        math::Vec3 origin; // capsule axis point, or zero for a relative constraint
    };
    void refine_contacts(float travel);
    float plane_depth(const ContactPlane &plane) const;
    void project_plane(const ContactPlane &plane);
    void measure_contacts(std::size_t sweptCount);
    static constexpr std::size_t blockSize = 16;
    static constexpr std::size_t leafSize = 8;
    std::vector<Particle> nodes_;
    std::vector<Edge> edges_;
    std::vector<float> blockThickness_; // maximum mobile thickness, negative if all pinned
    std::vector<std::size_t> collisionOrder_;
    std::vector<PreparedCapsule> capsules_;
    bool continuous_{}, sweepSelf_{};
    float sweepBegin_{}, sweepLength_{};
    std::vector<Capsule> previousCapsules_, stepStart_, stepEnd_;
    std::vector<std::uint32_t> fastPoints_;
    std::vector<CapsuleRange> ranges_;
    std::vector<math::Vec3> positions_, velocity_, previous_, goals_, targetCopy_;
    std::vector<unsigned char> retry_;
    struct GridPoint {
        int x, y, z;
        std::uint32_t next;
    };
    unsigned selfPasses_{};
    std::vector<std::uint32_t> triangles_, neighbors_, gridHeads_;
    std::vector<std::size_t> neighborOffsets_;
    std::vector<GridPoint> gridPoints_;
    float gridWidth_{}, sweepWidth_{}, maxThickness_{};
    struct SelfEdge {
        std::uint32_t a, b;
        math::Vec3 lo, hi;
    };
    bool selfEdgeEnabled_{};
    std::vector<SelfEdge> selfEdges_;
    std::vector<std::uint32_t> longEdges_;
    bool refine_{}, measuring_{};
    unsigned refinementPasses_{24};
    float refinementTolerance_{1.e-4f};
    std::vector<ContactPlane> contactPlanes_;
    std::vector<math::Vec3> bestPositions_;
    double last_{-1};
    Report report_{};
};
} // namespace shinkou::physics
