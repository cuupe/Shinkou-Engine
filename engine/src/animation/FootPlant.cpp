#include "shinkou/animation/FootPlant.h"
#include "AnimationInternal.h"
#include <algorithm>
#include <cmath>

namespace shinkou::animation {
namespace {
using namespace math;
Vec3 position(const Pose &p, BoneIndex i) {
    return TransformPoint(p.model[i], {});
}
bool finite(Vec3 v) {
    return IsFinite(LengthSquared(v));
}
bool direction(Vec3 v, Vec3 &out) {
    const auto length = Length(v);
    if (!IsFinite(length) || length < (std::numeric_limits<float>::min)())
        return false;
    out = v * (1.f / length);
    return finite(out);
}
bool below(const Skeleton &s, BoneIndex child, BoneIndex parent) {
    if (parent >= s.bone_count() || child >= s.bone_count() || child == parent)
        return false;
    for (auto i = s.parents[child]; i != InvalidBone; i = s.parents[i])
        if (i == parent)
            return true;
    return false;
}
bool valid_limb(const Skeleton &s, const Pose &p, BoneIndex upper, BoneIndex foot) {
    for (auto i = foot;; i = s.parents[i]) {
        const auto &t = p.local[i];
        const float n = LengthSquared(t.rotation);
        if (!IsFinite(n) || n < Epsilon * Epsilon || !finite(t.position))
            return false;
        if (i != foot) {
            auto v = t.scale;
            if (!finite(v) || v.x == 0 || std::abs(v.y - v.x) > std::abs(v.x) * 1e-5f ||
                std::abs(v.z - v.x) > std::abs(v.x) * 1e-5f)
                return false;
        }
        if (i == upper)
            return true;
    }
}
} // namespace
bool FootPlantSolver::bind(const Skeleton &src, const Avatar &from, const Skeleton &dst,
                           const Avatar &to) {
    if (!src.valid() || !dst.valid() || !from.ready() || !to.ready() ||
        from.kind != AvatarKind::Humanoid || to.kind != AvatarKind::Humanoid)
        return false;
    FootPlantSolver next;
    Pose a, b;
    a.reset_to_bind_pose(src);
    b.reset_to_bind_pose(dst);
    auto basis = [](const Skeleton &s, const Avatar &avatar, const Pose &p, Vec3 &up) {
        auto head = avatar.bone("head"), hips = avatar.bone("hips");
        return head < s.bone_count() && hips < s.bone_count() &&
               direction(position(p, head) - position(p, hips), up);
    };
    if (!basis(src, from, a, next.sourceUp_) || !basis(dst, to, b, next.targetUp_))
        return false;
    next.hips_ = to.bone("hips");
    for (int k = 0; k < 2; ++k) {
        std::string side = k ? "right" : "left";
        auto &l = next.legs_[k];
        l.sourceFoot = from.bone(side + "Foot");
        l.foot = to.bone(side + "Foot");
        l.knee = to.bone(side + "LowerLeg");
        l.upper = to.bone(side + "UpperLeg");
        auto upper = from.bone(side + "UpperLeg"), knee = from.bone(side + "LowerLeg");
        if (!below(src, l.sourceFoot, knee) || !below(src, knee, upper) ||
            !below(dst, l.foot, l.knee) || !below(dst, l.knee, l.upper) ||
            !below(dst, l.upper, next.hips_) || !valid_limb(dst, b, l.upper, l.foot))
            return false;
        auto length = [](const Pose &p, BoneIndex top, BoneIndex mid, BoneIndex end) {
            auto a = Length(position(p, top) - position(p, mid)),
                 b = Length(position(p, end) - position(p, mid));
            return std::min(a, b) > 1e-6f * (a + b) ? a + b : 0.f;
        };
        l.sourceLength = length(a, upper, knee, l.sourceFoot);
        l.targetLength = length(b, l.upper, l.knee, l.foot);
        if (!(l.sourceLength > 0 && l.targetLength > 0 &&
              IsFinite(l.sourceLength + l.targetLength)))
            return false;
        l.sourceFloor = Dot(position(a, l.sourceFoot), next.sourceUp_);
        l.targetFloor = Dot(position(b, l.foot), next.targetUp_);
    }
    const auto left = next.legs_[0].upper, right = next.legs_[1].upper;
    if (below(dst, left, right) || below(dst, right, left) ||
        !direction(Cross(position(b, right) - position(b, left), next.targetUp_), next.forward_))
        return false;
    next.source_ = &src;
    next.target_ = &dst;
    *this = next;
    return true;
}
bool FootPlantSolver::apply(const Pose &source, Pose &out, float time, FootPlantState &state,
                            const FootPlantSettings &opt) const noexcept {
    if (!source_ || &source == &out || source.model.size() != source_->bone_count() ||
        out.model.size() != target_->bone_count() || out.local.size() != out.model.size() ||
        !IsFinite(time) || time < 0 || !IsFinite(opt.groundOffset) ||
        !(opt.contactHeight >= 0 && opt.contactHeight <= 1 && opt.contactSpeed >= 0 &&
          opt.contactSpeed <= 10 && opt.fadeSeconds >= 0 && opt.fadeSeconds <= 1 &&
          opt.maxHipDrop >= 0 && opt.maxHipDrop <= 1))
        return false;
    if (!IsFinite(state.time))
        return false;
    auto next = state;
    const bool restart = state.time < 0 || time < state.time || time - state.time > .25f;
    if (restart)
        next.reset();
    const float dt = restart ? 0.f : time - state.time;
    next.time = time;
    next.hipDrop = 0;
    Vec3 goals[2];
    const auto &s = *target_;
    for (int k = 0; k < 2; ++k) {
        const auto &leg = legs_[k];
        auto &f = next.feet[k];
        if (!finite(f.previous) || !finite(f.anchor) || !(f.weight >= 0 && f.weight <= 1))
            return false;
        const auto input = position(source, leg.sourceFoot), ankle = position(out, leg.foot);
        const auto top = position(out, leg.upper), knee = position(out, leg.knee);
        if (!finite(input) || !finite(ankle) || !finite(knee) || !finite(top) ||
            !valid_limb(s, out, leg.upper, leg.foot))
            return false;
        const float height = (Dot(input, sourceUp_) - leg.sourceFloor) / leg.sourceLength;
        const float speed = dt > 0 ? Length(input - f.previous) / (dt * leg.sourceLength) : 0.f;
        f.previous = input;
        // Hysteresis suppresses chatter near the contact boundary.
        const float margin = f.planted ? 1.65f : 1.f;
        bool plant = opt.contact[k] == FootContact::Plant ||
                     (opt.contact[k] == FootContact::Detect &&
                      (dt == 0 && !restart ? f.planted
                                           : std::abs(height) <= opt.contactHeight * margin &&
                                                 speed <= opt.contactSpeed * margin));
        if (plant && !f.planted)
            f.anchor =
                ankle + targetUp_ * (leg.targetFloor + opt.groundOffset - Dot(ankle, targetUp_));
        if (plant && f.planted) {
            // Preserve tangential lock when the caller changes the support height.
            f.anchor += targetUp_ * (leg.targetFloor + opt.groundOffset - Dot(f.anchor, targetUp_));
        }
        f.planted = plant;
        const auto fade = restart || opt.fadeSeconds == 0 ? 1.f : dt / opt.fadeSeconds;
        f.weight = std::clamp(f.weight + (plant ? fade : -fade), 0.f, 1.f);
        f.error = 0;
        goals[k] = ankle + (f.anchor - ankle) * f.weight;
        if (!finite(goals[k]))
            return false;
        if (f.weight == 0)
            continue;
        // Lower the pelvis just enough to accommodate the longest reach.
        const auto reach = Length(top - knee) + Length(knee - ankle);
        const auto offset = top - goals[k];
        const auto vertical = Dot(offset, targetUp_);
        const auto lateral = offset - targetUp_ * vertical;
        const float available = std::sqrt(std::max(0.f, reach * reach - LengthSquared(lateral)));
        next.hipDrop = std::max(next.hipDrop, vertical - available);
    }
    next.hipDrop = std::min(
        next.hipDrop, opt.maxHipDrop * std::min(legs_[0].targetLength, legs_[1].targetLength));
    if (next.feet[0].weight == 0 && next.feet[1].weight == 0) {
        state = next;
        return true;
    }
    // A failed solve must not leave half of a bilateral correction in the pose.
    const auto oldHip = out.local[hips_].position;
    Quat rotations[2][3];
    for (int k = 0; k < 2; ++k) {
        auto &leg = legs_[k];
        rotations[k][0] = out.local[leg.upper].rotation;
        rotations[k][1] = out.local[leg.knee].rotation;
        rotations[k][2] = out.local[leg.foot].rotation;
    }
    if (next.hipDrop > 0) {
        Mat4 inv;
        if (!detail::inverse_parent_basis(out, s.parents[hips_], inv))
            return false;
        auto hip = oldHip - TransformVector(inv, targetUp_ * next.hipDrop);
        if (!finite(hip))
            return false;
        out.local[hips_].position = hip;
        detail::build_models(s, out);
    }
    for (int k = 0; k < 2; ++k) {
        auto &leg = legs_[k];
        if (Length(position(out, leg.foot) - goals[k]) <= leg.targetLength * 1e-6f)
            continue;
        if (!detail::plant_leg(s, out, leg.upper, leg.knee, leg.foot, goals[k], forward_)) {
            out.local[hips_].position = oldHip;
            for (int j = 0; j < 2; ++j) {
                auto &l = legs_[j];
                out.local[l.upper].rotation = rotations[j][0];
                out.local[l.knee].rotation = rotations[j][1];
                out.local[l.foot].rotation = rotations[j][2];
            }
            detail::build_models(s, out);
            return false;
        }
    }
    detail::build_models(s, out);
    for (int k = 0; k < 2; ++k)
        next.feet[k].error = Length(position(out, legs_[k].foot) - goals[k]);
    state = next;
    return true;
}
} // namespace shinkou::animation
