#pragma once

#include "shinkou/Math.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace shinkou::animation {

using BoneIndex = std::uint16_t;
constexpr BoneIndex InvalidBone = std::numeric_limits<BoneIndex>::max();

struct Skeleton {
    std::vector<BoneIndex> parents;
    std::vector<math::Transform> bindPose;
    std::vector<math::Mat4> inverseBindMatrices;
    std::vector<std::string> names;

    bool valid() const noexcept;
    std::size_t bone_count() const noexcept {
        return parents.size();
    }
    BoneIndex find_bone(std::string_view name) const noexcept;
};

struct Pose {
    std::vector<math::Transform> local;
    std::vector<math::Mat4> model;

    void resize(std::size_t boneCount);
    void reset_to_bind_pose(const Skeleton &skeleton);
    bool compatible(const Skeleton &skeleton) const noexcept;
};

// Rebuild after editing local transforms. Both buffers must already be sized.
bool update_model_matrices(const Skeleton &skeleton, Pose &pose) noexcept;

enum class Interpolation : std::uint8_t { Linear, Step, CubicSpline };

// Derivatives per second, including the w component of quaternion curves.
template <class T> struct Tangents {
    T in{}, out{};
};
template <> struct Tangents<math::Quat> {
    math::Quat in{0, 0, 0, 0}, out{0, 0, 0, 0};
};

struct FloatKey {
    using value_type = float;
    float time{}, value{};
};

struct FloatCurve {
    std::string name;
    std::vector<FloatKey> keys;
    Interpolation interpolation{Interpolation::Linear};
    std::vector<Tangents<float>> tangents;
};

struct AnimationEvent {
    float time{};
    std::uint32_t id{};
    float payload{};
};

struct Vec3Key {
    using value_type = math::Vec3;
    float time{0.0f};
    math::Vec3 value{};
};

struct QuatKey {
    using value_type = math::Quat;
    float time{0.0f};
    math::Quat value{};
};

struct BoneTrack {
    std::vector<Vec3Key> positions;
    std::vector<QuatKey> rotations;
    std::vector<Vec3Key> scales;
    Interpolation positionInterpolation{Interpolation::Linear};
    Interpolation rotationInterpolation{Interpolation::Linear};
    Interpolation scaleInterpolation{Interpolation::Linear};
    std::vector<Tangents<math::Vec3>> positionTangents;
    std::vector<Tangents<math::Quat>> rotationTangents;
    std::vector<Tangents<math::Vec3>> scaleTangents;
};

struct SampleCursor {
    std::size_t position{0};
    std::size_t rotation{0};
    std::size_t scale{0};
    float lastTime{-std::numeric_limits<float>::infinity()};

    void reset() noexcept {
        position = rotation = scale = 0;
        lastTime = -std::numeric_limits<float>::infinity();
    }
};

class AnimationClip {
    std::string name_;
    float duration_{0.0f};
    std::vector<BoneTrack> tracks_;

  public:
    // Authored in ascending time order. Equal-time events retain insertion order on forward play.
    std::vector<AnimationEvent> events;
    std::vector<FloatCurve> curves;

    AnimationClip() = default;
    explicit AnimationClip(std::size_t boneCount) : tracks_(boneCount) {
    }

    void set_name(std::string name) {
        name_ = std::move(name);
    }
    std::string_view name() const noexcept {
        return name_;
    }
    void set_duration(float duration) noexcept {
        duration_ = math::IsFinite(duration) && duration > 0.0f ? duration : 0.0f;
    }
    float duration() const noexcept {
        return duration_;
    }
    void resize_tracks(std::size_t boneCount) {
        tracks_.resize(boneCount);
    }
    std::size_t track_count() const noexcept {
        return tracks_.size();
    }
    BoneTrack &track(std::size_t bone) noexcept {
        return tracks_[bone];
    }
    const BoneTrack &track(std::size_t bone) const noexcept {
        return tracks_[bone];
    }
    bool valid_for(const Skeleton &skeleton) const noexcept;
    // Authoring/import only. Collapse equal-value runs without changing duration or event times.
    // Cubic channels retain their derivatives. Returns the number of removed keys.
    std::size_t compact_constant_keys();
    float sample_curve(std::size_t index, float time, float fallback = 0) const noexcept;

    // Single-joint authoring query. Use sample() for full poses.
    math::Transform sample_local(const Skeleton &, BoneIndex, float time) const noexcept;
    void sample(const Skeleton &skeleton, float time, Pose &output,
                std::vector<SampleCursor> &cursors) const noexcept;
};

enum class PlaybackMode : std::uint8_t { Once, Loop, PingPong };

struct RootMotion {
    math::Vec3 translation{};
    math::Quat rotation{};
};

class AnimationResource;
class AnimationLayers;
enum class RootRotation : std::uint8_t { Full, Yaw, None };
struct RootMotionChannels {
    bool x{true}, y{true}, z{true};
    RootRotation rotation{RootRotation::Full};
};

// Raw bindings borrow immutable assets through all fades. bind_resource retains its
// source until release or the next bind_resource, including when copied into ECS.
class Animator {
    friend class AnimationController;
    friend class AnimationLayers;
    struct LayerState {
        std::vector<SampleCursor> cursors;
        math::Vec2 parameter{};
        float weight{};
    };
    std::shared_ptr<const AnimationLayers> layers_;
    std::vector<LayerState> layerStates_;
    std::vector<math::Transform> unlayered_;
    void apply_layers() noexcept;
    friend class AnimationPage;
    bool evaluate_tracks(const AnimationClip *page, const AnimationClip *outgoingPage) noexcept;
    void cross_fade_validated(const AnimationClip &clip, float seconds, float startTime);
    std::shared_ptr<const AnimationResource> resource_;
    const Skeleton *skeleton_{nullptr};
    const AnimationClip *clip_{nullptr};
    Pose pose_{};
    std::vector<SampleCursor> cursors_;
    double time_{0.0};
    float speed_{1.0f};
    PlaybackMode mode_{PlaybackMode::Loop};
    bool playing_{true};
    bool forward_{true};

    bool dirty_{false};
    const AnimationClip *outgoing_{nullptr};
    std::vector<SampleCursor> outgoingCursors_;
    std::vector<math::Transform> fadeSource_;
    double outgoingTime_{}, fadeElapsed_{}, fadeDuration_{};
    bool outgoingForward_{true};
    PlaybackMode outgoingMode_{PlaybackMode::Loop};
    float outgoingSpeed_{1};
    BoneIndex root_{InvalidBone};
    bool removeRoot_{true};
    RootMotionChannels rootChannels_{};
    RootMotion motion_{};
    std::array<AnimationEvent, 32> fired_{};
    std::size_t firedCount_{};
    bool overflow_{};

    void clear_step() noexcept;
    void cancel_fade() noexcept;
    void collect_events(double from, bool forward, double delta) noexcept;

  public:
    Animator() = default;
    explicit Animator(const Skeleton &skeleton) {
        set_skeleton(skeleton);
    }

    // Retain reusable per-instance buffers. A new binding starts playing at zero.
    bool bind_resource(std::shared_ptr<const AnimationResource>);
    void release() noexcept;
    // Share the immutable plan. Each actor owns the controls and sampling cursors.
    // Changes are visible on the next evaluation, including update(0) for paused actors.
    bool set_layers(std::shared_ptr<const AnimationLayers>);
    const auto &layers() const noexcept { return layers_; }
    bool set_layer_weight(std::size_t index, float weight) noexcept;
    bool set_layer_parameter(std::size_t index, math::Vec2 value) noexcept;
    bool set_skeleton(const Skeleton &skeleton) noexcept;
    bool set_clip(const AnimationClip *clip) noexcept;
    bool cross_fade(const AnimationClip &clip, float seconds, float startTime = 0);
    bool transitioning() const noexcept { return fadeDuration_ > 0; }
    // A null outgoing clip during a fade means an interrupted, frozen source.
    const AnimationClip *outgoing_clip() const noexcept { return outgoing_; }
    float outgoing_time() const noexcept { return static_cast<float>(outgoingTime_); }
    // Only a hierarchy root can be extracted. InvalidBone disables extraction.
    bool set_root_motion(BoneIndex root, bool removeFromPose = true) noexcept;
    bool set_root_motion(BoneIndex root, RootMotionChannels channels,
                         bool removeFromPose = true) noexcept;
    const RootMotion &root_motion() const noexcept { return motion_; }
    math::ConstArrayView<AnimationEvent> events() const noexcept {
        return {fired_.data(), firedCount_};
    }
    bool events_overflowed() const noexcept { return overflow_; }
    void play() noexcept {
        playing_ = true;
    }
    void pause() noexcept {
        playing_ = false;
    }
    void stop() noexcept;
    void seek(float time) noexcept;
    // Each advance replaces the event window and root delta. evaluate may be deferred for LOD.
    void advance(float deltaSeconds) noexcept;
    void evaluate() noexcept;
    void update(float deltaSeconds) noexcept;

    void set_speed(float speed) noexcept {
        speed_ = speed;
    }
    void set_playback_mode(PlaybackMode mode) noexcept {
        if (mode_ != mode)
            forward_ = true;
        mode_ = mode;
    }
    float time() const noexcept {
        return static_cast<float>(time_);
    }
    bool playing() const noexcept {
        return playing_;
    }
    const Skeleton *skeleton() const noexcept {
        return skeleton_;
    }
    const AnimationClip *clip() const noexcept {
        return clip_;
    }
    const Pose &pose() const noexcept {
        return pose_;
    }
    Pose &pose() noexcept {
        return pose_;
    }
};

void blend(const Skeleton &skeleton, const Pose &a, const Pose &b, float weight,
           Pose &output) noexcept;
enum class LayerMode : std::uint8_t { Override, Additive };
struct PoseLayer {
    const Pose *pose{};
    float weight{1};
    math::ConstArrayView<float> mask{};
    LayerMode mode{LayerMode::Override};
    const Pose *reference{}; // additive reference, defaults to the bind pose
};
// Layers are ordered, and trigger just one model-space pass. Output may alias the base.
bool blend_layers(const Skeleton &skeleton, const Pose &base, math::ConstArrayView<PoseLayer> layers,
                  Pose &output) noexcept;
bool subtree_mask(const Skeleton &skeleton, BoneIndex root, math::ArrayView<float> output) noexcept;
void build_skin_matrices(const Skeleton &skeleton, const Pose &pose,
                         std::vector<math::Mat4> &output) noexcept;

class AnimationSystem {
    struct Entry {
        Animator *animator;
        std::uint32_t interval{1}, countdown{0};
        void tick(float deltaSeconds) noexcept;
    };
    std::vector<Entry> animators_;
    std::unordered_map<Animator *, std::size_t> slots_;

  public:
    // Animators must stay alive at stable addresses until removed. Removal may reorder entries.
    void reserve(std::size_t count) {
        animators_.reserve(count);
        slots_.reserve(count);
    }
    void add(Animator &animator);
    void remove(Animator &animator) noexcept;
    // Interval 0 keeps logic running without evaluating poses. Phase staggers large crowds.
    bool set_interval(Animator &animator, std::uint32_t interval, std::uint32_t phase = 0) noexcept;
    void update(float deltaSeconds) noexcept;
    // Synchronous parallel_for, e.g. jobs::JobSystem. Registration must stay fixed until return.
    template <class Jobs>
    void update_parallel(Jobs &jobs, float deltaSeconds, std::size_t grain = 32) {
        if (!grain || animators_.size() <= grain)
            return update(deltaSeconds);
        jobs.parallel_for(animators_.size(), grain, [this, deltaSeconds](std::size_t index) {
            animators_[index].tick(deltaSeconds);
        });
    }
    std::size_t size() const noexcept {
        return animators_.size();
    }
};

} // namespace shinkou::animation
