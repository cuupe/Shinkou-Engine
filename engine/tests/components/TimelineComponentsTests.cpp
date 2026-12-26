#include "shinkou/World.h"
#include "shinkou/components/TimelineComponents.h"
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
bool close(float a, float b) { return std::abs(a - b) <= .00002f; }
ObjectStorage other(ObjectStorage s) {
    return s == ObjectStorage::Ecs ? ObjectStorage::Regular : ObjectStorage::Ecs;
}

AnimationClip sequence() {
    AnimationClip clip(3);
    clip.set_name("gate");
    clip.set_duration(1);
    clip.track(0).positions = {{0, {}}, {1, {8, 0, 0}}};
    clip.track(1).rotations = {{0, {}}, {1, math::FromAxisAngle({0, 0, 1}, math::HalfPi)}};
    clip.track(1).rotationInterpolation = Interpolation::CubicSpline;
    clip.track(1).rotationTangents.resize(2);
    clip.track(2).scales = {{0, {1, 1, 1}}, {.5f, {3, 2, 1}}};
    clip.track(2).scaleInterpolation = Interpolation::Step;
    clip.events = {{0, 1}, {.25f, 2, 7}, {.25f, 3}, {1, 4}};
    clip.curves.resize(1);
    auto &curve = clip.curves.front();
    curve.name = "intensity";
    curve.keys = {{0, 0}, {1, 1}};
    curve.interpolation = Interpolation::CubicSpline;
    curve.tangents.resize(2);
    curve.tangents[0].out = 2;
    return clip;
}

bool playback(ObjectStorage storage) {
    World world, foreign;
    auto &owner = world.create_object("gate", storage);
    auto &a = owner.create_child("a", other(storage));
    auto &b = owner.create_child("b", storage);
    auto &x = a.transform_component()->local;
    auto &y = b.transform_component()->local;
    CHECK(b.transform_component()->set_position({11, 2, 0}));
    auto *p = dynamic_cast<TimelinePlayerComponent *>(owner.add_component("TimelinePlayer"));
    const auto asset = TimelineResource::publish(sequence());
    CHECK(p && asset && asset->track_count() == 3 && asset->duration() == 1);
    CHECK(p->bind(asset, {{a.id()}, {b.id()}, {a.id()}}));
    CHECK(!p->set_target(1, foreign.create_object("foreign")));
    CHECK(!p->set_target(3, a) && !p->clear_target(3));
    world.update(.25f);
    CHECK(close(x.position.x, 2) && x.scale.x == 1 && close(y.position.x, 11));
    CHECK(close(a.transform_component()->world_matrix().m[12], 2));
    if (a.storage() == ObjectStorage::Ecs)
        CHECK(close(a.get_ecs_component<ecs::LocalToWorld>()->matrix.m[12], 2));
    CHECK(p->events().size() == 2 && p->events()[0].id == 2 && p->events()[1].id == 3);
    CHECK(p->events()[0].payload == 7 && !p->events_overflowed());
    CHECK(p->sample_curve(1, 42) == 42 && close(p->sample_curve(0), .4375f));
    CHECK(owner.set_storage(other(storage)) && a.set_storage(storage));
    world.update(.25f);
    CHECK(close(x.position.x, 4) && x.scale.x == 3 && p->events().size() == 0);
    CHECK(close(math::Rotate(y.rotation, {1, 0, 0}).x, std::sqrt(.5f)));
    p->pause();
    world.update(1);
    CHECK(!p->playing() && close(p->time(), .5f));
    CHECK(!p->seek(invalid) && p->seek(-5) && close(x.position.x, 0));
    CHECK(p->seek(2) && close(x.position.x, 8) && p->events().size() == 0);
    p->speed = -1;
    CHECK(p->restart() && p->time() == 1);
    world.update(.75f);
    CHECK(p->events().size() == 2 && p->events()[0].id == 3 && p->events()[1].id == 2);
    CHECK(close(x.position.x, 2));
    world.update(.5f);
    CHECK(!p->playing() && p->time() == 0 && p->events().size() == 1 && p->events()[0].id == 1);
    world.update(.5f);
    CHECK(p->events().size() == 0);
    p->speed = 1;
    p->mode = PlaybackMode::Loop;
    p->play();
    a.set_active(false);
    world.update(.25f);
    CHECK(close(x.position.x, 0) && p->time() == .25f);
    p->set_enabled(false);
    world.update(.25f);
    CHECK(p->events().size() == 0 && p->time() == .25f);
    p->set_enabled(true);
    a.set_active(true);
    world.update(.25f);
    CHECK(close(x.position.x, 4));
    CHECK(p->clear_target(0) && !p->target(0).id);
    world.update(.25f);
    CHECK(close(x.position.x, 4));
    CHECK(p->set_target(0, a));
    b.destroy();
    world.update(.25f);
    CHECK(!p->target(1).id && close(x.position.x, 0));
    CHECK(p->events().size() == 2 && p->events()[0].id == 4 && p->events()[1].id == 1);
    p->stop();
    CHECK(!p->playing() && p->time() == 0 && p->events().size() == 0);
    p->unbind();
    CHECK(!p->resource() && !p->seek(0) && !p->restart() && p->sample_curve(0, 12) == 12);
    return true;
}

bool sharing_and_validation() {
    auto clip = sequence();
    clip.track(0).positions[1].time = 0;
    CHECK(!TimelineResource::publish(clip));
    clip = sequence();
    clip.track(1).rotationTangents.clear();
    CHECK(!TimelineResource::publish(clip));
    clip = sequence();
    clip.track(1).rotations[0].value = {0, 0, 0, 0};
    CHECK(!TimelineResource::publish(clip));
    clip = sequence();
    clip.events[2].time = .125f;
    CHECK(!TimelineResource::publish(clip));
    clip = sequence();
    clip.curves[0].keys[0].value = invalid;
    CHECK(!TimelineResource::publish(clip));
    clip = sequence();
    clip.resize_tracks(4);
    CHECK(!TimelineResource::publish(clip));
    clip.resize_tracks(2);
    clip.track(1) = clip.track(0);
    const auto asset = TimelineResource::publish(clip);
    CHECK(asset);
    World world;
    auto &a = world.create_object("a", ObjectStorage::Ecs);
    auto &b = world.create_object("b");
    auto *p = a.add_component<TimelinePlayerComponent>();
    auto *q = b.add_component<TimelinePlayerComponent>();
    CHECK(p && q && p->bind(asset) && q->bind(asset));
    CHECK(p->set_target(0, a) && q->set_target(1, b));
    CHECK(!p->set_target(1, a));
    CHECK(!p->bind(asset, {{a.id()}, {a.id()}}));
    CHECK(!p->bind(asset, {{a.id()}}) && !p->bind(asset, {{a.id()}, {99999}}));
    CHECK(p->target(0).id == a.id() && !p->target(1).id);
    CHECK(q->seek(.5f));
    world.update(.25f);
    CHECK(p->resource() == q->resource() && p->time() == .25f && q->time() == .75f);
    CHECK(close(a.transform_component()->local.position.x, 2));
    CHECK(close(b.transform_component()->local.position.x, 6));
    p->speed = invalid;
    world.update(.25f);
    CHECK(p->time() == .25f && p->events().size() == 0 && !p->restart());
    return true;
}

bool markers() {
    AnimationClip clip;
    clip.set_duration(1);
    CHECK(!TimelineResource::publish(clip));
    clip.events = {{0, 1}, {.5f, 2}, {1, 3}};
    const auto asset = TimelineResource::publish(clip);
    CHECK(asset && asset->copy_clip().track_count() == 0);
    World world;
    auto *p = world.create_object().add_component<TimelinePlayerComponent>();
    CHECK(p && p->bind(asset));
    p->mode = PlaybackMode::PingPong;
    world.update(1.5f);
    CHECK(p->time() == .5f && p->events().size() == 3);
    CHECK(p->events()[0].id == 2 && p->events()[1].id == 3 && p->events()[2].id == 2);
    world.update(.5f);
    CHECK(p->time() == 0 && p->events().size() == 1 && p->events()[0].id == 1);
    p->mode = PlaybackMode::Loop;
    world.update(1e20f);
    CHECK(p->time() == 0 && p->events().size() == 32 && p->events_overflowed());
    CHECK(p->seek(.5f) && !p->events_overflowed() && p->events().size() == 0);
    p->speed = -1;
    world.update(.75f);
    CHECK(p->time() == .75f && p->events().size() == 2);
    CHECK(p->events()[0].id == 1 && p->events()[1].id == 3);
    return true;
}

bool persistence() {
    using editor::EditorDocument;
    World world;
    auto &owner = world.create_object("director", ObjectStorage::Ecs);
    auto &target = owner.create_child("panel");
    auto *p = owner.add_component<TimelinePlayerComponent>();
    const auto asset = TimelineResource::publish(sequence());
    CHECK(p && p->bind(asset, {{target.id()}, {target.id()}, {target.id()}}));
    CHECK(p->set_property("speed", 2.0) && p->set_property("mode", EnumValue{1}));
    CHECK(!p->set_property("mode", EnumValue{3}) && !p->set_property("time", .5));
    CHECK(p->seek(.25f));
    p->pause();
    PropertyArray data;
    for (const auto &prop : p->properties())
        if (prop.name == "timeline")
            data = std::get<PropertyArray>(prop.get());
    CHECK(data.values.size() > 8);
    auto bad = data;
    bad.values[2] = (std::numeric_limits<std::uint64_t>::max)();
    CHECK(!p->set_property("timeline", bad));
    bad = data;
    bad.values[3] = ObjectRef{123456};
    CHECK(!p->set_property("timeline", bad));
    bad = data;
    bad.values.pop_back();
    CHECK(!p->set_property("timeline", bad));
    bad = data;
    bad.values.emplace_back(0.0);
    CHECK(!p->set_property("timeline", bad));
    CHECK(p->resource() == asset && p->time() == .25f && p->target(0).id == target.id());

    EditorDocument saved, decoded;
    std::string error, json;
    ObjectId selection{};
    CHECK(EditorDocument::capture(world, owner.id(), saved, error));
    CHECK(saved.to_json(json, error) && EditorDocument::from_json(json, decoded, error));
    CHECK(decoded.restore(world, selection, error));
    auto *root = world.find_object(selection);
    CHECK(root && root->children().size() == 1);
    auto *r = root->get_component<TimelinePlayerComponent>();
    CHECK(r && !r->playing() && r->mode == PlaybackMode::Loop && r->speed == 2);
    CHECK(r->resource() && r->resource()->copy_clip().name() == "gate");
    CHECK(r->target(1).id == root->children()[0]->id());
    CHECK(r->seek(.5f) && close(r->sample_curve(0), .75f));
    const auto &local = root->children()[0]->transform_component()->local;
    CHECK(close(local.position.x, 4) && local.scale.x == 3);
    CHECK(close(math::Rotate(local.rotation, {1, 0, 0}).x, std::sqrt(.5f)));
    CHECK(EditorDocument::capture_subtree(*root, saved, error));
    CHECK(saved.instantiate(world, 0, selection, error));
    auto *clone = world.find_object(selection);
    CHECK(clone && clone != root && clone->children().size() == 1);
    auto *copy = clone->get_component<TimelinePlayerComponent>();
    CHECK(copy && copy->target(0).id == clone->children()[0]->id());
    CHECK(copy->seek(.25f) && close(local.position.x, 4));
    CHECK(close(clone->children()[0]->transform_component()->local.position.x, 2));
    CHECK(copy->set_property("timeline", PropertyArray{}) && !copy->resource());
    return true;
}
} // namespace

int main() {
    if (!playback(ObjectStorage::Regular) || !playback(ObjectStorage::Ecs) ||
        !sharing_and_validation() || !markers() || !persistence())
        return 1;
    std::cout << "Timeline component checks passed\n";
    return 0;
}
