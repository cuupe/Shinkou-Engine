#include "shinkou/animation/Avatar.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace shinkou::animation::detail {
namespace {
using namespace math;
using Chain = std::vector<BoneIndex>;
struct Body {
    std::vector<Chain> children;
    std::vector<Vec3> points;
    explicit Body(const Skeleton &s) : children(s.bone_count()) {
        Pose pose;
        pose.reset_to_bind_pose(s);
        for (size_t i = 0; i < s.bone_count(); ++i) {
            if (s.parents[i] != InvalidBone)
                children[s.parents[i]].push_back(BoneIndex(i));
            points.push_back(TransformPoint(pose.model[i], {}));
        }
    }
    Chain path(BoneIndex start) const {
        Chain chain{start};
        while (children[chain.back()].size() == 1 && chain.size() < 16)
            chain.push_back(children[chain.back()].front());
        return chain;
    }
    // End at a palm fork or ankle. Ignore a short, forward-facing toe.
    bool limb(Chain chain, BoneIndex branch, bool leg, Vec3 up, Vec3 right, float scale, float side,
              std::array<BoneIndex, 3> &out) const {
        if (chain.size() < 3 || chain.size() >= 16)
            return false;
        if (leg && chain.size() > 3) {
            auto last = points[chain.back()] - points[chain[chain.size() - 2]];
            if (std::abs(Dot(last, up)) < .5f * Length(last))
                chain.pop_back();
        }
        auto first = chain.front(), end = chain.back();
        // Short clavicle followed by two comparable segments.
        if (!leg && chain.size() >= 4 &&
            Length(points[first] - points[branch]) < .25f * Length(points[end] - points[first]) &&
            Length(points[chain[1]] - points[first]) < .22f * Length(points[end] - points[first]))
            first = chain[1];
        auto v = points[end] - points[first];
        auto span = Length(v);
        if (!(span > .28f * scale && span < 2.4f * scale &&
              (leg ? -Dot(v, up) > .75f * span : side * Dot(v, right) > .48f * span)))
            return false;
        BoneIndex mid = InvalidBone;
        for (auto id : chain) {
            if (id <= first || id == end)
                continue;
            auto delta = points[id] - points[first];
            float t = Dot(delta, v) / (span * span);
            if (t < .34f || t > .66f || Length(delta - v * t) > .23f * span)
                continue;
            if (mid != InvalidBone)
                return false;
            mid = id;
        }
        if (mid == InvalidBone)
            return false;
        out = {first, mid, end};
        return true;
    }
    AvatarHints candidate(BoneIndex hip, BoneIndex spine, const Avatar &known) const {
        auto trunk = path(spine);
        auto chest = trunk.back();
        if (children[chest].size() != 3)
            return {};
        auto up = points[chest] - points[hip];
        float height = Length(up);
        if (!(height > 0 && std::isfinite(height)))
            return {};
        up = up * (1.f / height);
        std::array<BoneIndex, 2> legs{}, arms{};
        unsigned n = 0;
        for (auto id : children[hip])
            if (id != spine)
                legs[n++] = id;
        auto across = points[legs[1]] - points[legs[0]];
        auto right = across - up * Dot(up, across);
        auto width = Length(right);
        if (!(width > .04f * height && width < 1.3f * height))
            return {};
        right = right * (1.f / width);
        // Without metadata the engine convention is +X to the character's right.
        bool reversed = right.x < 0;
        if (known.bone("leftUpperLeg") != InvalidBone)
            reversed = known.bone("leftUpperLeg") == legs[1];
        else if (known.bone("rightUpperLeg") != InvalidBone)
            reversed = known.bone("rightUpperLeg") == legs[0];
        else if (std::abs(right.x) < .5f)
            return {};
        if (reversed) {
            right = right * (-1.f);
            std::swap(legs[0], legs[1]);
        }
        BoneIndex head = InvalidBone;
        arms.fill(InvalidBone);
        for (auto id : children[chest]) {
            auto chain = path(id);
            auto delta = points[chain.back()] - points[chest];
            if (Dot(delta, up) > .15f * height && std::abs(Dot(delta, right)) < .18f * height) {
                if (head != InvalidBone)
                    return {};
                head = chain.back();
            } else {
                auto side = Dot(delta, right) > 0 ? 1 : 0;
                if (arms[side] != InvalidBone)
                    return {};
                arms[side] = id;
            }
        }
        if (head == InvalidBone || arms[0] == InvalidBone || arms[1] == InvalidBone)
            return {};
        AvatarHints result = {{"hips", hip}, {"spine", spine}, {"head", head}};
        if (chest != spine)
            result.emplace_back("chest", chest);
        for (bool leg : {true, false}) {
            float other = 0;
            for (int i = 0; i < 2; ++i) {
                float sign = i ? 1.f : -1.f;
                if (leg && sign * Dot(points[legs[i]] - points[hip], right) < width * .15f)
                    return {};
                std::array<BoneIndex, 3> joints;
                if (!limb(path(leg ? legs[i] : arms[i]), chest, leg, up, right, height, sign,
                          joints))
                    return {};
                float span = Length(points[joints[2]] - points[joints[0]]);
                if (i && (span < .7f * other || span > 1.4f * other))
                    return {};
                other = span;
                std::string side = i ? "right" : "left";
                result.emplace_back(side + (leg ? "UpperLeg" : "UpperArm"), joints[0]);
                result.emplace_back(side + (leg ? "LowerLeg" : "LowerArm"), joints[1]);
                result.emplace_back(side + (leg ? "Foot" : "Hand"), joints[2]);
            }
        }
        for (auto &[key, id] : result) {
            auto prior = known.bone(key);
            if (prior != InvalidBone && prior != id)
                return {};
            if (auto j = known.joint(id); j && j->slot != key)
                return {};
        }
        return result;
    }
};
} // namespace
AvatarHints infer_humanoid(const Skeleton &s, const Avatar &known) {
    if (s.bone_count() < 15 || s.bindPose.empty())
        return {};
    Body body(s);
    AvatarHints result;
    for (size_t i = 0; i < body.children.size(); ++i) {
        if (body.children[i].size() != 3)
            continue;
        for (auto spine : body.children[i]) {
            auto candidate = body.candidate(BoneIndex(i), spine, known);
            if (candidate.empty())
                continue;
            if (!result.empty())
                return {};
            result = std::move(candidate);
        }
    }
    return result;
}
} // namespace shinkou::animation::detail
