#include "shinkou/Engine.h"
#include "shinkou/components/PhysicsComponents.h"
#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <iostream>
#include <limits>

namespace {
using namespace shinkou;
using namespace shinkou::components;

#define CHECK(expression)                                                                         \
    do {                                                                                          \
        if (!(expression)) {                                                                      \
            std::cerr << "Physics component test failed at line " << __LINE__ << ": "             \
                      << #expression << '\n';                                                     \
            return false;                                                                         \
        }                                                                                         \
    } while (false)

physics::PhysicsWorldConfig configuration() {
    physics::PhysicsWorldConfig config;
    config.backend = physics::PhysicsBackend::Simple;
    config.useFixedTimeStep = false;
    config.simpleGroundPlane = false;
    config.gravity = {0, -10, 0};
    return config;
}

bool near_position(math::Vec3 a, math::Vec3 b) {
    return math::Length(a - b) <= 64 * std::numeric_limits<float>::epsilon() *
                                     std::max(1.f, math::Length(b));
}

bool engine_tick() {
    EngineConfig config;
    config.window.visible = false;
    config.window.width = config.window.height = 32;
    config.audio.startDevice = false;
    config.logging.file = config.logging.console = false;
    {
        Engine disabled(config);
        CHECK(!disabled.physics_enabled() && !disabled.physics_scene());
    }
    config.enablePhysics = true;
    config.physics = configuration();
    Engine engine(config);
    CHECK(engine.initialize());
    auto &world = engine.world();
    auto &ball = world.create_object("Ball", ObjectStorage::Ecs);
    ball.transform_component()->set_position({0, 5, 0});
    ball.add_component<RigidBodyComponent>();
    ball.add_component<SphereColliderComponent>();
    auto &lamp = ball.create_child("Attached");
    lamp.transform_component()->set_position({0, 1, 0});
    engine.tick(.05f);
    auto *scene = engine.physics_scene();
    CHECK(scene && scene->body_count() == 1 && engine.physics()->statistics().simulationSteps == 1);
    physics::BodyState state;
    CHECK(engine.physics()->get_body_state(scene->body_id(ball), state));
    CHECK(state.position.y < 5 &&
          near_position(math::TransformPoint(lamp.transform_component()->world_matrix(), {}),
               state.position + math::Vec3{0, 1, 0}));
    ball.destroy();
    engine.tick(.05f);
    CHECK(!scene->body_count() && !engine.physics()->statistics().bodyCount);
    engine.shutdown();
    return true;
}

bool lifecycle(ObjectStorage storage) {
    physics::SimplePhysicsWorld backend(configuration());
    physics::BodyDesc external;
    external.position = {100, 0, 0};
    external.dynamic = false;
    const auto other = backend.create_body(external);
    CHECK(other);
    World world;
    PhysicsSceneSystem scene(backend);
    scene.prepare(world);
    CHECK(!scene.body_count());
    auto &object = world.create_object("Body", storage);
    auto *body = static_cast<RigidBodyComponent *>(object.add_component("RigidBody"));
    auto *box = static_cast<BoxColliderComponent *>(object.add_component("BoxCollider"));
    auto *material = object.add_component("PhysicsMaterial");
    CHECK(body && box && material);
    CHECK(!body->set_property("mass", -1.0));
    CHECK(!body->set_property("initialVelocity", math::Vec3{0, 0, NAN}));
    CHECK(!box->set_property("layer", std::uint64_t{1} << 32));
    CHECK(!box->set_property("halfExtents", math::Vec3{0, 1, 1}));
    CHECK(!material->set_property("restitution", 1.5));
    CHECK(body->settings().mass == 1);
    auto values = body->settings();
    values.mass = 2;
    values.linearDamping = 0;
    values.initialVelocity = {2, 0, 0};
    CHECK(body->configure(values));
    object.transform_component()->set_position({0, 5, 0});
    scene.prepare(world);
    CHECK(scene.body_count() == 1);
    const auto id = scene.body_id(object);
    physics::BodyState state;
    CHECK(backend.get_body_state(id, state) && state.userData == object.id() && state.dynamic);
    CHECK(near_position(state.position, {0, 5, 0}));
    backend.step(.1f);
    scene.synchronize(world);
    CHECK(backend.statistics().simulationSteps == 1);
    CHECK(backend.get_body_state(id, state) && state.position.y < 5);
    CHECK(near_position(state.position, object.transform_component()->local.position));
    if (storage == ObjectStorage::Ecs) {
        const auto *matrix = object.get_ecs_component<ecs::LocalToWorld>();
        CHECK(matrix && near_position(math::TransformPoint(matrix->matrix, {}), state.position));
    }
    CHECK(object.set_storage(storage == ObjectStorage::Ecs ? ObjectStorage::Regular
                                                          : ObjectStorage::Ecs));
    scene.prepare(world);
    CHECK(scene.body_id(object) == id);
    CHECK(backend.set_linear_velocity(id, {3, 4, 5}));
    CHECK(material->set_property("restitution", .75));
    auto *sphere = object.add_component("SphereCollider");
    auto *capsule = object.add_component("CapsuleCollider");
    CHECK(sphere && capsule && sphere->set_property("radius", .25));
    CHECK(!capsule->set_property("halfHeight", -1.0));
    scene.prepare(world);
    CHECK(scene.body_count() == 1 && backend.statistics().bodyCount == 2);
    CHECK(backend.get_body_state(scene.body_id(object), state));
    CHECK(near_position(state.linearVelocity, {3, 4, 5}));
    box->set_enabled(false);
    sphere->set_enabled(false);
    capsule->set_enabled(false);
    scene.prepare(world);
    CHECK(!scene.body_id(object) && backend.statistics().bodyCount == 1);
    sphere->set_enabled(true);
    scene.prepare(world);
    CHECK(scene.body_id(object));
    body->set_enabled(false);
    scene.prepare(world);
    CHECK(!scene.body_id(object));
    body->set_enabled(true);
    CHECK(body->set_property("kinematic", true));
    scene.prepare(world);
    object.transform_component()->set_position({2, 3, 4});
    scene.step(world, .1f);
    CHECK(backend.get_body_state(scene.body_id(object), state));
    CHECK(state.kinematic && near_position(state.position, {2, 3, 4}));
    CHECK(object.remove_component<RigidBodyComponent>());
    scene.prepare(world);
    CHECK(backend.get_body_state(scene.body_id(object), state) && !state.dynamic);
    CHECK(object.remove_component<SphereColliderComponent>());
    scene.prepare(world);
    CHECK(!scene.body_count());
    box->set_enabled(true);
    object.transform_component()->set_position({10, 0, 0});
    CHECK(box->set_property("simulationEnabled", false));
    scene.prepare(world);
    physics::RaycastHit hit;
    physics::RaycastQuery ray;
    ray.origin = {10, 3, 0};
    ray.direction = {0, -1, 0};
    CHECK(backend.raycast(ray, hit) && hit.body == scene.body_id(object));
    // A contact handler can remove an object after prepare, before writeback.
    object.destroy();
    scene.synchronize(world);
    CHECK(!scene.body_count() && backend.is_valid(other));
    return true;
}

bool continuous_collision() {
    for (bool enable : {false, true}) {
        auto config = configuration();
        config.gravity = {};
        physics::SimplePhysicsWorld backend(config);
        World world;
        PhysicsSceneSystem scene(backend);
        auto &wall = world.create_object("Thin wall");
        auto *box = wall.add_component<BoxColliderComponent>();
        CHECK(box && box->set_property("halfExtents", math::Vec3{.01f, 1, 1}));
        auto &ball = world.create_object("Projectile", ObjectStorage::Ecs);
        ball.transform_component()->set_position({-2, 0, 0});
        auto *sphere = ball.add_component<SphereColliderComponent>();
        auto *body = ball.add_component<RigidBodyComponent>();
        CHECK(sphere && sphere->set_property("radius", .1));
        CHECK(body && !body->settings().continuousCollision);
        CHECK(body->set_property("initialVelocity", math::Vec3{100, 0, 0}));
        scene.prepare(world);
        if (enable) {
            CHECK(body->set_property("continuousCollision", true));
            CHECK(body->settings().continuousCollision);
        }
        scene.step(world, .05f);
        const float x = ball.transform_component()->local.position.x;
        CHECK(enable ? x <= -.1f : x > 2.f);
    }
    return true;
}

bool hierarchy() {
    physics::SimplePhysicsWorld backend(configuration());
    PhysicsSceneSystem scene(backend);
    World world;
    auto &parent = world.create_object("Parent", ObjectStorage::Ecs);
    parent.transform_component()->set_position({5, 0, 0});
    parent.transform_component()->set_scale({2, 2, 2});
    parent.transform_component()->set_euler_degrees({0, 0, 90});
    parent.add_component<RigidBodyComponent>();
    parent.add_component<BoxColliderComponent>();
    auto &child = parent.create_child("Child");
    child.transform_component()->set_position({4, 0, 0});
    auto *body = child.add_component<RigidBodyComponent>();
    child.add_component<CapsuleColliderComponent>();
    CHECK(body->set_property("initialVelocity", math::Vec3{1, 0, 0}));
    scene.prepare(world);
    physics::BodyState state;
    const auto childId = scene.body_id(child);
    CHECK(backend.get_body_state(childId, state) && near_position(state.position, {5, 8, 0}));
    scene.step(world, .1f);
    CHECK(backend.get_body_state(childId, state));
    CHECK(near_position(math::TransformPoint(child.transform_component()->world_matrix(), {}),
               state.position));
    CHECK(scene.body_id(child) == childId && backend.statistics().simulationSteps == 1);
    parent.set_active(false);
    scene.prepare(world);
    CHECK(scene.body_count() == 0);
    parent.set_active(true);
    parent.transform_component()->set_scale({1, 2, 1});
    scene.prepare(world);
    CHECK(!scene.body_id(child) && scene.body_id(parent));
    parent.transform_component()->set_scale({1, 1, 1});
    scene.step(world, std::numeric_limits<float>::infinity());
    CHECK(scene.body_count() == 2 && backend.statistics().simulationSteps == 1);
    World other;
    auto &replacement = other.create_object("Replacement");
    replacement.add_component<SphereColliderComponent>();
    CHECK(!scene.body_id(replacement));
    scene.prepare(other);
    CHECK(!scene.body_id(parent) && scene.body_id(replacement));
    CHECK(scene.body_count() == 1 && backend.statistics().bodyCount == 1);
    other.clear_objects();
    scene.prepare(other);
    CHECK(!scene.body_count() && !backend.statistics().bodyCount);
    return true;
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && std::string_view(argv[1]) == "engine")
        return engine_tick() ? 0 : 1;
    return lifecycle(ObjectStorage::Regular) && lifecycle(ObjectStorage::Ecs) &&
                   continuous_collision() && hierarchy()
               ? 0
               : 1;
}
