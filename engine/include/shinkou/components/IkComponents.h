#pragma once

#include "shinkou/GameObject.h"
#include "shinkou/animation/FootPlant.h"
#include "shinkou/animation/Kinematics.h"

namespace shinkou::components {

// The owning Animator evaluates modifiers after sampling and before sockets.
// Targets use the World transform snapshot. Offsets are target-local. A missing,
// disabled or destroyed target leaves the input pose intact.
class IkModifier : public Component {
    friend class AnimatorComponent;
    bool applied_{};

  protected:
    void on_attach() override;
    void on_disable() override { applied_ = false; }

  public:
    // Result of the most recent sample, not a reachability test.
    bool applied() const noexcept { return applied_; }
};

class AimIKComponent final : public IkModifier {
  public:
    static constexpr bool allowMultiple = true;
    ObjectRef target{};
    std::uint32_t bone{};
    math::Vec3 localAxis{0, 0, 1}, offset{};
    float weight{1};
    std::string_view type_name() const noexcept override { return "AimIK"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

// One chain per component. Multiple chains run in attachment order. FABRIK
// and CCD take XYZ joint limits in radians relative to the bind pose.
class IkRigComponent final : public IkModifier {
    friend class AnimatorComponent;
    std::vector<animation::JointLimit> limits_;
    animation::IkResult result_{};
    bool solve(const animation::Skeleton &, animation::Pose &, math::Vec3 goal,
               math::Vec3 hint) noexcept;

  public:
    enum class Solver : std::uint8_t { Fabrik, Ccd, TwoBone };
    static constexpr bool allowMultiple = true;
    ObjectRef target{}, pole{}; // Optional TwoBone pole defaults to the sampled middle joint.
    math::Vec3 offset{};
    std::uint32_t root{}, tip{2}, iterations{16};
    Solver solver{Solver::Fabrik};
    float weight{1}, tolerance{1.e-4f}; // Error threshold as a fraction of chain length.
    const animation::IkResult &result() const noexcept { return result_; }
    bool set_limits(std::vector<animation::JointLimit> limits);
    const auto &limits() const noexcept { return limits_; }
    std::string_view type_name() const noexcept override { return "IkRig"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

// Uses the animation profile or detected humanoid joints. Contact anchors are
// in model space. An optional ground object supplies a common floor height
// along the bind-pose up axis, without querying the physics world.
class FootIKComponent final : public IkModifier {
    friend class AnimatorComponent;
    animation::FootPlantSolver solver_;
    animation::FootPlantState state_{};
    const animation::Skeleton *bound_{};
    const animation::AnimationClip *clip_{};
    math::Vec3 up_{};
    float floor_{};
    void bind(const animation::Skeleton &, const animation::Avatar &, animation::Pose &scratch);
    void unbind() noexcept;

  public:
    animation::FootPlantSettings settings{};
    ObjectRef ground{};
    void reset() noexcept { state_.reset(); }
    bool ready() const noexcept;
    const animation::FootPlantState &state() const noexcept { return state_; }
    std::string_view type_name() const noexcept override { return "FootIK"; }

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_disable() override {
        IkModifier::on_disable();
        reset();
    }
};

void register_ik_components(World &);

} // namespace shinkou::components
