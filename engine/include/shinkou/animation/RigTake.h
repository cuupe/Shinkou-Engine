#pragma once
#include "shinkou/animation/Avatar.h"
#include <memory>
namespace shinkou::animation {
struct IkChain {
    BoneIndex goal{InvalidBone}, tip{InvalidBone};
    unsigned iterations{};
    float angle{};
    std::vector<BoneIndex> links;
    std::vector<JointLimit> limits;
    std::vector<FloatKey> switches;
    bool active{true}, enabled{true};
};
// Source data is immutable. Editors publish validated copies at frame boundaries.
struct RigTake {
    std::shared_ptr<const Skeleton> skeleton;
    std::shared_ptr<const AnimationClip> original, clip;
    AvatarHints hints;
    std::vector<IkChain> chains;
    Pose pose;
    float time{}, offset{};
    std::string name;
    // A format may supply an exact sampler for unmodified local channels.
    // Tracks are still exposed for key editing. A set bit selects the edited track.
    std::function<math::Transform(BoneIndex, float)> nativeCurves;
    std::vector<unsigned char> channelOverrides;
    bool allowScale{true};
    bool uses_native_curve(BoneIndex bone, int channel) const noexcept {
        return nativeCurves && channel >= 0 && channel < 3 && bone < channelOverrides.size() &&
               !(channelOverrides[bone] & (1u << channel));
    }
};
enum class KeyAction { Insert, Erase, Move };
// Channel 0, 1 and 2 correspond to local position, rotation and scale.
bool edit_key(BoneTrack &, unsigned channel, KeyAction, float time, float destination,
              const math::Transform &value, float duration);
} // namespace shinkou::animation
