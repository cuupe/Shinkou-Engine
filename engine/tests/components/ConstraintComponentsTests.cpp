#include "shinkou/World.h"
#include "shinkou/components/CameraComponent.h"
#include "shinkou/components/ConstraintComponents.h"
#include "shinkou/editor/EditorDocument.h"
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;
using shinkou::editor::EditorDocument;
void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}
bool near(math::Vec3 actual, math::Vec3 expected) {
    return math::Length(actual - expected) <=
           64 * std::numeric_limits<float>::epsilon() * std::max(1.f, math::Length(expected));
}
math::Vec3 position(const GameObject &o) {
    return math::TransformPoint(o.transform_component()->world_matrix(), {});
}
math::Vec3 forward(const GameObject &o) {
    return math::Normalize(math::TransformVector(o.transform_component()->world_matrix(), {0, 0, 1}));
}
void check_published(GameObject &owner, ObjectStorage storage) {
    if (storage == ObjectStorage::Ecs) {
        auto *pose = owner.get_ecs_component<ecs::LocalToWorld>();
        require(pose && near(math::TransformPoint(pose->matrix, {}), position(owner)) &&
                    near(math::Normalize(math::TransformVector(pose->matrix, {0, 0, 1})), forward(owner)),
                "ECS world matrix not published in frame");
    }
}

void parent_constraint(ObjectStorage storage, ObjectStorage other) {
    World world;
    auto &parent = world.create_object("Root", other);
    auto &owner = parent.create_child("Socket", storage);
    auto &a = world.create_object("A", other);
    auto &b = world.create_object("B", storage);
    auto *c = owner.add_component<ParentConstraintComponent>();
    require(c && !c->bind(owner) && !c->set_property("target", ObjectRef{owner.id()}),
            "owner cannot constrain itself");
    parent.transform_component()->set_position({5, 0, 0});
    parent.transform_component()->set_scale({2, 2, 2});
    parent.transform_component()->set_rotation(math::FromAxisAngle({0, 1, 0}, .3f));
    owner.transform_component()->set_position({1, 0, 0});
    a.transform_component()->set_position({3, 1, 0});
    b.transform_component()->set_position({9, 1, 0});
    world.refresh_transforms();
    const auto before = position(owner);
    require(c->bind(a), "capture offset");
    world.update(0);
    require(near(position(owner), before), "bind moved owner");
    a.transform_component()->set_position({4, 1, 0});
    world.update(.1f);
    require(near(position(owner), before + math::Vec3{1, 0, 0}), "maintain offset");
    check_published(owner, storage);
    require(c->bind(a, false) && c->bind_secondary(b, false), "two targets");
    c->mix = .4f;
    c->copyScale = true;
    world.update(.1f);
    require(near(position(owner), {6, 1, 0}) && near(forward(owner), {0, 0, 1}) &&
                near(owner.transform_component()->local.scale, {.5f, .5f, .5f}),
            "parent-relative TRS blend");
    c->mix = 1;
    c->halfLife = .25f;
    a.destroy();
    world.update(.25f);
    require(near(position(owner), {7.5f, 1, 0}), "half life with missing zero-weight source");
    c->mix = .5f;
    world.update(.1f);
    require(near(position(owner), {7.5f, 1, 0}), "missing blended source changed owner");
    c->mix = 1;
    c->halfLife = 0;
    const auto retained = owner.transform_component()->local.position;
    parent.transform_component()->set_scale({0, 2, 1});
    world.update(.1f);
    require(near(owner.transform_component()->local.position, retained), "singular parent");
    parent.transform_component()->set_scale({3, 2, 1});
    world.update(.1f);
    require(near(owner.transform_component()->local.position, retained), "non-TRS shear");
    c->copyRotation = c->copyScale = false;
    world.update(.1f);
    require(near(position(owner), position(b)), "position-only accepts nonuniform basis");
    b.transform_component()->set_scale({0, 1, 1});
    world.refresh_transforms();
    require(!c->bind(b) && c->target.id != b.id(), "invalid bind must preserve target");
    c->set_enabled(false);
    b.transform_component()->set_position({});
    world.update(.1f);
    require(near(position(owner), {9, 1, 0}), "disabled constraint");
}

void billboard(ObjectStorage storage, ObjectStorage other) {
    World world;
    auto &a = world.create_object("View A", storage);
    auto &b = world.create_object("View B", other);
    auto *camA = a.add_component<CameraComponent>();
    auto *camB = b.add_component<CameraComponent>();
    auto &parent = world.create_object("Parent", other);
    auto &owner = parent.create_child("Label", storage);
    auto *label = owner.add_component<BillboardComponent>();
    auto *pose = owner.transform_component();
    parent.transform_component()->set_rotation(math::FromAxisAngle({0, 1, 0}, .75f));
    parent.transform_component()->set_scale({2, 3, .5f});
    pose->set_position({1, 2, 3});
    a.transform_component()->set_position({-2, 3, -4});
    b.transform_component()->set_position({3, 5, 4});
    auto faces = [&](const GameObject &view) {
        world.update(.1f);
        require(near(forward(owner), math::Normalize(position(view) - position(owner))), "camera choice");
        check_published(owner, storage);
    };
    faces(a);
    camB->priority = 2;
    faces(b);
    camB->set_enabled(false);
    faces(a);
    camB->set_enabled(true);
    camA->priority = 3;
    camA->active = false;
    faces(b);
    label->camera = {a.id()};
    faces(a);
    parent.transform_component()->set_local_transform({});
    pose->set_position({});
    label->mode = BillboardComponent::Mode::Cylindrical;
    world.update(.1f);
    require(near(forward(owner), math::Normalize(math::Vec3{-2, 0, -4})), "axis lock");
    const auto facing = forward(owner);
    a.transform_component()->set_position({0, 5, 0});
    world.update(.1f);
    require(near(forward(owner), facing), "parallel lock axis");
    label->mode = BillboardComponent::Mode::ScreenAligned;
    a.transform_component()->set_rotation(math::FromAxisAngle({0, 1, 0}, .6f));
    world.update(.1f);
    require(near(forward(owner), -forward(a)), "screen aligned");
    label->flip = true;
    world.update(.1f);
    require(near(forward(owner), forward(a)), "reverse front");
    label->mode = BillboardComponent::Mode::Spherical;
    label->flip = false;
    a.transform_component()->set_position({});
    world.update(.1f);
    require(near(forward(owner), forward(a)), "coincident camera");
    pose->set_rotation(math::Quat::Identity());
    a.transform_component()->set_position({1, 0, 0});
    label->halfLife = .25f;
    world.update(.25f);
    require(near(forward(owner), math::Normalize(math::Vec3{1, 0, 1})), "billboard damping");
    const auto saved = forward(owner);
    a.destroy();
    world.update(1);
    require(near(forward(owner), saved), "lost explicit camera");
}

void persistence() {
    World world;
    auto &root = world.create_object("Root");
    auto &first = root.create_child("Source", ObjectStorage::Ecs);
    auto &other = root.create_child("Another");
    auto *c = root.add_component<ParentConstraintComponent>();
    c->target = {first.id()};
    c->secondary = {other.id()};
    c->mix = .25f;
    c->offset.position = {1, 2, 3};
    c->copyRotation = false;
    auto *label = root.add_component<BillboardComponent>();
    label->camera = {other.id()};
    label->mode = BillboardComponent::Mode::Cylindrical;
    EditorDocument saved, decoded;
    std::string error, json;
    ObjectId selection{};
    require(EditorDocument::capture(world, root.id(), saved, error) && saved.to_json(json, error) &&
                EditorDocument::from_json(json, decoded, error) && decoded.restore(world, selection, error),
            "constraint scene round trip");
    auto *copy = world.find_object(selection);
    require(copy && copy->children().size() == 2, "constraint references lost");
    auto *p = copy->get_component<ParentConstraintComponent>();
    auto *b = copy->get_component<BillboardComponent>();
    require(p && b && p->target.id == copy->children()[0]->id() &&
                p->secondary.id == copy->children()[1]->id() && p->mix == .25f &&
                near(p->offset.position, {1, 2, 3}) && !p->copyRotation &&
                b->camera.id == p->secondary.id && b->mode == BillboardComponent::Mode::Cylindrical,
            "constraint settings lost");
}
} // namespace

int main() {
    try {
        parent_constraint(ObjectStorage::Regular, ObjectStorage::Ecs);
        parent_constraint(ObjectStorage::Ecs, ObjectStorage::Regular);
        billboard(ObjectStorage::Regular, ObjectStorage::Ecs);
        billboard(ObjectStorage::Ecs, ObjectStorage::Regular);
        persistence();
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
