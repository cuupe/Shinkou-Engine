#pragma once

#include "shinkou/GameObject.h"
#include "shinkou/animation/AnimationController.h"

namespace shinkou::animation { struct AvatarProfile; }
namespace shinkou::components {

// Regular and ECS GameObjects use the same authoring component. For crowds driven
// entirely by chunks, use AnimationEcsSystem instead of ticking the same actor twice.
class AnimatorComponent final : public Component {
    friend class IkModifier;
    struct Socket {
        ObjectId target;
        animation::BoneIndex bone;
    };
    std::variant<animation::Animator, animation::AnimationController> driver_;
    std::vector<Socket> sockets_;
    FrameIndex frame_{};
    // Allocated only when a pose modifier is present. A deferred sample or
    // interrupted transition must never use the previous solved pose as input.
    animation::Pose ikSource_;
    const animation::AvatarProfile *profile_{}; // owned by the driver's retained resource
    bool ikApplied_{};
    void prepare_ik();
    void reset_ik() noexcept;
    void swap_ik_pose() noexcept;
    void solve_ik(bool seek) noexcept;
    void clear_step() noexcept;
    void publish_sockets(const animation::Pose &pose) noexcept;

  public:
    // The host resolves the resource key after scene load. The document
    // restores socket references before that first resource binding.
    std::string asset;
    float speed{1};
    bool playing{true};
    animation::PlaybackMode mode{animation::PlaybackMode::Loop}; // single clip only
    std::uint32_t interval{1}, phase{}; // zero interval advances only events and motion
    bool applyRootMotion{true};

    std::string_view type_name() const noexcept override {
        return "Animator";
    }
    // Resources are retained. A pre-bound controller follows the native contract:
    // its immutable state machine, skeleton and clips must outlive this binding.
    bool bind(std::shared_ptr<const animation::AnimationResource> resource);
    bool bind(animation::AnimationController controller);
    void unbind() noexcept;
    const animation::Animator *player() const noexcept;
    animation::AnimationController *controller() noexcept;
    bool set_root_motion(animation::BoneIndex root, bool removeFromPose = true) noexcept;
    // Targets must be direct children. Sampled model-space poses become their local TRS.
    bool bind_bone(animation::BoneIndex bone, GameObject &child);
    bool unbind_bone(const GameObject &child) noexcept;
    bool seek(Seconds time) noexcept; // single clip only

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds dt) override;
    void on_disable() override;
    void on_detach() override { reset_ik(); }
};

struct TransformKey {
    float time; // normalized, strictly between the authored endpoints 0 and 1
    math::Transform value;
};

class TransformAnimationComponent final : public Component {
    std::vector<TransformKey> keys_;
    double phase_{};
    void sample() noexcept;

  public:
    math::Transform from{}, to{};
    Seconds duration{1};
    float speed{1};
    bool playing{true};
    animation::PlaybackMode mode{animation::PlaybackMode::Loop};

    std::string_view type_name() const noexcept override {
        return "TransformAnimation";
    }
    // Passing an empty list restores the two-key track.
    // Invalid or unordered keys keep the previous track.
    bool set_keys(std::vector<TransformKey> keys);
    bool seek(Seconds time) noexcept;

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds dt) override;
};

class SpriteAnimationComponent final : public Component {
    double phase_{}; // elapsed frames, reduced each tick even on long-running loops

  public:
    std::uint32_t firstFrame{}, frameCount{1};
    float framesPerSecond{12}, speed{1};
    bool playing{true};
    animation::PlaybackMode mode{animation::PlaybackMode::Loop};

    std::string_view type_name() const noexcept override {
        return "SpriteAnimation";
    }
    // Absolute atlas index. Ping-pong visits each end frame once per turn.
    std::uint32_t frame() const noexcept;
    bool seek(Seconds time) noexcept;

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds dt) override;
};

void register_animation_components(World &world);

} // namespace shinkou::components
