#include "shinkou/animation/RigTake.h"
#include <algorithm>
#include <cmath>
namespace shinkou::animation {
bool edit_key(BoneTrack &t, unsigned channel, KeyAction action, float time, float dest,
              const math::Transform &v, float duration) {
    if (!std::isfinite(duration) || !std::isfinite(time) || !std::isfinite(dest) || time < 0 ||
        time > duration || dest < 0 || dest > duration)
        return false;
    auto change = [&](auto &keys, auto &slopes, Interpolation mode, auto value) {
        const bool cubic = mode == Interpolation::CubicSpline;
        if (cubic ? slopes.size() != keys.size() : !slopes.empty())
            return false;
        const auto find = [&](float s) {
            return std::lower_bound(keys.begin(), keys.end(), s,
                                    [](const auto &k, float time) { return k.time < time; });
        };
        auto at = find(time);
        const bool present = at != keys.end() && at->time == time;
        if (action == KeyAction::Insert && present) {
            at->value = value;
            return true;
        }
        if (action != KeyAction::Insert && !present)
            return false;
        typename std::decay_t<decltype(slopes)>::value_type slope{};
        if (action == KeyAction::Move) {
            auto target = find(dest);
            if (target != keys.end() && target->time == dest)
                return false;
            value = at->value;
        }
        if (present) {
            if (cubic) {
                auto p = slopes.begin() + (at - keys.begin());
                slope = *p;
                slopes.erase(p);
            }
            keys.erase(at);
            if (action == KeyAction::Erase)
                return true;
        }
        const float stamp = action == KeyAction::Move ? dest : time;
        auto pos = find(stamp);
        if (cubic)
            slopes.insert(slopes.begin() + (pos - keys.begin()), slope);
        keys.insert(pos, {stamp, value});
        return true;
    };
    switch (channel) {
    case 0:
        return std::isfinite(math::LengthSquared(v.position)) &&
               change(t.positions, t.positionTangents, t.positionInterpolation, v.position);
    case 1:
        return math::LengthSquared(v.rotation) > math::Epsilon * math::Epsilon &&
               std::isfinite(math::LengthSquared(v.rotation)) &&
               change(t.rotations, t.rotationTangents, t.rotationInterpolation,
                      math::Normalize(v.rotation));
    case 2:
        return std::isfinite(math::LengthSquared(v.scale)) &&
               change(t.scales, t.scaleTangents, t.scaleInterpolation, v.scale);
    default:
        return false;
    }
}
} // namespace shinkou::animation
