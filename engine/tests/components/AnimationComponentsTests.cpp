#include "shinkou/World.h"
#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/editor/EditorDocument.h"

#include <cmath>
#include <iostream>
#include <limits>

namespace {
using namespace shinkou;
using namespace shinkou::animation;
using namespace shinkou::components;

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << "Line " << __LINE__ << " failed: " #expr "\n";                            \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

constexpr float invalid = std::numeric_limits<float>::quiet_NaN();

bool close(float actual, float expected) {
    return std::abs(actual - expected) <= 2e-5f * std::max(1.f, std::abs(expected));
}

ObjectStorage other(ObjectStorage storage) {
    return storage == ObjectStorage::Ecs ? ObjectStorage::Regular : ObjectStorage::Ecs;
}

bool run_sprite(ObjectStorage storage) {
    World world;
    auto &actor = world.create_object("sprite", storage);
    auto *sprite = dynamic_cast<SpriteAnimationComponent *>(actor.add_component("SpriteAnimation"));
    CHECK(sprite && sprite->frame() == 0);
    CHECK(!sprite->set_property("frameCount", std::uint64_t{0}));
    CHECK(!sprite->set_property("mode", std::uint64_t{3}));
    CHECK(!sprite->set_property("speed", double(invalid)));
    CHECK(!sprite->seek(invalid));
    sprite->firstFrame = 10;
    sprite->frameCount = 3;
    sprite->framesPerSecond = 4;
    world.update(.25f);
    CHECK(sprite->frame() == 11);
    sprite->set_enabled(false);
    world.update(.25f);
    CHECK(sprite->frame() == 11);
    sprite->set_enabled(true);
    CHECK(actor.set_storage(other(storage)));
    world.update(.5f);
    CHECK(sprite->frame() == 10);
    sprite->speed = -1;
    world.update(.25f);
    CHECK(sprite->frame() == 12);
    sprite->speed = 1;
    sprite->mode = PlaybackMode::PingPong;
    for (auto expected : {11u, 10u, 11u, 12u, 11u}) {
        world.update(.25f);
        CHECK(sprite->frame() == expected);
    }
    world.update(1e20f);
    CHECK(sprite->frame() == 11);
    sprite->mode = PlaybackMode::Once;
    CHECK(sprite->seek(0));
    world.update(.75f);
    CHECK(sprite->frame() == 12 && !sprite->playing);
    sprite->firstFrame = (std::numeric_limits<std::uint32_t>::max)() - 1;
    CHECK(sprite->frame() == (std::numeric_limits<std::uint32_t>::max)());
    sprite->frameCount = 0;
    CHECK(!sprite->seek(0) && sprite->frame() == sprite->firstFrame);
    return true;
}

bool run_transform(ObjectStorage storage) {
    World world;
    auto &object = world.create_object("lift", storage);
    auto *track = object.add_component<TransformAnimationComponent>();
    const auto *tr = object.transform_component();
    CHECK(track && tr);
    CHECK(!track->set_property("duration", 0.0));
    CHECK(!track->seek(invalid));
    math::Transform key;
    key.position.x = 10;
    key.rotation = math::FromAxisAngle({0, 0, 1}, math::HalfPi);
    key.scale = {2, 2, 2};
    track->duration = 2;
    track->to.position.x = 4;
    CHECK(track->set_keys({{.25f, key}}));
    CHECK(!track->set_keys({{.5f, key}, {.5f, key}}));
    key.rotation = {0, 0, 0, 0};
    CHECK(!track->set_keys({{.5f, key}}) && !track->set_property("from", key));
    world.update(.25f);
    CHECK(close(tr->world_matrix().m[12], 5));
    CHECK(close(tr->local.scale.x, 1.5f));
    CHECK(close(math::Rotate(tr->local.rotation, {1, 0, 0}).x, std::sqrt(.5f)));
    if (storage == ObjectStorage::Ecs)
        CHECK(close(object.get_ecs_component<ecs::LocalToWorld>()->matrix.m[12], 5));
    CHECK(object.set_storage(other(storage)));
    world.update(.25f);
    CHECK(close(tr->world_matrix().m[12], 10));
    track->playing = false;
    world.update(1);
    CHECK(close(tr->local.position.x, 10));
    CHECK(track->seek(1.25f) && close(tr->local.position.x, 7));
    track->playing = true;
    track->mode = PlaybackMode::PingPong;
    world.update(1.5f);
    CHECK(close(tr->local.position.x, 7));
    CHECK(track->set_keys({}));
    CHECK(track->seek(1) && close(tr->local.position.x, 2));
    track->speed = -1;
    track->mode = PlaybackMode::Once;
    world.update(2);
    CHECK(!track->playing && close(tr->local.position.x, 0));
    return true;
}

AnimationAsset make_asset() {
    AnimationAsset asset;
    asset.skeleton.parents = {InvalidBone, 0};
    asset.skeleton.inverseBindMatrices.assign(2, math::Mat4::Identity());
    asset.clip.resize_tracks(2);
    asset.clip.set_duration(1);
    asset.clip.track(0).positions = {{0, {}}, {1, {8, 0, 0}}};
    asset.clip.track(1).positions = {{0, {}}, {1, {0, 4, 0}}};
    asset.clip.events = {{.25f, 42}};
    return asset;
}

bool run_skeleton(ObjectStorage storage) {
    World world;
    auto &actor = world.create_object("player", storage);
    auto &child = actor.create_child("socket", other(storage));
    auto *animator = dynamic_cast<AnimatorComponent *>(actor.add_component("Animator"));
    auto resource = AnimationResource::publish(make_asset());
    std::weak_ptr<const AnimationResource> weak = resource;
    CHECK(animator && !animator->player() && animator->bind(std::move(resource)));
    CHECK(!weak.expired() && !animator->controller());
    CHECK(!animator->bind(nullptr) && animator->player());
    CHECK(!animator->set_root_motion(1) && animator->set_root_motion(0));
    CHECK(!animator->bind_bone(0, actor) && !animator->bind_bone(2, child));
    CHECK(animator->bind_bone(1, child));
    animator->interval = 2;
    animator->phase = 1;
    world.update(.25f);
    CHECK(close(actor.transform_component()->world_matrix().m[12], 2));
    CHECK(close(child.transform_component()->local.position.y, 0));
    CHECK(animator->player()->events().size() == 1 && animator->player()->events()[0].id == 42);
    actor.set_active(false);
    world.update(.25f);
    CHECK(animator->player()->events().empty() && close(animator->player()->time(), .25f));
    actor.set_active(true);
    CHECK(actor.set_storage(other(storage)));
    world.update(.25f);
    CHECK(close(child.transform_component()->world_matrix().m[12], 4));
    CHECK(close(child.transform_component()->world_matrix().m[13], 2));
    CHECK(animator->unbind_bone(child) && !animator->unbind_bone(child));
    CHECK(animator->bind_bone(1, child));
    animator->interval = 1;
    child.destroy();
    world.update(.5f);
    CHECK(close(actor.transform_component()->local.position.x, 8));
    CHECK(close(animator->player()->time(), 0));
    animator->playing = false;
    CHECK(animator->seek(.5f) && !animator->seek(invalid));
    world.update(.25f);
    CHECK(close(animator->player()->time(), .5f));
    animator->unbind();
    world.update(.25f);
    CHECK(!animator->player() && weak.expired());
    return true;
}

bool serialized_tracks() {
    World world;
    auto &actor = world.create_object("actor");
    auto &socket = actor.create_child("hand", ObjectStorage::Ecs);
    auto *animator = actor.add_component<AnimatorComponent>();
    auto resource = AnimationResource::publish(make_asset());
    CHECK(animator->bind(resource) && animator->bind_bone(1, socket));
    CHECK(!animator->set_property("sockets", PropertyArray{{ObjectRef{socket.id()}, std::uint64_t{2}}}));
    auto *track = actor.add_component<TransformAnimationComponent>();
    math::Transform mid;
    mid.position = {7, 4, 2};
    CHECK(track->set_keys({{.25f, mid}}));
    CHECK(!track->set_property("keys", PropertyArray{{.5, mid, .1, mid}}));
    editor::EditorDocument doc, parsed;
    ObjectId id{};
    std::string error, json;
    CHECK(editor::EditorDocument::capture(world, actor.id(), doc, error));
    CHECK(doc.to_json(json, error) && editor::EditorDocument::from_json(json, parsed, error));
    CHECK(parsed.restore(world, id, error));
    auto *copy = world.find_object(id);
    CHECK(copy && copy->children().size() == 1 && copy->children()[0]->has_ecs_entity());
    auto *restored = copy->get_component<AnimatorComponent>();
    CHECK(restored && restored->bind(resource) && restored->seek(.5f));
    CHECK(close(copy->children()[0]->transform_component()->local.position.y, 2));
    CHECK(copy->get_component<TransformAnimationComponent>()->seek(.25f));
    CHECK(close(copy->transform_component()->local.position.x, 7));
    return true;
}

bool run_controller() {
    auto asset = make_asset();
    auto jump = asset.clip;
    jump.track(1).positions = {{0, {0, 10, 0}}};
    AnimationStateMachine machine;
    machine.parameters = {{"jump", ParameterType::Trigger}};
    machine.states = {{"walk", &asset.clip}, {"jump", &jump}};
    machine.transitions = {{0, 1, {{0, ConditionOp::Triggered}}, .5f, 1, {}}};
    AnimationController driver;
    World world;
    auto *actor = world.create_object().add_component<AnimatorComponent>();
    CHECK(!actor->bind(AnimationController{}));
    CHECK(driver.bind(asset.skeleton, machine) && actor->bind(std::move(driver)));
    CHECK(actor->controller() && !actor->seek(.5f));
    actor->playing = false;
    CHECK(actor->controller()->trigger(0));
    world.update(.25f);
    CHECK(actor->controller()->state() == 0);
    actor->playing = true;
    world.update(.25f);
    CHECK(actor->controller()->state() == 1 && actor->player()->transitioning());
    CHECK(close(actor->player()->pose().local[1].position.y, 5.5f));
    world.update(.25f);
    CHECK(close(actor->player()->pose().local[1].position.y, 10));
    return true;
}
} // namespace

int main() {
    for (auto storage : {shinkou::ObjectStorage::Regular, shinkou::ObjectStorage::Ecs})
        if (!run_transform(storage) || !run_sprite(storage) || !run_skeleton(storage))
            return 1;
    return run_controller() && serialized_tracks() ? 0 : 1;
}
