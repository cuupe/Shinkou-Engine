#pragma once
#include "shinkou/animation/Avatar.h"
#include <iosfwd>
#include <memory>

namespace shinkou::animation {
// Rig-specific settings, shared by takes. Imported declarations remain separate from overrides.
struct AvatarProfile {
    AvatarKind kind{AvatarKind::Automatic};
    AvatarHints declarations, overrides;
    std::vector<JointLimit> limits;
    std::vector<math::Quat> reference;
    bool valid_for(const Skeleton &) const;
    Avatar resolve(const Skeleton &) const;
};

struct AnimationAsset {
    Skeleton skeleton;
    AvatarProfile profile;
    AnimationClip clip;
    bool valid() const;
};

// A format adapter supplies immutable input and, optionally, an isolated pose
// evaluator. Finish import while that provider is loaded. Only native data is published.
struct AnimationSource {
    std::shared_ptr<const Skeleton> skeleton;
    std::shared_ptr<const AnimationClip> clip;
    AvatarProfile profile;
    AvatarTransfer::PoseSampler sample;
    bool import(AnimationAsset &destination, unsigned rate = 60) const;
};

// Validate exactly once on publication. No writable alias is exposed to players.
class AnimationResource final {
    AnimationAsset asset_;
    explicit AnimationResource(AnimationAsset asset) : asset_(std::move(asset)) {
    }

  public:
    AnimationResource(const AnimationResource &) = delete;
    AnimationResource &operator=(const AnimationResource &) = delete;
    static std::shared_ptr<const AnimationResource> publish(AnimationAsset);
    static std::shared_ptr<const AnimationResource> load(std::istream &);
    const AnimationAsset &asset() const noexcept {
        return asset_;
    }
};

// All readers replace the destination only after complete validation.
bool write_skeleton(std::ostream &, const Skeleton &);
bool read_skeleton(std::istream &, Skeleton &);
bool write_avatar(std::ostream &, const Skeleton &, const AvatarProfile &);
bool read_avatar(std::istream &, const Skeleton &, AvatarProfile &);
// Self-contained SANM. The same file supports paged playback with AnimationStream.
bool write_animation(std::ostream &, const Skeleton &, const AnimationClip &,
                     const AvatarProfile & = {}, float pageSeconds = 1);
bool read_animation(std::istream &, AnimationAsset &);

// Capture the actual evaluated local pose, including helper bones, scale and constraints.
// The clip supplies duration, events, name and scalar curves. No provider is retained.
bool capture_animation(const Skeleton &, const AnimationClip &, const AvatarTransfer::PoseSampler &,
                       AnimationClip &, unsigned rate = 60);
} // namespace shinkou::animation
