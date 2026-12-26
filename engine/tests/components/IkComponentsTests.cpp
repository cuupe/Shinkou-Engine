#include "shinkou/World.h"
#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/components/IkComponents.h"
#include "shinkou/editor/EditorDocument.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::animation;
using namespace shinkou::components;
using math::Vec3;

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x))                                                                                  \
            throw std::runtime_error(std::to_string(__LINE__) + "  " #x);                          \
    } while (false)

ObjectStorage other(ObjectStorage storage) {
    return storage == ObjectStorage::Regular ? ObjectStorage::Ecs : ObjectStorage::Regular;
}

Vec3 point(const AnimatorComponent &anim, unsigned bone = 2) {
    return math::TransformPoint(anim.player()->pose().model.at(bone), {});
}

bool close(Vec3 a, Vec3 b) {
    return math::Length(a - b) <= 5.e-4f * std::max(1.f, math::Length(b));
}

AnimationAsset chain() {
    AnimationAsset asset;
    auto &s = asset.skeleton;
    s.parents = {InvalidBone, 0, 1};
    s.bindPose.resize(3);
    s.bindPose[1].position = s.bindPose[2].position = {1, 0, 0};
    s.inverseBindMatrices.assign(3, math::Mat4::Identity());
    asset.clip.resize_tracks(3);
    asset.clip.set_duration(1);
    return asset;
}

AnimationAsset human() {
    AnimationAsset asset;
    auto &s = asset.skeleton;
    auto add = [&](std::string name, BoneIndex parent, Vec3 p) {
        s.names.push_back(std::move(name));
        s.parents.push_back(parent);
        s.bindPose.push_back({p, {}});
        s.inverseBindMatrices.push_back(math::Mat4::Identity());
    };
    add("Armature", InvalidBone, {});
    add("Hips", 0, {0, 2, 0});
    add("Spine", 1, {0, 1, 0});
    add("Head", 2, {0, 1, 0});
    for (float x : {-1.f, 1.f}) {
        const std::string side = x < 0 ? "Left" : "Right";
        auto i = static_cast<BoneIndex>(s.bone_count());
        add(side + "Arm", 2, {x, .5f, 0});
        add(side + "ForeArm", i, {x, 0, 0});
        add(side + "Hand", i + 1, {x, 0, 0});
        add(side + "UpLeg", 1, {x * .3f, 0, 0});
        add(side + "Leg", i + 3, {0, -1, 0});
        add(side + "Foot", i + 4, {0, -1, 0});
    }
    asset.clip.resize_tracks(s.bone_count());
    asset.clip.track(1).positions = {{0, {0, 2, 0}}, {1, {.4f, 2, 0}}};
    asset.clip.set_duration(1);
    return asset;
}

void chain_and_socket(ObjectStorage storage) {
    World world;
    auto &parent = world.create_object("parent", other(storage));
    auto &actor = parent.create_child("actor", storage);
    auto &hand = actor.create_child("socket", other(storage));
    auto &goal = world.create_object("target", other(storage));
    auto &pole = world.create_object("elbow", storage);
    auto *rig = dynamic_cast<IkRigComponent *>(actor.add_component("IkRig"));
    auto *anim = actor.add_component<AnimatorComponent>();
    auto resource = AnimationResource::publish(chain());
    CHECK(rig && anim && anim->bind(resource) && anim->bind_bone(2, hand));
    CHECK(rig->set_property("target", ObjectRef{goal.id()}));
    CHECK(!rig->set_property("target", ObjectRef{actor.id()}));
    CHECK(!rig->set_property("iterations", std::uint64_t{0}));
    CHECK(!rig->set_property("solver", std::uint64_t{3}));
    CHECK(!rig->set_property("weight", std::numeric_limits<double>::infinity()));
    parent.transform_component()->set_position({2, -5, 3});
    parent.transform_component()->set_scale({-2, 3, .5f});
    actor.transform_component()->set_position({-1, 2, 0});
    actor.transform_component()->set_rotation({0, 0, .6f, .8f});
    world.refresh_transforms();
    const auto model = actor.transform_component()->world_matrix();
    const Vec3 target{1, 1, 0};
    goal.transform_component()->set_position(math::TransformPoint(model, target) - Vec3{1, 0, 0});
    pole.transform_component()->set_position(math::TransformPoint(model, {0, 0, 1}));
    rig->offset = {1, 0, 0};
    for (auto mode : {IkRigComponent::Solver::Fabrik, IkRigComponent::Solver::Ccd,
                      IkRigComponent::Solver::TwoBone}) {
        rig->solver = mode;
        rig->pole = {pole.id()};
        world.update(.01f);
        CHECK(rig->applied() && rig->result().reached && close(point(*anim), target));
        CHECK(close(hand.transform_component()->local.position, target));
        CHECK(close(math::TransformPoint(hand.transform_component()->world_matrix(), {}),
                    math::TransformPoint(model, target)));
    }
    CHECK(point(*anim, 1).z > .5f);
    CHECK(actor.set_storage(other(storage)));
    rig->solver = IkRigComponent::Solver::Fabrik;
    CHECK(rig->set_limits({{0, {}, {}}, {1, {}, {}}}));
    CHECK(!rig->set_limits({{0, {}, {}}, {0, {}, {}}}) && rig->limits().size() == 2);
    CHECK(!rig->set_property("limits", PropertyArray{{std::uint64_t{0}, Vec3{}}}));
    CHECK(anim->seek(.4f) && rig->applied() && !rig->result().reached);
    CHECK(close(point(*anim), {2, 0, 0}));
    CHECK(rig->set_limits({}) && anim->seek(.6f));
    CHECK(close(hand.transform_component()->local.position, target));
    rig->set_enabled(false);
    world.update(0);
    CHECK(!rig->applied() && close(point(*anim), {2, 0, 0}));
    rig->set_enabled(true);
    parent.transform_component()->set_scale({1, 0, 1});
    world.update(0);
    CHECK(!rig->applied() && close(point(*anim), {2, 0, 0}));
    parent.transform_component()->set_scale({-2, 3, .5f});
    goal.set_active(false);
    world.update(0);
    CHECK(!rig->applied());
    goal.set_active(true);
    world.update(0);
    CHECK(rig->applied());
    goal.destroy();
    world.update(0);
    CHECK(!rig->applied() && close(point(*anim), {2, 0, 0}));
    for (const auto &property : rig->properties())
        if (property.name == "target")
            CHECK(std::get<ObjectRef>(property.get()).id == 0);
}

void sampling(ObjectStorage storage) {
    auto asset = chain();
    AnimationStateMachine machine;
    machine.states = {{"idle", &asset.clip}};
    AnimationController driver;
    World world;
    auto &actor = world.create_object("actor", storage);
    auto *anim = actor.add_component<AnimatorComponent>();
    CHECK(driver.bind(asset.skeleton, machine) && anim->bind(std::move(driver)));
    auto &target = world.create_object("goal", other(storage));
    target.transform_component()->set_position({0, 2, 0});
    auto *aim = dynamic_cast<AimIKComponent *>(actor.add_component("AimIK"));
    auto *second = actor.add_component<AimIKComponent>();
    CHECK(aim && second && aim != second);
    aim->target = second->target = {target.id()};
    aim->weight = .5f;
    aim->localAxis = {1, 0, 0};
    second->bone = 2;
    anim->speed = 0;
    for (unsigned i = 0; i < 8; ++i) {
        world.update(.125f);
        CHECK(aim->applied() && second->applied());
        CHECK(close(point(*anim), {std::sqrt(2.f), std::sqrt(2.f), 0}));
    }
    anim->interval = 2;
    anim->phase = 1;
    target.transform_component()->set_position({0, -2, 0});
    world.update(.1f);
    CHECK(point(*anim).y > 1);
    world.update(.1f);
    CHECK(point(*anim).y < -1);
    aim->localAxis = {};
    second->bone = InvalidBone;
    anim->interval = 1;
    world.update(.1f);
    CHECK(!aim->applied() && !second->applied() && close(point(*anim), {2, 0, 0}));
    auto *rig = actor.add_component<IkRigComponent>();
    rig->target = {target.id()};
    rig->weight = .5f;
    for (int i = 0; i < 4; ++i) {
        world.update(0);
        CHECK(rig->applied() && close(point(*anim), {1, -1, 0}));
    }
    auto *otherRig = actor.add_component<IkRigComponent>();
    CHECK(otherRig && otherRig != rig);
    otherRig->target = rig->target;
    otherRig->tip = InvalidBone;
    world.update(0);
    CHECK(!otherRig->applied() && close(point(*anim), {1, -1, 0}));
    anim->unbind();
    CHECK(!rig->applied() && !rig->result().reached);
}

void root_motion(ObjectStorage storage) {
    auto asset = chain();
    asset.clip.track(0).positions = {{0, {}}, {1, {4, 0, 0}}};
    World world;
    auto &actor = world.create_object("moving", storage);
    auto &goal = world.create_object("goal", other(storage));
    goal.transform_component()->set_position({2, 1, 0});
    auto *anim = actor.add_component<AnimatorComponent>();
    CHECK(anim->bind(AnimationResource::publish(std::move(asset))) && anim->set_root_motion(0));
    auto *rig = actor.add_component<IkRigComponent>();
    rig->target = {goal.id()};
    world.update(.25f);
    CHECK(close(actor.transform_component()->local.position, {1, 0, 0}));
    CHECK(rig->applied() && close(point(*anim), {1, 1, 0}));
    CHECK(actor.remove_component(*rig));
    world.update(0);
    CHECK(close(point(*anim), {2, 0, 0}));
    auto *again = actor.add_component<IkRigComponent>();
    again->target = {goal.id()};
    world.update(0);
    CHECK(again->applied() && close(point(*anim), {1, 1, 0}));
}

void feet(ObjectStorage storage) {
    World world;
    auto &actor = world.create_object("actor", storage);
    auto &floor = world.create_object("floor", other(storage));
    auto *anim = actor.add_component<AnimatorComponent>();
    CHECK(anim->bind(AnimationResource::publish(human())));
    auto *foot = dynamic_cast<FootIKComponent *>(actor.add_component("FootIK"));
    CHECK(foot && foot->ready());
    foot->settings.contact = {FootContact::Plant, FootContact::Plant};
    foot->ground = {floor.id()};
    world.update(0);
    CHECK(foot->applied() && foot->state().feet[0].planted && foot->state().feet[1].planted);
    world.update(.1f);
    CHECK(foot->state().hipDrop > 0 && close(point(*anim, 9), {-.3f, 0, 0}));
    floor.transform_component()->set_position({0, .1f, 0});
    world.refresh_transforms();
    CHECK(anim->seek(.5f) && foot->applied() && close(point(*anim, 9), {-.1f, .1f, 0}));
    foot->settings.contact[0] = FootContact::Release;
    world.update(.1f);
    CHECK(foot->state().feet[0].weight == 0 && foot->state().feet[1].weight == 1);
    actor.set_active(false);
    CHECK(foot->state().time < 0);
    actor.set_active(true);
    floor.destroy();
    world.update(.1f);
    CHECK(!foot->applied() && foot->state().time < 0);
    anim->unbind();
    CHECK(!foot->ready() && anim->bind(AnimationResource::publish(chain())));
    world.update(0);
    CHECK(!foot->ready() && !foot->applied());
}

void roundtrip() {
    World world;
    auto &actor = world.create_object("actor", ObjectStorage::Ecs);
    auto &socket = actor.create_child("socket");
    auto &target = world.create_object("goal");
    target.transform_component()->set_position({1, 1, 0});
    auto *anim = actor.add_component<AnimatorComponent>();
    auto resource = AnimationResource::publish(chain());
    CHECK(anim->bind(resource) && anim->bind_bone(2, socket));
    auto *rig = actor.add_component<IkRigComponent>();
    rig->target = {target.id()};
    CHECK(rig->set_limits({{1, {-3, -3, -3}, {3, 3, 3}}}));
    auto *aim = actor.add_component<AimIKComponent>();
    aim->bone = 2;
    aim->target = rig->target;
    aim->offset = {0, 0, 1};
    auto *foot = actor.add_component<FootIKComponent>();
    foot->ground = rig->target;
    foot->settings.contact[0] = FootContact::Release;

    editor::EditorDocument doc, parsed;
    ObjectId id{};
    std::string error, json;
    CHECK(editor::EditorDocument::capture(world, actor.id(), doc, error));
    CHECK(doc.to_json(json, error) && editor::EditorDocument::from_json(json, parsed, error));
    CHECK(parsed.restore(world, id, error));
    auto *copy = world.find_object(id);
    CHECK(copy && copy->children().size() == 1);
    auto *restored = copy->get_component<AnimatorComponent>();
    auto *chainRig = copy->get_component<IkRigComponent>();
    auto *feetRig = copy->get_component<FootIKComponent>();
    CHECK(chainRig && chainRig->limits().size() == 1 && chainRig->limits()[0].bone == 1);
    CHECK(feetRig && feetRig->ground.id == chainRig->target.id);
    CHECK(feetRig->settings.contact[0] == FootContact::Release);
    CHECK(restored && restored->bind(resource));
    world.update(0);
    CHECK(chainRig->applied() && copy->get_component<AimIKComponent>()->applied());
    CHECK(close(copy->children()[0]->transform_component()->local.position, {1, 1, 0}));
}
} // namespace

int main() try {
    for (auto storage : {ObjectStorage::Regular, ObjectStorage::Ecs}) {
        chain_and_socket(storage);
        sampling(storage);
        root_motion(storage);
        feet(storage);
    }
    roundtrip();
    std::cout << "IK component tests passed\n";
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
