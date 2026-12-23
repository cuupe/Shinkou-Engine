#pragma once
#include "shinkou/animation/AnimationRig.h"
#include <functional>
namespace shinkou::animation {
using AvatarHints = std::vector<std::pair<std::string, BoneIndex>>;
enum class AvatarKind { Automatic, Humanoid, Generic };
enum class BoneEvidence { Missing, Declared, Alias, Hierarchy, Ambiguous, Invalid, Manual };
struct AvatarJoint {
    std::string slot;
    BoneIndex bone{InvalidBone};
    BoneEvidence evidence{};
    bool required{};
};
// A profile never renumbers the skeleton. Overrides take precedence over file metadata.
struct Avatar {
    AvatarKind kind{AvatarKind::Generic};
    std::vector<AvatarJoint> joints;
    std::size_t mapped{}, missingRequired{};
    bool ready() const noexcept {
        return mapped && !missingRequired;
    }
    BoneIndex bone(std::string_view slot) const noexcept;
    const AvatarJoint *joint(BoneIndex index) const noexcept;
    static Avatar detect(const Skeleton &, const AvatarHints &metadata = {},
                         const AvatarHints &manual = {}, AvatarKind kind = AvatarKind::Automatic);
};
struct AvatarScratch {
    std::vector<math::Quat> sourceRotations, targetRotations;
    void resize(const Skeleton &a, const Skeleton &b);
};
// Bind once. Scratch and output are private to each player. Both skeletons must outlive this
// binding and stay immutable. Input poses must have current model matrices (update_model_matrices
// after FK edits).
class AvatarTransfer {
    struct Link {
        BoneIndex source{InvalidBone};
        math::Quat post{};
    };
    std::vector<Link> links_;
    std::vector<unsigned char> sourceMirror_, targetMirror_;
    const Skeleton *source_{}, *target_{};
    math::Quat basis_{};
    math::Vec3 sourceOrigin_{}, targetOrigin_{};
    BoneIndex hips_{InvalidBone};
    float ratio_{1};
    std::size_t count_{};
    RetargetMap generic_;

  public:
    bool bind(const Skeleton &, const Avatar &, const Skeleton &, const Avatar &,
              bool correctLimbs = true);
    bool apply(const Pose &source, Pose &out, AvatarScratch &) const noexcept;
    std::size_t matched() const noexcept {
        return count_;
    }
    float translation_scale() const noexcept {
        return ratio_;
    }
    // For clip authoring. Resample nonlinear conversions and retain the end point.
    bool bake(const AnimationClip &, AnimationClip &, unsigned rate = 60) const;
    // Optional authoring pass. Return false to discard the entire take.
    // A native motion provider owns its evaluation state. The returned pose
    // must remain valid until the next sample. Null aborts without publishing.
    using PoseSampler = std::function<const Pose *(float)>;
    using PoseFilter = std::function<bool(const Pose &, Pose &, float)>;
    bool bake(const AnimationClip &, AnimationClip &, unsigned rate, const PoseFilter &,
              const PoseSampler &source = {}) const;
};
} // namespace shinkou::animation
