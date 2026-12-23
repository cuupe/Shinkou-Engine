#pragma once
#include "shinkou/animation/AnimationBlendSpace.h"
#include "shinkou/animation/Avatar.h"
#include <iosfwd>

namespace shinkou::animation {
enum class BodyRegion {
    Full,
    Upper,
    Lower,
    Head,
    LeftArm,
    RightArm,
    LeftLeg,
    RightLeg,
    LeftHand,
    RightHand
};

// Empty weights select the full rig. Presets include helper bones in selected branches.
struct AvatarMask {
    std::vector<float> weights;
    bool valid_for(const Skeleton &) const noexcept;
    bool paint(const Skeleton &, BoneIndex, float weight, bool descendants);
    bool select(const Skeleton &, const Avatar &, BodyRegion);
    float at(BoneIndex bone) const noexcept {
        return weights.empty() ? 1.f : (bone < weights.size() ? weights[bone] : 0.f);
    }
};
bool write_mask(std::ostream &, const Skeleton &, const AvatarMask &);
bool read_mask(std::istream &, const Skeleton &, AvatarMask &);
bool matching_rig(const Skeleton &, const Skeleton &);

struct LayerChannels {
    bool translation{true}, rotation{true}, scale{true};
};
struct MotionLayer {
    // Exactly one source. A BlendSpace borrows its clips and skeleton through playback.
    std::shared_ptr<const AnimationClip> clip;
    std::shared_ptr<const BlendSpace> space;
    math::Vec2 parameter{};
    AvatarMask mask;
    LayerMode mode{LayerMode::Override};
    LayerChannels channels;
    float weight{1}, speed{1}, offset{}; // offset in cycles
    PlaybackMode playback{PlaybackMode::Once};
    bool syncPhase{true}, firstFrame{}, enabled{true};
    // Normalized base time, linear weight multiplier. Empty means 1.
    std::vector<FloatKey> envelope;
};

// Ordered, sparse clip and blend-space layers. Only authored channels contribute.
// The base controls events, scalar curves, root motion and the transport clock.
class AnimationLayers {
    friend class Animator;
    struct Joint {
        BoneIndex id;
        float weight;
    };
    struct Entry {
        MotionLayer layer;
        std::vector<Joint> joints;
    };
    std::vector<Entry> entries_;
    std::uint32_t signature_{};
    AnimationLayers() = default;

  public:
    static constexpr std::size_t MaxLayers = 32;
    static std::shared_ptr<const AnimationLayers> compile(const Skeleton &,
                                                          std::vector<MotionLayer>);
    std::size_t size() const noexcept {
        return entries_.size();
    }
    const MotionLayer &layer(std::size_t index) const noexcept {
        return entries_[index].layer;
    }
};
// Preserve the original base keys (including tangents) for untouched channels.
bool bake_layers(const Skeleton &, const AnimationClip &, std::shared_ptr<const AnimationLayers>,
                 AnimationClip &, unsigned rate = 60);
// Editable clip stacks are bound to a rig. Live parameter spaces remain runtime inputs.
bool write_layers(std::ostream &, const Skeleton &, const std::vector<MotionLayer> &);
bool read_layers(std::istream &, const Skeleton &, std::vector<MotionLayer> &);
} // namespace shinkou::animation
