#include "AnimationInternal.h"
#include "PoseMatrix.h"
#include "shinkou/animation/Kinematics.h"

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
    const double cosine = std::clamp(
        (reach * reach + (side - opposite) * (side + opposite)) / (2.0 * reach * side), -1.0, 1.0);
    return axis * static_cast<float>(cosine) +
           bend * static_cast<float>(std::sqrt(1.0 - cosine * cosine));
}
void solve_directions(float a, float b, float distance, Vec3 goal, Vec3 hint, Vec3 current,
                      Vec3 &upperDirection, Vec3 &lowerDirection) noexcept {
    const double reach = std::clamp<double>(distance, std::abs(static_cast<double>(a) - b),
                                            static_cast<double>(a) + b);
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
}
} // namespace

bool detail::inverse_parent_basis(const Pose &p, BoneIndex parent, math::Mat4 &out) noexcept {
    return parent_inverse(p, parent, out);
}
bool detail::plant_leg(const Skeleton &s, Pose &p, BoneIndex root, BoneIndex knee, BoneIndex foot,
                       Vec3 target, Vec3 forward) noexcept {
    math::Mat4 inverse;
    if (!parent_inverse(p, s.parents[root], inverse))
        return false;
    auto start = origin(p.model[root]), mid = origin(p.model[knee]), end = origin(p.model[foot]);
    auto goal = math::TransformVector(inverse, target - start);
    auto first = math::TransformVector(inverse, mid - start);
    auto second = math::TransformVector(inverse, end - mid);
    auto a = math::Length(first), b = math::Length(second), distance = math::Length(goal);
    if (!usable_length(a) || !usable_length(b) || !math::IsFinite(distance))
        return false;
    const auto axis = unit_or(goal, unit_or(first, {}));
    auto hint = first - axis * math::Dot(first, axis);
    if (math::LengthSquared(hint) < a * a * 1e-5f)
        hint = math::TransformVector(inverse, forward);
    Vec3 upper, lower;
    auto current = first * (1.f / a);
    solve_directions(a, b, distance, goal, hint, current, upper, lower);
    // Work in the upper leg's parent frame. The intermediate twist/helper
    // rotations stay authored and the ankle retains its absolute orientation.
    auto product = [&](BoneIndex child, BoneIndex ancestor) {
        Quat q{};
        for (auto i = s.parents[child]; i != ancestor; i = s.parents[i])
            q = p.local[i].rotation * q;
        return math::Normalize(q);
    };
    const auto parent = s.parents[root];
    auto kneeFrame = product(knee, parent);
    auto footFrame = product(foot, parent);
    auto d1 = swing(current, upper);
    auto d2 = swing(second * (1.f / b), math::Rotate(math::Conjugate(d1), lower));
    p.local[root].rotation = math::Normalize(d1 * p.local[root].rotation);
    p.local[knee].rotation =
        math::Normalize(math::Conjugate(kneeFrame) * d2 * kneeFrame * p.local[knee].rotation);
    p.local[foot].rotation = math::Normalize(math::Conjugate(footFrame) * math::Conjugate(d1 * d2) *
                                             footFrame * p.local[foot].rotation);
    return true;
}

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
            value.rotation =
                math::Normalize(binding.parentFrame * input.rotation * binding.postRotation);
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
    Vec3 upperDirection, lowerDirection;
    solve_directions(a, b, distance, goal, hint, current, upperDirection, lowerDirection);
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
Quat detail::clamp_rotation(Quat bind, Quat q, const JointLimit &limit) noexcept {
    bind = math::Normalize(bind);
    auto angles = math::ToEulerXYZ(math::Conjugate(bind) * q);
    for (int i = 0; i < 3; ++i)
        angles[i] = std::clamp(angles[i], limit.minimum[i], limit.maximum[i]);
    return bind * math::FromEulerXYZ(angles);
}
namespace {
bool valid_goal(const Skeleton &s, const Pose &p, BoneIndex root, BoneIndex tip, Vec3 goal,
                math::ConstArrayView<JointLimit> limits, unsigned iterations,
                float tolerance) noexcept {
    if (!p.compatible(s) || tip >= s.bone_count() || root >= tip || !finite_vector(goal) ||
        !iterations || iterations > 128 || !math::IsFinite(tolerance) || tolerance <= 0 ||
        limits.size() > 128 || (limits.size() && !limits.data()))
        return false;
    for (size_t i = 0; i < limits.size(); ++i) {
        const auto &l = limits[i];
        if (l.bone >= s.bone_count() || !finite_vector(l.minimum) || !finite_vector(l.maximum))
            return false;
        for (int j = 0; j < 3; ++j)
            if (l.minimum[j] > l.maximum[j])
                return false;
    }
    return true;
}
Quat constrain_joint(const Skeleton &s, BoneIndex i, Quat q,
                     math::ConstArrayView<JointLimit> limits) noexcept {
    for (size_t k = 0; k < limits.size(); ++k)
        if (limits[k].bone == i)
            return detail::clamp_rotation(rest(s, i).rotation, q, limits[k]);
    return q;
}
} // namespace
bool solve_chain_ik(const Skeleton &s, Pose &p, BoneIndex root, BoneIndex tip, Vec3 goal,
                    math::ConstArrayView<JointLimit> limits, IkResult &result, unsigned iterations,
                    float tolerance) noexcept {
    if (!valid_goal(s, p, root, tip, goal, limits, iterations, tolerance))
        return false;
    unsigned depth = 0;
    float length = 0;
    for (auto i = tip; i != root; i = s.parents[i]) {
        auto parent = s.parents[i];
        if (parent == InvalidBone || ++depth > 128)
            return false;
        length += math::Length(origin(p.model[i]) - origin(p.model[parent]));
        math::Mat4 inv;
        if (!parent_inverse(p, s.parents[parent], inv) ||
            !valid_joint_rotation(p.local[parent].rotation))
            return false;
    }
    if (!usable_length(length))
        return false;
    // An initially satisfied goal can still violate a newly enabled joint limit.
    if (limits.size()) {
        for (auto i = s.parents[tip];; i = s.parents[i]) {
            p.local[i].rotation = constrain_joint(s, i, p.local[i].rotation, limits);
            if (i == root)
                break;
        }
        detail::build_models(s, p);
    }
    auto error = [&] { return math::Length(origin(p.model[tip]) - goal); };
    result = {error(), 0, false};
    if (!math::IsFinite(result.error))
        return false;
    while (result.iterations < iterations && result.error > length * tolerance) {
        ++result.iterations;
        auto before = result.error;
        Quat previous[128];
        unsigned saved = 0;
        for (auto i = s.parents[tip];; i = s.parents[i]) {
            previous[saved++] = p.local[i].rotation;
            math::Mat4 inv;
            if (!parent_inverse(p, s.parents[i], inv))
                return false;
            const auto center = origin(p.model[i]);
            const auto from = math::TransformVector(inv, origin(p.model[tip]) - center);
            const auto to = math::TransformVector(inv, goal - center);
            if (usable_length(math::Length(from)) && usable_length(math::Length(to))) {
                auto q = math::Normalize(swing(unit_or(from, {}), unit_or(to, {})) *
                                         p.local[i].rotation);
                p.local[i].rotation = constrain_joint(s, i, q, limits);
                detail::build_models(s, p);
            }
            if (i == root)
                break;
        }
        result.error = error();
        if (!math::IsFinite(result.error))
            return false;
        if (result.error > before) {
            unsigned k = 0;
            for (auto i = s.parents[tip];; i = s.parents[i]) {
                p.local[i].rotation = previous[k++];
                if (i == root)
                    break;
            }
            detail::build_models(s, p);
            result.error = before;
            break;
        }
        if (before - result.error <= length * math::Epsilon)
            break;
    }
    result.reached = result.error <= length * tolerance;
    return true;
}

bool solve_fabrik_ik(const Skeleton &s, Pose &pose, BoneIndex root, BoneIndex tip, Vec3 target,
                     math::ConstArrayView<JointLimit> limits, IkResult &result, unsigned iterations,
                     float tolerance) noexcept {
    if (!valid_goal(s, pose, root, tip, target, limits, iterations, tolerance))
        return false;
    BoneIndex ids[129];
    Vec3 points[129];
    float lengths[128];
    Quat initial[128], previous[128];
    unsigned n = 0;
    for (auto id = tip; id != root; id = s.parents[id]) {
        if (id == InvalidBone || n == 128)
            return false;
        ids[n++] = id;
    }
    ids[n] = root;
    std::reverse(ids, ids + n + 1);
    auto location = [&](unsigned i) { return origin(pose.model[ids[i]]); };
    float reach = 0;
    for (unsigned i = 0; i < n; ++i) {
        auto id = ids[i];
        initial[i] = pose.local[id].rotation;
        lengths[i] = math::Length(location(i + 1) - location(i));
        math::Mat4 inverse;
        if (!valid_joint_rotation(initial[i]) || !usable_length(lengths[i]) ||
            !parent_inverse(pose, s.parents[id], inverse))
            return false;
        reach += lengths[i];
    }
    if (!usable_length(reach) || !math::IsFinite(reach * tolerance))
        return false;
    auto restore = [&](const Quat *saved) {
        for (unsigned i = 0; i < n; ++i)
            pose.local[ids[i]].rotation = saved[i];
        detail::build_models(s, pose);
    };
    auto invalid = [&]() {
        restore(initial);
        return false;
    };
    if (limits.size()) {
        for (unsigned i = 0; i < n; ++i)
            pose.local[ids[i]].rotation = constrain_joint(s, ids[i], initial[i], limits);
        detail::build_models(s, pose);
    }
    auto error = [&]() { return math::Length(location(n) - target); };
    IkResult next{error(), 0, false};
    if (!math::IsFinite(next.error))
        return invalid();
    auto anchor = location(0);
    auto axis = unit_or(target - anchor, {1, 0, 0});
    float distance = math::Length(target - anchor);
    while (next.error > reach * tolerance && next.iterations < iterations) {
        for (unsigned i = 0; i <= n; ++i)
            points[i] = location(i);
        // A compressed, exactly straight chain has no unique bend plane.
        // Seed an interior joint in a reproducible perpendicular direction.
        if (!next.iterations && n > 1 && distance < reach) {
            float bend = 0;
            for (unsigned i = 1; i < n; ++i)
                bend = std::max(bend, math::Length(math::Cross(axis, points[i] - anchor)));
            if (bend < reach * math::Epsilon)
                points[n / 2] += perpendicular(axis) * (.1f * reach);
        }
        points[n] = target;
        for (unsigned i = n; i > 0; --i)
            points[i - 1] = points[i] + unit_or(points[i - 1] - points[i], -axis) * lengths[i - 1];
        points[0] = anchor;
        for (unsigned i = 0; i < n; ++i) {
            auto id = ids[i], parent = s.parents[id];
            previous[i] = pose.local[id].rotation;
            auto direction = distance >= reach ? axis : unit_or(points[i + 1] - points[i], axis);
            points[i + 1] = points[i] + direction * lengths[i];
            math::Mat4 inv;
            if (!parent_inverse(pose, parent, inv))
                return invalid();
            auto &t = pose.local[id];
            auto local = unit_or(t.scale * pose.local[ids[i + 1]].position, {});
            auto desired = unit_or(math::TransformVector(inv, direction), {});
            if (math::LengthSquared(local) < .5f || math::LengthSquared(desired) < .5f)
                return invalid();
            auto q = math::Normalize(t.rotation);
            q = math::Normalize(swing(math::Rotate(q, local), desired) * q);
            t.rotation = constrain_joint(s, id, q, limits);
            // Update only the active branch inside an iteration.
            pose.model[id] =
                detail::pose_matrix(t, parent == InvalidBone ? nullptr : &pose.model[parent]);
        }
        pose.model[tip] = detail::pose_matrix(pose.local[tip], &pose.model[ids[n - 1]]);
        ++next.iterations;
        auto after = error();
        if (!math::IsFinite(after))
            return invalid();
        if (after > next.error) {
            restore(previous);
            break;
        }
        auto improvement = next.error - after;
        next.error = after;
        if (improvement <= math::Epsilon * reach || distance >= reach)
            break;
    }
    detail::build_models(s, pose);
    next.error = error();
    next.reached = next.error <= reach * tolerance;
    result = next;
    return true;
}
bool solve_ik_goals(const Skeleton &s, Pose &pose, Pose &scratch,
                    math::ConstArrayView<IkGoal> goals, math::ConstArrayView<JointLimit> limits,
                    math::ArrayView<IkResult> results, unsigned passes, float tolerance) noexcept {
    if (!goals.size() || goals.size() > 32 || !goals.data() || results.size() != goals.size() ||
        !results.data() || &pose == &scratch || !pose.compatible(s) || !scratch.compatible(s) ||
        !passes || passes > 16 || !math::IsFinite(tolerance) || tolerance <= 0)
        return false;
    Vec3 targets[32];
    float spans[32]{};
    IkResult final[32]{};
    for (size_t i = 0; i < goals.size(); ++i) {
        const auto &g = goals[i];
        if (g.tip >= s.bone_count() || g.root >= g.tip || !(g.weight >= 0 && g.weight <= 1) ||
            !finite_vector(g.target))
            return false;
        targets[i] = math::Lerp(origin(pose.model[g.tip]), g.target, g.weight);
        unsigned depth = 0;
        for (auto id = g.tip; id != g.root; id = s.parents[id]) {
            auto parent = s.parents[id];
            if (parent == InvalidBone || ++depth > 128)
                return false;
            spans[i] += math::Length(origin(pose.model[id]) - origin(pose.model[parent]));
        }
    }
    std::copy(pose.local.begin(), pose.local.end(), scratch.local.begin());
    std::copy(pose.model.begin(), pose.model.end(), scratch.model.begin());
    for (unsigned pass = 0; pass < passes; ++pass) {
        for (size_t j = 0; j < goals.size(); ++j) {
            auto i = pass % 2 ? goals.size() - 1 - j : j;
            auto &g = goals[i];
            if (!g.weight)
                continue;
            IkResult step;
            if (!solve_fabrik_ik(s, scratch, g.root, g.tip, targets[i], limits, step, 16,
                                 tolerance))
                return false;
            final[i].iterations += step.iterations;
        }
        bool done = true;
        for (size_t i = 0; i < goals.size(); ++i) {
            final[i].error = math::Length(origin(scratch.model[goals[i].tip]) - targets[i]);
            if (!math::IsFinite(final[i].error))
                return false;
            final[i].reached = final[i].error <= tolerance * spans[i];
            done = done && (!goals[i].weight || final[i].reached);
        }
        if (done)
            break;
    }
    std::copy_n(final, goals.size(), results.data());
    std::copy(scratch.local.begin(), scratch.local.end(), pose.local.begin());
    std::copy(scratch.model.begin(), scratch.model.end(), pose.model.begin());
    return true;
}
} // namespace shinkou::animation
