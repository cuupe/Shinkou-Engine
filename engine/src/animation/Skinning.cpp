#include "shinkou/animation/Skinning.h"

namespace shinkou::animation {

bool SkinBinding::bind(const Skeleton &skeleton, std::vector<SkinJoint> joints,
                       std::vector<SkinWeights> vertices) {
    if (joints.empty() || joints.size() > InvalidBone || !skeleton.valid())
        return false;
    for (const auto &joint : joints) {
        if (joint.bone >= skeleton.bone_count() || !math::IsAffine(joint.inverseBind))
            return false;
        for (float v : joint.inverseBind.m)
            if (!math::IsFinite(v))
                return false;
    }
    for (auto &vertex : vertices) {
        if (vertex.count == 0)
            continue;
        if (vertex.count > vertex.weights.size())
            return false;
        double total = 0;
        std::uint8_t used = 0;
        for (std::size_t i = 0; i < vertex.count; ++i) {
            const auto w = vertex.weights[i];
            if (vertex.joints[i] >= joints.size() || !math::IsFinite(w) || w < 0)
                return false;
            if (w > 0) {
                total += w;
                vertex.joints[used] = vertex.joints[i];
                vertex.weights[used++] = w;
            }
        }
        if (used == 0)
            return false;
        vertex.count = used;
        for (std::size_t i = 0; i < used; ++i)
            vertex.weights[i] = static_cast<float>(vertex.weights[i] / total);
        for (std::size_t i = used; i < vertex.weights.size(); ++i) {
            vertex.joints[i] = 0;
            vertex.weights[i] = 0;
        }
    }
    boneCount_ = skeleton.bone_count();
    joints_ = std::move(joints);
    vertices_ = std::move(vertices);
    return true;
}

bool SkinBinding::build_palette(const Pose &pose, math::ArrayView<SkinMatrix> palette) const noexcept {
    if (joints_.empty() || pose.model.size() != boneCount_ ||
        !palette.data() || palette.size() != joints_.size())
        return false;
    for (std::size_t i = 0; i < joints_.size(); ++i) {
        const auto &joint = joints_[i];
        const auto m = pose.model[joint.bone] * joint.inverseBind;
        for (int r = 0; r < 3; ++r)
            palette[i].rows[r] = {m(r, 0), m(r, 1), m(r, 2), m(r, 3)};
    }
    return true;
}

bool SkinBinding::skin_positions(math::ConstArrayView<SkinMatrix> palette,
                                 math::ConstArrayView<math::Vec3> input,
                                 math::ArrayView<math::Vec3> output) const noexcept {
    if (joints_.empty() || palette.size() != joints_.size() || !palette.data() ||
        input.size() != vertices_.size() || output.size() != vertices_.size() ||
        (!vertices_.empty() && (!input.data() || !output.data())))
        return false;
    for (std::size_t i = 0; i < vertices_.size(); ++i) {
        const auto &v = vertices_[i];
        const auto p = input[i];
        const math::Vec4 point{p.x, p.y, p.z, 1};
        math::Vec3 result{};
        for (std::size_t j = 0; j < v.count; ++j) {
            const auto &rows = palette[v.joints[j]].rows;
            result += math::Vec3{math::Dot(rows[0], point), math::Dot(rows[1], point),
                                 math::Dot(rows[2], point)} * v.weights[j];
        }
        output[i] = v.count ? result : p;
    }
    return true;
}

} // namespace shinkou::animation
