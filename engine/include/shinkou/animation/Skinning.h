#pragma once

#include "shinkou/animation/Animation.h"

namespace shinkou::animation {

// Mesh-specific joint order. The same skeleton bone may have different bind matrices in
// different skins. Multiple meshes can share a single palette by offsetting their joint indices.
struct SkinJoint {
    BoneIndex bone{InvalidBone};
    math::Mat4 inverseBind{math::Mat4::Identity()};
};

struct SkinWeights {
    std::array<BoneIndex, 8> joints{};
    std::array<float, 8> weights{};
    std::uint8_t count{}; // zero means pass through an unskinned vertex
};

// Explicit row layout for upload. This is not the in-memory layout of a Mat4.
struct SkinMatrix {
    math::Vec4 rows[3];
};
static_assert(sizeof(SkinMatrix) == 48);

class SkinBinding {
    std::size_t boneCount_{};
    std::vector<SkinJoint> joints_;
    std::vector<SkinWeights> vertices_;

  public:
    // Validate and normalize once. A failed rebind preserves the previous mapping.
    bool bind(const Skeleton &skeleton, std::vector<SkinJoint> joints,
              std::vector<SkinWeights> vertices);
    std::size_t joint_count() const noexcept { return joints_.size(); }
    std::size_t vertex_count() const noexcept { return vertices_.size(); }
    const std::vector<SkinWeights> &weights() const noexcept { return vertices_; }
    bool build_palette(const Pose &pose, math::ArrayView<SkinMatrix> palette) const noexcept;
    // CPU reference and fallback. Exact in-place is supported, partial overlap is not.
    bool skin_positions(math::ConstArrayView<SkinMatrix> palette, math::ConstArrayView<math::Vec3> input,
                        math::ArrayView<math::Vec3> output) const noexcept;
};

} // namespace shinkou::animation
