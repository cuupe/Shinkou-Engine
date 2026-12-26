#include "shinkou/components/GameComponents.h"
#include "shinkou/editor/EditorDocument.h"
#include "shinkou/jobs/JobSystem.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;

void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}

bool near(math::Vec3 actual, math::Vec3 expected) {
    return math::Length(actual - expected) <=
           64 * std::numeric_limits<float>::epsilon() * std::max(1.f, math::Length(expected));
}

math::Vec3 position(const GameObject &object) {
    return math::TransformPoint(object.transform_component()->world_matrix(), {});
}

void scene_round_trip() {
    const char *names[] = {"Motion",         "Follow",            "Animator",
                           "TransformAnimation", "SpriteAnimation", "MeshRenderer",
                           "Light",           "Material",          "Shader",
                           "SkinnedMesh",     "SpriteRenderer",    "Camera2D",
                           "Tilemap",         "ParticleEmitter2D", "RigidBody",
                           "BoxCollider",     "SphereCollider",    "CapsuleCollider",
                           "PhysicsMaterial", "AudioListener", "LookAtConstraint"};
    World world;
    const auto available = world.component_types();
    auto &object = world.create_object("Components");
    for (const auto *name : names) {
        require(std::count(available.begin(), available.end(), name) == 1, name);
        auto *component = object.add_component(name);
        require(component && component->registered_type_name() == name &&
                    component->type_name() == name && !component->properties().empty(),
                std::string("Missing type or reflected properties for ") + name);
        require(!object.add_component(name), std::string("Duplicate accepted for ") + name);
    }
    object.get_component<MotionComponent>()->motion.velocity = {1, 2, 3};
    object.get_component<FollowComponent>()->halfLife = .75f;
    object.get_component<AnimatorComponent>()->asset = "motions/walk";
    object.get_component<TransformAnimationComponent>()->to.position = {0, 5, 1};
    object.get_component<SpriteAnimationComponent>()->frameCount = 4;
    object.get_component<MeshRendererComponent>()->meshAsset = "models/robot";
    object.get_component<LightComponent>()->light.intensity = 12;
    object.get_component<MaterialComponent>()->material.roughness = .25f;
    object.get_component<ShaderComponent>()->shaderAsset = "shaders/metal";
    object.get_component<SkinnedMeshComponent>()->skinAsset = "skins/robot";
    object.get_component<SpriteRendererComponent>()->sprite.pivot = {.25f, .75f};
    object.get_component<Camera2DComponent>()->height = 14;
    object.get_component<ParticleEmitter2DComponent>()->rate = 18;
    auto *map = object.get_component<TilemapComponent>();
    map->style.columns = map->style.rows = 2;
    map->cellSize = {3, 4};
    require(map->set_tiles(2, 2, {3, TilemapComponent::empty, 0, 1}), "Tile setup failed");
    require(object.get_component<RigidBodyComponent>()->set_property("mass", 8.0) &&
                object.get_component<BoxColliderComponent>()->set_property(
                    "halfExtents", math::Vec3{1, 2, 3}) &&
                object.get_component<SphereColliderComponent>()->set_property("radius", 2.0) &&
                object.get_component<CapsuleColliderComponent>()->set_property("halfHeight", 2.0) &&
                object.get_component<PhysicsMaterialComponent>()->set_property("restitution", .5),
            "Reflected physics edits failed");
    object.get_component<LightComponent>()->set_enabled(false);

    using editor::EditorDocument;
    std::string json, error;
    EditorDocument saved, decoded;
    require(EditorDocument::capture(world, object.id(), saved, error), error);
    require(saved.to_json(json, error), error);
    require(json.find("hasProgram") == std::string::npos, "Runtime shader state was serialized");
    require(EditorDocument::from_json(json, decoded, error), error);
    ObjectId selection{};
    require(decoded.restore(world, selection, error), error);
    auto *copy = world.find_object(selection);
    require(copy && world.object_count() == 1 && copy->name() == "Components", "Selection lost");
    require(copy->component_count() == std::size(names) + 1, "Lost components on restore");
    require(!copy->get_component<LightComponent>()->enabled() &&
                copy->get_component<LightComponent>()->light.intensity == 12 &&
                copy->get_component<AnimatorComponent>()->asset == "motions/walk" &&
                copy->get_component<TransformAnimationComponent>()->to.position.y == 5 &&
                copy->get_component<ShaderComponent>()->shaderAsset == "shaders/metal" &&
                copy->get_component<SpriteRendererComponent>()->sprite.pivot.y == .75f &&
                copy->get_component<RigidBodyComponent>()->settings().mass == 8,
            "Reflected properties did not survive restore");
    const auto *restored = copy->get_component<TilemapComponent>();
    require(restored->width() == 2 && restored->height() == 2 && restored->cellSize.x == 3 &&
                restored->tile(0, 0) == 3 && restored->tile(1, 0) == TilemapComponent::empty &&
                restored->tile(1, 1) == 1,
            "Tile contents did not survive restore");
    std::string again;
    require(EditorDocument::capture(world, selection, saved, error), error);
    require(saved.to_json(again, error), error);
    require(json == again, "Serialized properties drifted across the round trip");
    require(copy->set_storage(ObjectStorage::Ecs), "Failed to promote restored object");
    auto *nativePose = copy->get_ecs_component<ecs::LocalTransform>();
    require(nativePose != nullptr, "Missing native local pose");
    nativePose->position = {3, -7, 11};
    require(EditorDocument::capture(world, selection, saved, error) && saved.objects.front().ecs,
            "Authoring ECS storage lost");
    require(saved.restore(world, selection, error), error);
    copy = world.find_object(selection);
    require(copy && copy->has_ecs_entity() &&
                near(copy->transform_component()->local.position, {3, -7, 11}) &&
                near(copy->get_ecs_component<ecs::LocalTransform>()->position, {3, -7, 11}),
            "Native local edit did not survive scene capture");
    copy->add_ecs_component<MotionBody>();
    require(!EditorDocument::capture(world, selection, saved, error),
            "A document would silently discard ECS data");
}

void aim_constraint(ObjectStorage storage) {
    World w;
    auto &parent = w.create_object("parent");
    auto &owner = parent.create_child("aim", storage);
    auto &goal = w.create_object("goal", ObjectStorage::Ecs);
    auto *aim = owner.add_component<LookAtConstraintComponent>();
    require(!aim->set_property("target", ObjectRef{owner.id()}) &&
                aim->set_property("target", ObjectRef{goal.id()}), "Invalid aim target");
    parent.transform_component()->set_scale({2, 3, .5f});
    parent.transform_component()->set_rotation(math::FromAxisAngle({0, 1, 0}, .7f));
    owner.transform_component()->set_position({1, 2, 3});
    for (auto point : {math::Vec3{3, 1, -7}, math::Vec3{0, 0, 0}, math::Vec3{-4, 1, 5}}) {
        goal.transform_component()->set_position(point);
        w.update(.1f);
        const auto &m = owner.transform_component()->world_matrix();
        require(near(math::Normalize(math::TransformVector(m, {0, 0, 1})),
                     math::Normalize(point - position(owner))), "Spatial aim missed target");
    }
    parent.transform_component()->set_local_transform({});
    owner.transform_component()->set_local_transform({});
    goal.transform_component()->set_position({0, 2, 0});
    w.update(.1f);
    auto *pose = owner.transform_component();
    require(near(math::Rotate(pose->local.rotation, {0, 0, 1}), {0, 1, 0}), "Parallel up fallback");
    pose->set_rotation(math::Quat::Identity());
    require(aim->set_property("mode", EnumValue{1}), "Planar aim mode");
    goal.transform_component()->set_position({0, 1, 8});
    aim->halfLife = .25f;
    w.update(.25f);
    const auto halfway = math::Normalize(math::Vec3{1, 1, 0});
    auto facing = [pose] { return math::Rotate(pose->local.rotation, {1, 0, 0}); };
    require(near(facing(), halfway), "Planar half-life");
    aim->halfLife = 0;
    goal.transform_component()->set_position({0, 0, 2});
    w.update(.25f);
    require(near(facing(), halfway), "Coincident target changed orientation");
    goal.transform_component()->set_position({-1, 0, 0});
    parent.transform_component()->set_scale({0, 1, 1});
    w.update(.25f);
    require(near(facing(), halfway), "Singular parent changed orientation");
    parent.transform_component()->set_scale({1, 1, 1});
    goal.destroy();
    w.update(.25f);
    require(near(facing(), halfway), "Destroyed target changed orientation");
}

struct SwitchStorage final : Component {
    unsigned updates{};
    void on_update(Seconds) override {
        ++updates;
        const auto next = storage() == ObjectStorage::Regular ? ObjectStorage::Ecs
                                                              : ObjectStorage::Regular;
        require(game_object().set_storage(next), "Callback storage change failed");
    }
};

struct MoveOther final : Component {
    GameObject *target{};
    void on_update(Seconds) override {
        target->set_storage(ObjectStorage::Regular);
    }
};

void migrate_during_dispatch() {
    World world;
    auto &first = world.create_object("first");
    auto &later = world.create_object("later", ObjectStorage::Ecs);
    first.add_component<MoveOther>()->target = &later;
    later.add_component<MotionComponent>()->motion.velocity.x = 1;
    world.update(1);
    require(near(position(later), {1, 0, 0}), "Moving another actor skipped its update");
    later.set_active(false);
    require(later.lifecycle_state() == LifecycleState::Inactive &&
                !later.get_component<MotionComponent>()->is_active_and_enabled(),
            "Inactive lifecycle state");
    later.set_active(true);
    require(later.lifecycle_state() == LifecycleState::Alive &&
                later.get_component<MotionComponent>()->is_active_and_enabled(),
            "Reactivated lifecycle state");
}

void storage_and_index() {
    World world;
    auto &parent = world.create_object("Parent");
    auto &child = parent.create_child("Child");
    parent.transform_component()->set_position({10, 0, 0});
    child.transform_component()->set_position({2, 0, 0});
    world.refresh_transforms();
    require(child.set_storage(ObjectStorage::Ecs) &&
                near(math::TransformPoint(child.get_ecs_component<ecs::LocalToWorld>()->matrix, {}),
                     {12, 0, 0}),
            "Promotion lost a clean world matrix");
    require(child.set_storage(ObjectStorage::Regular), "Demotion failed");
    auto *switcher = child.add_component<SwitchStorage>();
    auto *motion = child.add_component<MotionComponent>();
    motion->motion.velocity = {1, 0, 0};
    for (unsigned frame = 1; frame <= 6; ++frame) {
        world.update(1);
        const auto expected = frame % 2 ? ObjectStorage::Ecs : ObjectStorage::Regular;
        require(switcher->updates == frame && child.storage() == expected &&
                    motion->storage() == expected && switcher->storage() == expected &&
                    child.transform_component()->storage() == expected,
                "Storage callback ran twice, was skipped, or left stale storage metadata");
        const math::Vec3 goal{12.f + frame, 0, 0};
        require(near(position(child), goal), "Same-frame transform mismatch");
        const auto *matrix = child.get_ecs_component<ecs::LocalToWorld>();
        require(expected == ObjectStorage::Ecs
                    ? matrix && near(math::TransformPoint(matrix->matrix, {}), goal)
                    : !matrix,
                "Chunk and component transforms disagree after switching storage");
    }

    auto &other = world.create_object("Other", ObjectStorage::Ecs);
    auto *disabled = parent.add_component<MotionComponent>();
    disabled->set_enabled(false);
    auto *tail = other.add_component<MotionComponent>();
    const auto oldId = motion->id();
    require(child.remove_component<MotionComponent>() && !world.find_component(oldId),
            "Removed component is still addressable");
    unsigned visited = 0;
    world.each_component<MotionComponent>([&](MotionComponent &item) {
        require(&item == disabled || &item == tail, "Stale component in the type index");
        ++visited;
        item.motion.drag = 7;
    });
    require(visited == 2 && disabled->motion.drag == 7 && tail->motion.drag == 7,
            "Index lost a disabled component or its swap replacement");
    other.destroy();
    visited = 0;
    const World &view = world;
    view.each_component<MotionComponent>([&](const MotionComponent &item) {
        require(&item == disabled && !item.enabled(), "Unexpected const query result");
        ++visited;
    });
    require(visited == 1, "Wrong index size after destruction");
    world.clear_objects();
    view.each_component<MotionComponent>([&](const auto &) { ++visited; });
    require(visited == 1 && !world.component_count(), "Clearing the world retained components");
}

void object_motion(ObjectStorage storage) {
    World world, foreign;
    auto &target = world.create_object("Target", storage);
    target.transform_component()->set_position({3, 2, 1});
    auto *driver = target.add_component<MotionComponent>();
    driver->motion = {{4, 0, 0}, {4, 0, 0}, {0, 0, math::Pi}, 1, 3};
    auto &parent = world.create_object("Parent", storage);
    parent.transform_component()->set_position({5, 2, 1});
    parent.transform_component()->set_scale({2, 2, 2});
    parent.transform_component()->set_euler_degrees({0, 0, 90});
    auto &child = parent.create_child("Follower", storage == ObjectStorage::Ecs
                                                     ? ObjectStorage::Regular
                                                     : ObjectStorage::Ecs);
    auto *follow = child.add_component<FollowComponent>();
    require(!follow->follow(child) && !follow->follow(foreign.create_object()) &&
                follow->follow(target),
            "Follow accepted an invalid target or refused a valid one");
    follow->offset = {1, 2, 3};
    follow->halfLife = 0;
    world.update(.5f);
    require(near(driver->motion.velocity, {3, 0, 0}) && near(position(target), {4.5f, 2, 1}) &&
                near(math::Rotate(target.transform_component()->local.rotation, {1, 0, 0}),
                     {0, 1, 0}),
            "Velocity limit, rotation, or integration failed");
    require(near(position(child), {4, 4, 4}), "Follower did not use the frame-start snapshot");
    follow->halfLife = .5f;
    driver->motion.angularVelocity.x = std::numeric_limits<float>::infinity();
    driver->motion.acceleration = {-5, 0, 0};
    world.update(.5f);
    require(near(position(target), {4.5f, 2, 1}) && near(driver->motion.velocity, {3, 0, 0}),
            "Invalid motion partially committed");
    require(near(position(child), {4.75f, 4, 4}), "Half-life interpolation failed");
    target.destroy();
    world.update(.5f);
    require(near(position(child), {4.75f, 4, 4}), "Destroyed target was still followed");
}

std::vector<math::Mat4> chunk_motion(jobs::JobSystem *jobs) {
    World world;
    world.set_job_system(jobs);
    world.add_ecs_system<MotionSystem>();
    world.update(.5f); // Empty query before any archetype exists.
    auto &registry = world.ecs();
    auto &shape = registry.store().archetype<MotionBody, ecs::LocalToWorld>();
    std::vector<Entity> entities(4099); // Several work partitions and a partially filled chunk.
    registry.create_batch(shape, entities.data(), entities.size());
    for (std::size_t i = 0; i < entities.size(); ++i) {
        auto &body = registry.get<MotionBody>(entities[i]);
        body.pose.position = {float(i), 1, 0};
        body.motion = {{1, 0, 0}, {0, 2, 0}, {0, 0, math::Pi}, 2, 0};
        registry.get<ecs::LocalToWorld>(entities[i]).matrix = math::Translation({-1, 0, 0});
    }
    const auto body = [&](std::size_t i) -> MotionBody & {
        return registry.get<MotionBody>(entities[i]);
    };
    body(0).motion.acceleration.y = std::numeric_limits<float>::quiet_NaN();
    body(1).motion.angularVelocity.z = std::numeric_limits<float>::max();
    body(2).pose.rotation = {0, 0, 0, 0};
    body(3).motion.drag = -1;
    body(4).motion.angularVelocity.z = 1.e-8f;
    auto &authored = world.create_object("Owned", ObjectStorage::Ecs);
    authored.transform_component()->set_position({12, 0, 0});
    authored.add_ecs_component<MotionBody>().motion.velocity = {99, 0, 0};
    world.update(std::numeric_limits<float>::infinity());
    require(near(body(5).pose.position, {5, 1, 0}), "Invalid dt advanced ECS motion");
    world.update(.5f);
    const auto *owned = authored.get_ecs_component<ecs::LocalToWorld>();
    require(owned && near(math::TransformPoint(owned->matrix, {}), {12, 0, 0}),
            "Native motion overwrote a GameObject transform");
    std::vector<math::Mat4> result;
    result.reserve(entities.size());
    for (std::size_t i = 0; i < entities.size(); ++i) {
        const auto &matrix = registry.get<ecs::LocalToWorld>(entities[i]).matrix;
        result.push_back(matrix);
        if (i < 4) {
            require(near(body(i).motion.velocity, {1, 0, 0}) &&
                        near(body(i).pose.position, {float(i), 1, 0}) &&
                        near(math::TransformPoint(matrix, {}), {-1, 0, 0}),
                    "Rejected chunk input changed output");
        } else {
            require(near(body(i).motion.velocity, {.5f, .5f, 0}) &&
                        near(math::TransformPoint(matrix, {}), {float(i) + .25f, 1.25f, 0}) &&
                        near(math::TransformVector(matrix, {1, 0, 0}),
                             i == 4 ? math::Vec3{1, 0, 0} : math::Vec3{0, 1, 0}),
                    "Chunk result disagrees with the scalar solution");
        }
    }
    require(body(4).pose.rotation.z > 0, "Tiny angular increments were dropped");
    return result;
}
} // namespace

int main() {
    try {
        scene_round_trip();
        aim_constraint(shinkou::ObjectStorage::Regular);
        aim_constraint(shinkou::ObjectStorage::Ecs);
        migrate_during_dispatch();
        storage_and_index();
        object_motion(shinkou::ObjectStorage::Regular);
        object_motion(shinkou::ObjectStorage::Ecs);
        const auto serial = chunk_motion(nullptr);
        shinkou::jobs::JobSystem jobs(3);
        const auto parallel = chunk_motion(&jobs);
        for (std::size_t i = 0; i < serial.size(); ++i)
            require(std::equal(serial[i].m, serial[i].m + 16, parallel[i].m),
                    "Serial and parallel outputs differ");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
