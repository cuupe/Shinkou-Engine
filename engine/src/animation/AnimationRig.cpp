#include "shinkou/animation/AnimationRig.h"
#include "AnimationInternal.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace shinkou::animation {
namespace {
using math::Quat;
using math::Vec3;

bool finite_vector(Vec3 v) noexcept {
    return math::IsFinite(v.x) && math::IsFinite(v.y) && math::IsFinite(v.z);
}

bool valid_joint_rotation(Quat q) noexcept {
    const float squared = math::LengthSquared(q);
    return math::IsFinite(squared) && squared > math::Epsilon * math::Epsilon;
}

math::Transform rest(const Skeleton &skeleton, std::size_t index) noexcept {
    return skeleton.bindPose.empty() ? math::Transform{} : skeleton.bindPose[index];
}

Quat parent_rotation(const std::vector<Quat> &rotations, BoneIndex parent) noexcept {
    return parent == InvalidBone ? Quat{} : rotations[parent];
}

std::vector<Quat> rest_rotations(const Skeleton &skeleton) {
    std::vector<Quat> rotations(skeleton.bone_count());
    for (std::size_t i = 0; i < rotations.size(); ++i)
        rotations[i] = math::Normalize(parent_rotation(rotations, skeleton.parents[i]) *
                                       math::Normalize(rest(skeleton, i).rotation));
    return rotations;
}

// Use the minimum normal float for physical lengths. Unit-vector angle tests below
// use a dimensionless tolerance and work equally for millimetre and metre rigs.
bool usable_length(float length) noexcept {
    return math::IsFinite(length) && length >= (std::numeric_limits<float>::min)();
}

Vec3 unit_or(Vec3 v, Vec3 fallback) noexcept {
    const float length = math::Length(v);
    return usable_length(length) ? v * (1.0f / length) : fallback;
}

Vec3 perpendicular(Vec3 unit) noexcept {
    const Vec3 axis = std::abs(unit.x) < 0.8f ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
    return math::Normalize(math::Cross(unit, axis));
}

Quat swing(Vec3 from, Vec3 to) noexcept {
    const Vec3 axis = math::Cross(from, to);
    const float sineSquared = math::LengthSquared(axis);
    const float cosine = math::Dot(from, to);
    if (sineSquared <= math::Epsilon * math::Epsilon) {
        if (cosine >= 0)
            return {};
        const Vec3 normal = perpendicular(from);
        return {normal.x, normal.y, normal.z, 0};
    }
    // Equivalent to 1 + cos(theta), avoiding cancellation near a half-turn.
    const float w = cosine < 0 ? sineSquared / (1 - cosine) : 1 + cosine;
    return math::Normalize(Quat{axis.x, axis.y, axis.z, w});
}

// Invert the linear part after removing column lengths so that the singularity
// check is scale-relative. This also supports mirrored and sheared ancestors.
bool parent_inverse(const Pose &pose, BoneIndex parent, math::Mat4 &inverse) noexcept {
    if (parent == InvalidBone) {
        inverse = math::Mat4::Identity();
        return true;
    }
    math::Mat4 basis = pose.model[parent];
    basis.m[12] = basis.m[13] = basis.m[14] = 0;
    float reciprocal[3];
    for (int c = 0; c < 3; ++c) {
        const float length = math::Length(Vec3{basis(0, c), basis(1, c), basis(2, c)});
        if (!usable_length(length))
            return false;
        reciprocal[c] = 1.0f / length;
        for (int r = 0; r < 3; ++r)
            basis(r, c) *= reciprocal[c];
    }
    if (!math::InverseAffine(basis, inverse))
        return false;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            inverse(r, c) *= reciprocal[r];
    return true;
}

Vec3 origin(const math::Mat4 &model) noexcept {
    return {model.m[12], model.m[13], model.m[14]};
}

Vec3 bend_direction(Vec3 axis, Vec3 pole, Vec3 current) noexcept {
    const Vec3 hint = unit_or(pole, current);
    Vec3 bend = math::Normalize(math::Cross(math::Cross(axis, hint), axis));
    if (math::LengthSquared(bend) == 0)
        bend = math::Normalize(math::Cross(math::Cross(axis, current), axis));
    return math::LengthSquared(bend) == 0 ? perpendicular(axis) : bend;
}

// Independent cosines retain precision for limbs of very different lengths.
Vec3 segment_direction(Vec3 axis, Vec3 bend, double side, double opposite, double reach) noexcept {
    const double cosine = std::clamp((reach * reach + (side - opposite) * (side + opposite)) /
                                         (2.0 * reach * side),
                                     -1.0, 1.0);
    return axis * static_cast<float>(cosine) +
           bend * static_cast<float>(std::sqrt(1.0 - cosine * cosine));
}
} // namespace

bool RetargetMap::bind_by_name(const Skeleton &source, const Skeleton &target,
                               float translationScale) {
    if (!source.valid() || !target.valid() || source.names.empty() || target.names.empty())
        return false;
    std::unordered_map<std::string_view, BoneIndex> names;
    names.reserve(source.names.size());
    for (std::size_t i = 0; i < source.names.size(); ++i) {
        if (source.names[i].empty())
            continue;
        auto entry = names.emplace(source.names[i], static_cast<BoneIndex>(i));
        if (!entry.second)
            entry.first->second = InvalidBone;
    }
    std::vector<BoneIndex> indices(target.bone_count(), InvalidBone);
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const auto it = names.find(target.names[i]);
        if (it == names.end())
            continue;
        if (it->second == InvalidBone)
            return false;
        indices[i] = it->second;
        it->second = InvalidBone; // Detect a second target with this name.
    }
    return bind(source, target, {indices.data(), indices.size()}, translationScale);
}

bool RetargetMap::bind(const Skeleton &source, const Skeleton &target,
                       math::ConstArrayView<BoneIndex> sourceByTarget, float translationScale) {
    if (!source.valid() || !target.valid() || !sourceByTarget.data() ||
        sourceByTarget.size() != target.bone_count() || !math::IsFinite(translationScale) ||
        translationScale < 0)
        return false;
    const auto from = rest_rotations(source);
    const auto to = rest_rotations(target);
    std::vector<Binding> bindings(target.bone_count());
    bool matched = false;
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        auto &binding = bindings[i];
        binding.parent = target.parents[i];
        const BoneIndex index = sourceByTarget[i];
        if (index == InvalidBone)
            continue;
        if (index >= from.size())
            return false;
        matched = true;
        binding.source = index;
        binding.origin = rest(source, index).position;
        // Tp^-1 * Sp * animatedLocal * S^-1 * T maps the source rest rotation
        // exactly to the target rest rotation, including differently oriented parents.
        binding.parentFrame = math::Conjugate(parent_rotation(to, binding.parent)) *
                              parent_rotation(from, source.parents[index]);
        binding.postRotation = math::Conjugate(from[index]) * to[i];
    }
    if (!matched)
        return false;
    bindings_.swap(bindings);
    sourceCount_ = source.bone_count();
    translationScale_ = translationScale;
    return true;
}

bool RetargetMap::apply(const Pose &source, const Skeleton &target, Pose &output) const noexcept {
    if (&source == &output || bindings_.empty() || source.local.size() != sourceCount_ ||
        target.bone_count() != bindings_.size() || !output.compatible(target))
        return false;
    for (std::size_t i = 0; i < bindings_.size(); ++i) {
        const auto &binding = bindings_[i];
        if (binding.parent != target.parents[i])
            return false;
        auto value = rest(target, i);
        if (binding.source != InvalidBone) {
            const auto &input = source.local[binding.source];
            if (!valid_joint_rotation(input.rotation) || !finite_vector(input.position))
                return false;
            if (translationScale_ > 0) {
                const auto delta = input.position - binding.origin;
                value.position += math::Rotate(binding.parentFrame, delta) * translationScale_;
                if (!finite_vector(value.position))
                    return false;
            }
            value.rotation = math::Normalize(binding.parentFrame * input.rotation *
                                             binding.postRotation);
        }
        output.local[i] = value;
    }
    detail::build_models(target, output);
    return true;
}

bool solve_two_bone_ik(const Skeleton &skeleton, Pose &pose, BoneIndex root, BoneIndex middle,
                       BoneIndex tip, Vec3 target, Vec3 pole, float weight) noexcept {
    if (!pose.compatible(skeleton) || root >= pose.local.size() || middle >= pose.local.size() ||
        tip >= pose.local.size() || skeleton.parents[middle] != root ||
        skeleton.parents[tip] != middle || !finite_vector(target) || !finite_vector(pole) ||
        !math::IsFinite(weight))
        return false;
    if (weight <= 0)
        return true;
    auto &upper = pose.local[root];
    auto &lower = pose.local[middle];
    const Vec3 scale = upper.scale;
    const float tolerance = math::Epsilon * std::abs(scale.x);
    if (!finite_vector(scale) || std::abs(scale.x - scale.y) > tolerance ||
        std::abs(scale.x - scale.z) > tolerance || !valid_joint_rotation(upper.rotation) ||
        !valid_joint_rotation(lower.rotation))
        return false;
    math::Mat4 inverse{};
    if (!parent_inverse(pose, skeleton.parents[root], inverse))
        return false;
    const auto start = origin(pose.model[root]);
    const auto goal = math::TransformVector(inverse, target - start);
    const auto hint = math::TransformVector(inverse, pole - start);
    const auto first = lower.position * scale.x;
    const auto second = pose.local[tip].position * lower.scale * scale.x;
    const float a = math::Length(first), b = math::Length(second), distance = math::Length(goal);
    if (!usable_length(a) || !usable_length(b) || !math::IsFinite(distance) || !finite_vector(hint))
        return false;

    const Quat rootRotation = math::Normalize(upper.rotation);
    const Quat midRotation = math::Normalize(lower.rotation);
    const Vec3 current = math::Rotate(rootRotation, first * (1.0f / a));
    const double reach =
        std::clamp<double>(distance, std::abs(static_cast<double>(a) - b), static_cast<double>(a) + b);
    Vec3 upperDirection, lowerDirection;
    if (reach == 0) {
        // Equal segments can fold back to the origin with any elbow direction.
        upperDirection = unit_or(hint, current);
        lowerDirection = -upperDirection;
    } else {
        const Vec3 axis = usable_length(distance) ? goal * (1.0f / distance) : current;
        const Vec3 bend = bend_direction(axis, hint, current);
        upperDirection = segment_direction(axis, bend, a, b, reach);
        lowerDirection = segment_direction(axis, -bend, b, a, reach);
    }
    const Quat solvedRoot = math::Normalize(swing(current, upperDirection) * rootRotation);
    const Vec3 goalInRoot = math::Rotate(math::Conjugate(solvedRoot), lowerDirection);
    const Vec3 currentInRoot = math::Rotate(midRotation, second * (1.0f / b));
    const Quat solvedMiddle = swing(currentInRoot, goalInRoot) * midRotation;
    upper.rotation = math::Slerp(rootRotation, solvedRoot, weight);
    lower.rotation = math::Slerp(midRotation, solvedMiddle, weight);
    detail::build_models(skeleton, pose);
    return true;
}

bool aim_at(const Skeleton &skeleton, Pose &pose, BoneIndex bone, Vec3 localAxis, Vec3 target,
            float weight) noexcept {
    if (!pose.compatible(skeleton) || bone >= pose.local.size() || !finite_vector(target) ||
        !finite_vector(localAxis) || !math::IsFinite(weight))
        return false;
    if (weight <= 0)
        return true;
    auto &joint = pose.local[bone];
    math::Mat4 inverse{};
    if (!valid_joint_rotation(joint.rotation) ||
        !parent_inverse(pose, skeleton.parents[bone], inverse))
        return false;
    const Vec3 relative = math::TransformVector(inverse, target - origin(pose.model[bone]));
    const Vec3 axis = unit_or(localAxis * joint.scale, {});
    const Vec3 direction = unit_or(relative, {});
    if (math::LengthSquared(axis) == 0 || math::LengthSquared(direction) == 0)
        return false;
    const Quat rotation = math::Normalize(joint.rotation);
    const Quat delta = swing(math::Rotate(rotation, axis), direction);
    joint.rotation = math::Slerp(rotation, delta * rotation, weight);
    detail::build_models(skeleton, pose);
    return true;
}
} // namespace shinkou::animation
