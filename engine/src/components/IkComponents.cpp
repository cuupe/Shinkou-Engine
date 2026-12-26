#include "shinkou/components/IkComponents.h"
#include "shinkou/World.h"
#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/components/AnimationComponents.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace shinkou::components {
namespace {
using namespace animation;
using math::Vec3;

bool finite(Vec3 v) noexcept {
    return math::IsFinite(v.x) && math::IsFinite(v.y) && math::IsFinite(v.z);
}

Vec3 origin(const Pose &pose, BoneIndex bone) noexcept {
    const auto &m = pose.model[bone];
    return {m.m[12], m.m[13], m.m[14]};
}

Pose &output_pose(std::variant<Animator, AnimationController> &driver) noexcept {
    if (auto *clip = std::get_if<Animator>(&driver))
        return clip->pose();
    return std::get<AnimationController>(driver).output_pose();
}

// One inverse per sampled actor regardless of the number of targets. Remove
// column scale before the determinant test so small uniform scales remain valid.
class TargetSpace {
    GameObject &owner_;
    math::Mat4 inverse_;
    Vec3 translation_, scale_;
    bool built_{}, valid_{};

    bool build() noexcept {
        auto matrix = math::TransformMatrix(owner_.transform_component()->local);
        if (const auto *parent = owner_.parent())
            matrix = parent->transform_component()->world_matrix() * matrix;
        translation_ = {matrix.m[12], matrix.m[13], matrix.m[14]};
        matrix.m[12] = matrix.m[13] = matrix.m[14] = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const auto s = std::max({std::abs(matrix(0, i)), std::abs(matrix(1, i)),
                                     std::abs(matrix(2, i))});
            if (!math::IsFinite(s) || s < (std::numeric_limits<float>::min)())
                return false;
            scale_[i] = 1.f / s;
            for (unsigned j = 0; j < 3; ++j)
                matrix(j, i) *= scale_[i];
        }
        return math::InverseAffine(matrix, inverse_);
    }

  public:
    explicit TargetSpace(GameObject &owner) noexcept : owner_(owner) {}
    bool point(ObjectRef ref, Vec3 offset, Vec3 &out) noexcept {
        if (!ref.id || ref.id == owner_.id() || !finite(offset))
            return false;
        const auto *object = owner_.world().find_object(ref.id);
        if (!object || !object->active_in_hierarchy() || object->destroy_requested())
            return false;
        if (!built_) {
            valid_ = build();
            built_ = true;
        }
        if (!valid_)
            return false;
        const auto p = math::TransformPoint(object->transform_component()->world_matrix(), offset);
        out = scale_ * math::TransformVector(inverse_, p - translation_);
        return finite(out);
    }
};

void reference(PropertyBuilder &b, const char *name, Component &modifier, ObjectRef &ref) {
    b.add_custom(name, PropertyType::ObjectRef, [&modifier, &ref] {
        const auto *owner = modifier.try_game_object();
        const auto *object = owner && ref.id ? owner->world().find_object(ref.id) : nullptr;
        return PropertyValue{object && object != owner && !object->destroy_requested() ? ref : ObjectRef{}};
    },
        [&modifier, &ref](const PropertyValue &value) {
            const auto *next = std::get_if<ObjectRef>(&value);
            if (!next)
                return false;
            if (next->id) {
                auto *owner = modifier.try_game_object();
                auto *target = owner ? owner->world().find_object(next->id) : nullptr;
                if (!target || target == owner || target->destroy_requested())
                    return false;
            }
            ref = *next;
            return true;
        });
}

void common_fields(PropertyBuilder &b, IkModifier &modifier, ObjectRef &target,
                   Vec3 &offset, float &weight) {
    reference(b, "target", modifier, target);
    b.add("offset", &offset);
    b.add("weight", &weight, PropertyFlags::Serialized, 0, 1, .01);
    b.add_read_only("applied", PropertyType::Bool,
                    [&modifier] { return PropertyValue{modifier.applied()}; });
}
} // namespace

void IkModifier::on_attach() {
    if (auto *animator = game_object().get_component<AnimatorComponent>())
        animator->prepare_ik();
}

void AimIKComponent::define_properties(PropertyBuilder &b) {
    b.add("bone", &bone, PropertyFlags::Serialized, 0, InvalidBone - 1, 1);
    b.add("localAxis", &localAxis);
    common_fields(b, *this, target, offset, weight);
}

bool IkRigComponent::set_limits(std::vector<JointLimit> limits) {
    if (limits.size() > 128)
        return false;
    for (std::size_t i = 0; i < limits.size(); ++i) {
        const auto &l = limits[i];
        if (l.bone == InvalidBone || !finite(l.minimum) || !finite(l.maximum))
            return false;
        for (int k = 0; k < 3; ++k)
            if (l.minimum[k] > l.maximum[k])
                return false;
        for (std::size_t j = 0; j < i; ++j)
            if (limits[j].bone == l.bone)
                return false;
    }
    limits_ = std::move(limits);
    return true;
}

void IkRigComponent::define_properties(PropertyBuilder &b) {
    b.add_enum("solver", &solver, {{0, "FABRIK"}, {1, "CCD"}, {2, "TwoBone"}});
    b.add("root", &root, PropertyFlags::Serialized, 0, InvalidBone - 1, 1);
    b.add("tip", &tip, PropertyFlags::Serialized, 0, InvalidBone - 1, 1);
    common_fields(b, *this, target, offset, weight);
    reference(b, "pole", *this, pole);
    b.add("iterations", &iterations, PropertyFlags::Serialized, 1, 128, 1);
    b.add("tolerance", &tolerance, PropertyFlags::Serialized, 1.e-8, 1, .0001);
    b.add_custom("limits", PropertyType::Array, [this] {
        PropertyArray next;
        next.values.reserve(limits_.size() * 3);
        for (const auto &l : limits_) {
            next.values.emplace_back(std::uint64_t{l.bone});
            next.values.emplace_back(l.minimum);
            next.values.emplace_back(l.maximum);
        }
        return PropertyValue{std::move(next)};
    }, [this](const PropertyValue &value) {
        const auto *items = std::get_if<PropertyArray>(&value);
        if (!items || items->values.size() > 128 * 3 || items->values.size() % 3)
            return false;
        std::vector<JointLimit> next;
        next.reserve(items->values.size() / 3);
        for (std::size_t i = 0; i < items->values.size(); i += 3) {
            const auto *bone = std::get_if<std::uint64_t>(&items->values[i]);
            const auto *low = std::get_if<Vec3>(&items->values[i + 1]);
            const auto *high = std::get_if<Vec3>(&items->values[i + 2]);
            if (!bone || *bone >= InvalidBone || !low || !high)
                return false;
            next.push_back({static_cast<BoneIndex>(*bone), *low, *high});
        }
        return set_limits(std::move(next));
    });
    b.add_read_only("reached", PropertyType::Bool,
                    [this] { return PropertyValue{applied() && result_.reached}; });
    b.add_read_only("error", PropertyType::Number, [this] { return make_property_value(result_.error); });
}

bool IkRigComponent::solve(const Skeleton &s, Pose &pose, Vec3 goal, Vec3 hint) noexcept {
    if (root >= tip || tip >= s.bone_count() || !(weight > 0 && weight <= 1) ||
        !(tolerance > 0 && tolerance <= 1))
        return false;
    const auto first = static_cast<BoneIndex>(root), last = static_cast<BoneIndex>(tip);
    const auto mid = s.parents[last];
    const auto initial = origin(pose, last);
    goal = math::Lerp(initial, goal, weight);
    const math::ConstArrayView<JointLimit> limits{limits_.data(), limits_.size()};
    if (solver == Solver::Fabrik)
        return solve_fabrik_ik(s, pose, first, last, goal, limits, result_, iterations, tolerance);
    if (solver == Solver::TwoBone) {
        if (!limits_.empty() || mid == InvalidBone || s.parents[mid] != first)
            return false;
        const auto bend = origin(pose, mid);
        const float length = math::Length(initial - bend) + math::Length(bend - origin(pose, first));
        if (!math::IsFinite(length) ||
            !solve_two_bone_ik(s, pose, first, mid, last, goal, pole.id ? hint : bend))
            return false;
        const float error = math::Length(origin(pose, last) - goal);
        result_ = {error, 1, error <= tolerance * length};
        return true;
    }
    if (solver != Solver::Ccd)
        return false;
    // CCD can encounter a singular parent during an iteration. Save just
    // the affected rotations, preserving earlier successful controllers.
    math::Quat saved[128];
    unsigned n = 0;
    for (auto i = mid;; i = s.parents[i]) {
        if (i == InvalidBone || n == 128)
            return false;
        saved[n++] = pose.local[i].rotation;
        if (i == first)
            break;
    }
    if (solve_chain_ik(s, pose, first, last, goal, limits, result_, iterations, tolerance))
        return true;
    auto i = mid;
    for (unsigned j = 0; j < n; ++j, i = s.parents[i])
        pose.local[i].rotation = saved[j];
    update_model_matrices(s, pose);
    result_ = {};
    return false;
}

void FootIKComponent::define_properties(PropertyBuilder &b) {
    reference(b, "ground", *this, ground);
    b.add("groundOffset", &settings.groundOffset);
    b.add("contactHeight", &settings.contactHeight, PropertyFlags::Serialized, 0, 1, .001);
    b.add("contactSpeed", &settings.contactSpeed, PropertyFlags::Serialized, 0, 10, .01);
    b.add("fadeSeconds", &settings.fadeSeconds, PropertyFlags::Serialized, 0, 1, .01);
    b.add("maxHipDrop", &settings.maxHipDrop, PropertyFlags::Serialized, 0, 1, .01);
    const std::vector<EnumOption> choices{{0, "Detect"}, {1, "Plant"}, {2, "Release"}};
    b.add_enum("leftContact", &settings.contact[0], choices);
    b.add_enum("rightContact", &settings.contact[1], choices);
    b.add_read_only("ready", PropertyType::Bool, [this] { return PropertyValue{ready()}; });
    b.add_read_only("applied", PropertyType::Bool, [this] { return PropertyValue{applied()}; });
    b.add_read_only("hipDrop", PropertyType::Number, [this] { return make_property_value(state_.hipDrop); });
}

bool FootIKComponent::ready() const noexcept {
    if (!bound_ || !try_game_object())
        return false;
    const auto *animator = game_object().get_component<AnimatorComponent>();
    return animator && animator->player() && animator->player()->skeleton() == bound_;
}

void FootIKComponent::unbind() noexcept {
    bound_ = nullptr;
    clip_ = nullptr;
    solver_ = {};
    on_disable();
}

void FootIKComponent::bind(const Skeleton &s, const Avatar &avatar, Pose &scratch) {
    unbind();
    if (!solver_.bind(s, avatar, s, avatar))
        return;
    scratch.reset_to_bind_pose(s);
    const auto foot = (origin(scratch, avatar.bone("leftFoot")) +
                       origin(scratch, avatar.bone("rightFoot"))) * .5f;
    const auto axis = origin(scratch, avatar.bone("head")) - origin(scratch, avatar.bone("hips"));
    up_ = axis * (1.f / math::Length(axis)); // Binding already validated this basis.
    floor_ = math::Dot(foot, up_);
    bound_ = &s;
}

void AnimatorComponent::prepare_ik() {
    auto *owner = try_game_object();
    const auto *actor = player();
    if (!owner || !actor || !actor->skeleton())
        return;
    auto *feet = owner->get_component<FootIKComponent>();
    if (!feet && !owner->has_component<IkRigComponent>() && !owner->has_component<AimIKComponent>())
        return;
    const auto &s = *actor->skeleton();
    ikSource_.resize(s.bone_count());
    if (feet && !feet->ready()) {
        Pose scratch;
        auto avatar = profile_ ? profile_->resolve(s) : Avatar::detect(s);
        feet->bind(s, avatar, ikApplied_ ? scratch : ikSource_);
    }
}

void AnimatorComponent::reset_ik() noexcept {
    if (auto *owner = try_game_object(); owner && !ikSource_.model.empty()) {
        if (auto *feet = owner->get_component<FootIKComponent>())
            feet->unbind();
        owner->each_component<IkRigComponent>([](IkRigComponent &rig) {
            rig.applied_ = false;
            rig.result_ = {};
        });
        owner->each_component<AimIKComponent>([](AimIKComponent &aim) { aim.applied_ = false; });
    }
    ikApplied_ = false;
    ikSource_.local.clear();
    ikSource_.model.clear();
    profile_ = nullptr;
}

void AnimatorComponent::swap_ik_pose() noexcept {
    auto &pose = output_pose(driver_);
    if (pose.model.size() != ikSource_.model.size()) {
        ikApplied_ = false;
        return;
    }
    std::swap(pose, ikSource_);
}

void AnimatorComponent::solve_ik(bool seek) noexcept {
    if (ikSource_.model.empty() || !is_active_and_enabled())
        return;
    auto &pose = output_pose(driver_);
    const auto *actor = player();
    if (!actor || !actor->skeleton() || pose.model.size() != ikSource_.model.size())
        return;
    auto &owner = game_object();
    const auto &s = *actor->skeleton();
    TargetSpace space(owner);
    const auto preserve = [&] {
        if (!ikApplied_) {
            std::copy(pose.local.begin(), pose.local.end(), ikSource_.local.begin());
            std::copy(pose.model.begin(), pose.model.end(), ikSource_.model.begin());
            ikApplied_ = true;
        }
    };
    bool present = false;
    if (auto *feet = owner.get_component<FootIKComponent>()) {
        present = true;
        feet->applied_ = false;
        if (feet->enabled() && feet->bound_ == &s) {
            if (seek || feet->clip_ != actor->clip())
                feet->reset();
            feet->clip_ = actor->clip();
            auto settings = feet->settings;
            Vec3 floor;
            if (!feet->ground.id || space.point(feet->ground, {}, floor)) {
                if (feet->ground.id)
                    settings.groundOffset += math::Dot(floor, feet->up_) - feet->floor_;
                preserve();
                feet->applied_ = feet->solver_.apply(ikSource_, pose, actor->time(),
                                                      feet->state_, settings);
            }
            if (!feet->applied_)
                feet->reset();
        }
    }
    owner.each_component<IkRigComponent>([&](IkRigComponent &rig) {
        present = true;
        rig.applied_ = false;
        rig.result_ = {};
        Vec3 goal, pole;
        if (!rig.enabled() || !(rig.weight > 0 && rig.weight <= 1) ||
            !space.point(rig.target, rig.offset, goal) ||
            (rig.solver == IkRigComponent::Solver::TwoBone && rig.pole.id &&
             !space.point(rig.pole, {}, pole)))
            return;
        preserve();
        rig.applied_ = rig.solve(s, pose, goal, pole);
    });
    owner.each_component<AimIKComponent>([&](AimIKComponent &aim) {
        present = true;
        aim.applied_ = false;
        Vec3 goal;
        if (!aim.enabled() || aim.bone >= s.bone_count() || !(aim.weight > 0 && aim.weight <= 1) ||
            !space.point(aim.target, aim.offset, goal))
            return;
        preserve();
        aim.applied_ = aim_at(s, pose, static_cast<BoneIndex>(aim.bone), aim.localAxis, goal,
                              aim.weight);
    });
    if (!present) {
        // All modifiers detached since the previous sample. Resume the
        // no-lookup path until a new modifier is attached.
        ikSource_.local.clear();
        ikSource_.model.clear();
    }
}

void register_ik_components(World &world) {
    world.register_component_type<IkRigComponent>("IkRig");
    world.register_component_type<AimIKComponent>("AimIK");
    world.register_component_type<FootIKComponent>("FootIK");
}
} // namespace shinkou::components
