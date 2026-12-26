#include "shinkou/physics/SimplePhysicsWorld.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <random>
#include <utility>
#include <vector>

namespace {
using namespace shinkou::physics;
using namespace shinkou::math;

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << __func__ << " line " << __LINE__ << " failed: " #expr "\n";               \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

PhysicsWorldConfig settings() {
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::Simple;
    config.enableContactEvents = true;
    config.simpleGroundPlane = false;
    config.gravity = {};
    return config;
}

bool near(Vec3 a, Vec3 b) {
    return Length(a - b) < 2.e-5f * std::max(1.f, Length(b));
}

// Independent O(n^2) reference including corrections to both endpoints.
// Shuffle positions between steps to exercise refits and repartitioning.
bool reference_scene() {
    auto config = settings();
    // This independent reference performs exactly one positional sweep.
    config.positionIterations = 1;
    SimplePhysicsWorld world(config);
    using Pair = std::pair<BodyId, BodyId>;
    std::vector<Pair> previous;
    std::vector<ContactEvent> events;
    std::vector<BodyDesc> bodies(113);
    std::mt19937 rng(152);
    auto sample = [&] { return float(int(rng() % 65) - 32) * .0625f; };
    for (unsigned i = 0; i < bodies.size(); ++i) {
        auto &b = bodies[i];
        b.dynamic = i % 5 != 1;
        b.kinematic = b.dynamic && i % 7 == 4;
        b.enabled = i % 13 != 5;
        b.filter = {1u << (i % 3), i % 4 == 0 ? 3u : 7u};
        b.halfExtents = {.25f, .375f, .5f};
        CHECK(world.create_body(b) == i + 1);
    }
    for (int step = 0; step < 50; ++step) {
        for (unsigned i = 0; i < bodies.size(); ++i) {
            auto &b = bodies[i];
            b.position = {sample(), sample(), sample()};
            if (step % 6 == 1)
                b.position.z += float((i * 79) % 113) * 20;
            CHECK(world.set_body_transform(i + 1, b.position, {}));
        }
        std::vector<Pair> now;
        for (unsigned i = 0; i < bodies.size(); ++i) {
            auto &a = bodies[i];
            for (unsigned j = i + 1; j < bodies.size(); ++j) {
                auto &b = bodies[j];
                if (!a.enabled || !b.enabled || (!a.dynamic && !b.dynamic) ||
                    !(a.filter.layer & b.filter.mask) || !(b.filter.layer & a.filter.mask))
                    continue;
                auto d = b.position - a.position;
                auto overlap = a.halfExtents + b.halfExtents;
                int axis = 0;
                for (int k = 0; k < 3; ++k) {
                    overlap[k] -= std::abs(d[k]);
                    if (overlap[k] < overlap[axis])
                        axis = k;
                }
                if (overlap[axis] < -1.e-4f)
                    continue;
                now.emplace_back(i + 1, j + 1);
                const bool left = a.dynamic && !a.kinematic, right = b.dynamic && !b.kinematic;
                const float move = std::copysign(std::max(0.f, overlap[axis]), d[axis]) *
                                   (left && right ? .5f : 1.f);
                if (left)
                    a.position[axis] -= move;
                if (right)
                    b.position[axis] += move;
            }
        }
        world.step(config.fixedTimeStep);
        world.drain_contact_events(events);
        unsigned cursor = 0;
        auto event = [&](Pair p, ContactPhase phase) {
            if (cursor == events.size())
                return false;
            const auto &e = events[cursor++];
            return e.bodyA == p.first && e.bodyB == p.second && e.phase == phase;
        };
        for (const auto &p : now)
            CHECK(event(p, std::binary_search(previous.begin(), previous.end(), p)
                               ? ContactPhase::Persist
                               : ContactPhase::Begin));
        for (const auto &p : previous)
            if (!std::binary_search(now.begin(), now.end(), p))
                CHECK(event(p, ContactPhase::End));
        CHECK(events.size() == cursor);
        previous = std::move(now);
        for (unsigned i = 0; i < bodies.size(); ++i) {
            BodyState state;
            CHECK(world.get_body_state(i + 1, state));
            CHECK(near(state.position, bodies[i].position));
        }
    }
    return true;
}

bool chain_and_lifecycle() {
    auto config = settings();
    SimplePhysicsWorld world(config);
    BodyDesc b;
    const auto moving = world.create_body(b);
    b.dynamic = false;
    b.position.x = -.25f;
    world.create_body(b);
    b.position.x = 1.5f;
    world.create_body(b);
    for (int i = 0; i < 100; ++i) {
        b.position.x = 5.f + i * 3;
        world.create_body(b);
    }
    world.step(config.fixedTimeStep);
    std::vector<ContactEvent> events;
    world.drain_contact_events(events);
    CHECK(events.size() == 2 && events[1].bodyA == moving && events[1].bodyB == 3);
    BodyState s;
    CHECK(world.get_body_state(moving, s) && near(s.position, {.5f, 0, 0}));
    RaycastQuery q;
    q.origin = {.5f, 5, 0};
    q.direction = {0, -2, 0};
    q.includeStatic = false;
    RaycastHit hit;
    CHECK(world.raycast(q, hit) && hit.body == moving);
    CHECK(world.set_body_transform(moving, {0, 0, 10}, {}));
    CHECK(!world.raycast(q, hit));
    q.origin.z = 10;
    CHECK(world.raycast(q, hit));
    for (BodyId id = 1; id <= 99; ++id)
        world.destroy_body(id);
    CHECK(!world.raycast(q, hit));
    CHECK(!world.is_valid(moving) && !world.set_linear_velocity(moving, {}));
    CHECK(world.statistics().activeDynamicBodyCount == 0 && world.statistics().bodyCount == 4);
    std::vector<BodyId> ids;
    world.get_body_ids(ids);
    CHECK(ids == std::vector<BodyId>({100, 101, 102, 103}));
    b.position = {.5f, 0, 10};
    const auto first = world.create_body(b), last = world.create_body(b);
    q.includeStatic = true;
    CHECK(first > 103 && world.raycast(q, hit) && hit.body == last);
    world.step(config.fixedTimeStep);
    CHECK(world.raycast(q, hit) && hit.body == last);
    CHECK(world.statistics().lastContactEventCount == 0);
    world.destroy_body(last);
    CHECK(world.raycast(q, hit) && hit.body == first);
    return true;
}

bool compounds() {
    auto config = settings();
    config.collectContactPoints = false;
    SimplePhysicsWorld world(config);
    BodyDesc a;
    a.dynamic = false;
    a.rotation = FromAxisAngle({0, 0, 1}, Pi / 2);
    a.filter.layer = 3;
    auto decoy = ShapeDesc::sphere(10);
    decoy.simulationEnabled = decoy.queryEnabled = false;
    auto first = ShapeDesc::sphere(.5f);
    first.localPosition = {2, 0, 0};
    first.filter = {2, 1};
    auto second = first;
    second.localPosition = {-2, 0, 0};
    a.shapes = {decoy, first, second};
    world.create_body(a);
    BodyDesc b;
    b.kinematic = true;
    b.filter.mask = 2;
    b.shapes = a.shapes;
    b.shapes[1].localPosition = {0, -2, 0};
    b.shapes[2].localPosition = {0, 2, 0};
    b.shapes[1].filter = b.shapes[2].filter = {1, 2};
    const auto id = world.create_body(b);
    unsigned calls = 0;
    world.set_contact_listener([&](const ContactEvent &) { ++calls; });
    world.step(config.fixedTimeStep * 2);
    std::vector<ContactEvent> events;
    world.drain_contact_events(events);
    CHECK(calls == 4 && events.size() == 4);
    CHECK(events[0].shapeA == 1 && events[0].shapeB == 2 && events[0].phase == ContactPhase::Begin);
    CHECK(events[1].shapeA == 2 && events[1].shapeB == 1);
    CHECK(events[2].phase == ContactPhase::Persist && events[3].phase == ContactPhase::Persist);
    CHECK(LengthSquared(events[0].normal) == 0 && events[0].separation == 0);
    CHECK(world.set_kinematic_target(id, {0, 4, 0}, {}));
    world.step(config.fixedTimeStep);
    world.drain_contact_events(events);
    CHECK(events.size() == 3 && events[0].phase == ContactPhase::Begin);
    CHECK(events[1].shapeA == 1 && events[1].phase == ContactPhase::End);
    CHECK(events[2].shapeA == 2 && events[2].phase == ContactPhase::End);
    RaycastQuery q;
    q.origin = {0, 2, -4};
    q.layerMask = 2;
    RaycastHit hit;
    CHECK(world.raycast(q, hit) && hit.body == 1 && hit.shape == 1);
    q.layerMask = 1;
    CHECK(world.raycast(q, hit) && hit.body == id && hit.shape == 1);
    q.layerMask = 4;
    CHECK(!world.raycast(q, hit));
    return true;
}

bool primitives() {
    auto config = settings();
    auto test = [&](ShapeDesc fixed, ShapeDesc free, Vec3 start, Vec3 goal, bool touching = true) {
        // Exercise both orderings in the dispatch and normal convention.
        for (bool flip : {false, true}) {
            SimplePhysicsWorld world(config);
            BodyDesc a, b;
            a.dynamic = false;
            a.shapes = {fixed};
            b.position = start;
            b.shapes = {free};
            CHECK(world.create_body(flip ? b : a) && world.create_body(flip ? a : b));
            world.step(config.fixedTimeStep);
            std::vector<ContactEvent> events;
            world.drain_contact_events(events);
            CHECK(events.size() == std::size_t(touching));
            BodyState state;
            CHECK(world.get_body_state(flip ? 1 : 2, state) && near(state.position, goal));
            if (touching) {
                CHECK(std::abs(Length(events[0].normal) - 1) < 1.e-5f);
                CHECK(near(events[0].normal * (flip ? 1.f : -1.f) * events[0].separation,
                           goal - start));
            }
        }
        return true;
    };
    auto box = ShapeDesc::box({1, 1, 1});
    auto sphere = ShapeDesc::sphere(.5f);
    auto cap = ShapeDesc::capsule(.5f, 1);
    CHECK(test(sphere, sphere, {.75f, 0, 0}, {1, 0, 0}));
    CHECK(test(sphere, cap, {0, 1.6f, 0}, {0, 2, 0}));
    CHECK(test(cap, cap, {.8f, .5f, 0}, {1, .5f, 0}));
    CHECK(test(box, cap, {1.2f, 0, 0}, {1.5f, 0, 0}));
    CHECK(test(box, cap, {.2f, 0, 0}, {1.5f, 0, 0}));
    CHECK(test(box, sphere, {1.4f, 1.4f, 0}, {1.4f, 1.4f, 0}, false));
    CHECK(test(box, sphere, {.9f, 0, 0}, {1.5f, 0, 0}));
    cap.localRotation = FromAxisAngle({0, 0, 1}, .5f * Pi);
    CHECK(test(box, cap, {2.25f, 0, 0}, {2.5f, 0, 0}));
    auto bar = ShapeDesc::box({2, .1f, .1f});
    bar.localRotation = FromAxisAngle({0, 0, 1}, Pi / 4);
    const auto n = Rotate(bar.localRotation, {0, 1, 0});
    CHECK(test(bar, bar, n * .3f, n * .3f, false));
    CHECK(test(bar, bar, n * .125f, n * .2f));
    CHECK(test(bar, sphere, n * .4f, n * .6f));
    ShapeDesc plane;
    plane.type = ShapeType::Plane;
    plane.localPosition = {0, -5, 0};
    CHECK(test(plane, cap, {0, -4.75f, 0}, {0, -4.5f, 0}));
    CHECK(test(plane, box, {0, -5.25f, 0}, {0, -4, 0}));
    plane.planeNormal = {2, 0, 0};
    CHECK(test(plane, sphere, {.25f, 0, 0}, {.5f, 0, 0}));
    return true;
}

bool capsule_queries() {
    SimplePhysicsWorld world(settings());
    BodyDesc b;
    b.dynamic = false;
    b.shapes = {ShapeDesc::capsule(1, 2)};
    const auto id = world.create_body(b);
    RaycastQuery q;
    q.origin = {.9f, 2.9f, -5};
    RaycastHit hit;
    CHECK(!world.raycast(q, hit)); // Inside the enclosing box, outside the cap.
    q.origin = {.6f, 2, -5};
    CHECK(world.raycast(q, hit) && std::abs(hit.distance - 4.2f) < 1.e-5f);
    CHECK(near(hit.normal, {.6f, 0, -.8f}));
    q.origin = {0, 6, 0};
    q.direction = {0, -2, 0};
    q.maxDistance = 3;
    CHECK(world.raycast(q, hit) && hit.distance == 3 && near(hit.normal, {0, 1, 0}));
    q.origin = {};
    CHECK(world.raycast(q, hit) && hit.distance == 0 && near(hit.normal, {0, 1, 0}));
    world.step(1.f / 60);
    CHECK(world.set_body_transform(id, {2, 0, 0}, FromAxisAngle({0, 0, 1}, Pi / 2)));
    q.origin = {4, 0, -4};
    q.direction = {0, 0, 1};
    q.maxDistance = 4;
    CHECK(world.raycast(q, hit) && std::abs(hit.distance - 3) < 1.e-5f);
    q.direction.x = std::numeric_limits<float>::infinity();
    CHECK(!world.raycast(q, hit));
    return true;
}

bool mesh_and_capacity() {
    auto config = settings();
    config.contactEventCapacity = 0;
    SimplePhysicsWorld world(config);
    BodyDesc fixed;
    fixed.dynamic = false;
    ShapeDesc mesh;
    mesh.type = ShapeType::TriangleMesh;
    mesh.vertices = {{2, -1, -1}, {4, 1, -1}, {4, -1, 1}};
    mesh.indices = {0, 1, 3};
    mesh.localPosition = {1, 0, 0};
    mesh.localRotation = FromAxisAngle({0, 0, 1}, Pi / 2);
    fixed.shapes = {mesh};
    CHECK(!world.create_body(fixed));
    fixed.shapes[0].indices.back() = 2;
    const auto id = world.create_body(fixed);
    fixed.shapes.clear();
    CHECK(id && world.create_body(fixed));
    BodyDesc ball;
    ball.position = {.75f, 0, 0};
    ball.shapes = {ShapeDesc::sphere(.5f)};
    const auto dynamic = world.create_body(ball);
    bool notified = false;
    world.set_contact_listener([&](const ContactEvent &) { notified = true; });
    world.step(config.fixedTimeStep);
    BodyState state;
    CHECK(world.get_body_state(dynamic, state) && near(state.position, {1, 0, 0}));
    CHECK(!notified && world.statistics().lastContactEventCount == 0);
    RaycastQuery query;
    query.origin = {1, 3, -5};
    RaycastHit hit;
    CHECK(world.raycast(query, hit) && hit.body == id && std::abs(hit.distance - 4) < 1.e-5f);
    return true;
}

bool precision_and_sleep() {
    auto config = settings();
    BodyDesc a;
    a.dynamic = false;
    a.shapes = {ShapeDesc::capsule(.2f, 3)};
    SimplePhysicsWorld crossing(config);
    crossing.create_body(a);
    BodyDesc b = a;
    b.dynamic = true;
    b.rotation = FromAxisAngle({0, 0, 1}, -.24f * Pi);
    b.position = {.8f, .8f, 0};
    const auto moving = crossing.create_body(b);
    crossing.step(config.fixedTimeStep);
    BodyState state;
    CHECK(crossing.get_body_state(moving, state) &&
          std::abs(std::abs(state.position.z) - .4f) < 1.e-5f);
    SimplePhysicsWorld rays(config);
    a.position.z = 1000;
    a.shapes.clear();
    const auto box = rays.create_body(a);
    RaycastQuery ray;
    ray.origin = {.5003f, 0, 0};
    ray.direction = {-5.e-7f, 0, 1};
    ray.maxDistance = 2000;
    RaycastHit hit;
    CHECK(rays.raycast(ray, hit) && hit.distance == 999.5f);
    CHECK(!rays.set_body_transform(box, {std::numeric_limits<float>::max(), 0, 0}, {}));
    CHECK(rays.raycast(ray, hit) && hit.distance == 999.5f);
    rays.destroy_body(box);
    a.shapes = {ShapeDesc::sphere(.00002f)};
    rays.create_body(a);
    ray.origin = {};
    ray.direction = {0, 0, 1};
    CHECK(rays.raycast(ray, hit) && near(hit.normal, {0, 0, -1}));
    a.shapes = {ShapeDesc::sphere(.3f)};
    a.position.z = 10;
    rays.create_body(a);
    const auto last = rays.create_body(a);
    rays.step(config.fixedTimeStep);
    CHECK(rays.raycast(ray, hit) && hit.body == last);
    ray.maxDistance = hit.distance;
    CHECK(rays.raycast(ray, hit) && hit.body == last);

    config.gravity = {0, -10, 0};
    config.maxSubSteps = 60;
    SimplePhysicsWorld sleep(config);
    b = {};
    b.startAwake = false;
    const auto id = sleep.create_body(b);
    sleep.step(2.f);
    CHECK(sleep.statistics().simulationSteps == 60);
    CHECK(sleep.get_body_state(id, state) && !state.awake && state.position.y == 0);
    CHECK(sleep.add_force(id, {0, 1, 0}));
    sleep.step(config.fixedTimeStep);
    CHECK(sleep.get_body_state(id, state) && state.awake && state.position.y < 0);
    return true;
}

bool integration() {
    auto config = settings();
    config.fixedTimeStep = 1.e-8f;
    SimplePhysicsWorld small(config);
    small.step(.5f * config.fixedTimeStep);
    CHECK(small.statistics().simulationSteps == 0);
    small.step(.5f * config.fixedTimeStep);
    CHECK(small.statistics().simulationSteps == 1 && small.statistics().accumulatorSeconds == 0);
    small.step(std::numeric_limits<float>::quiet_NaN());
    CHECK(!small.last_error().empty() && small.statistics().simulationSteps == 1);
    config.fixedTimeStep = .01f;
    config.defaultMaterial.restitution = 0;
    config.contactEventCapacity = 1;
    SimplePhysicsWorld world(config);
    BodyDesc b;
    b.halfExtents.x = -1;
    CHECK(!world.create_body(b));
    b.halfExtents.x = .5f;
    b.enabled = false;
    const auto disabled = world.create_body(b);
    CHECK(!world.add_force(disabled, {1, 0, 0}) && !world.set_linear_velocity(disabled, {1, 0, 0}));
    b.enabled = true;
    b.dynamic = false;
    b.position = {0, -.5f, 0};
    world.create_body(b);
    b.dynamic = true;
    b.position = {0, .5f, 0};
    b.velocity = {3, -4, 0};
    b.angularVelocity = {0, 0, 20};
    b.maxLinearVelocity = 2.5f;
    b.maxAngularVelocity = 1;
    b.linearDamping = b.angularDamping = 0;
    const auto id = world.create_body(b);
    CHECK(world.statistics().activeDynamicBodyCount == 1);
    world.step(config.fixedTimeStep);
    BodyState state;
    CHECK(world.get_body_state(id, state));
    // Contact friction can now spin the box. The capped incoming velocity
    // plus the reported net impulse must equal the final unit-mass velocity.
    std::vector<ContactEvent> events;
    world.drain_contact_events(events);
    CHECK(events.size() == 1 && events[0].bodyB == id);
    CHECK(near(state.linearVelocity, Vec3{1.5f, -2, 0} + events[0].impulse));
    CHECK(state.linearVelocity.x > 0 && state.linearVelocity.x < 1.f &&
          std::abs(state.linearVelocity.y) < .1f && Length(state.angularVelocity) < 1.f);
    CHECK(near(state.angularMomentum, state.angularVelocity * (1.f / 6)));
    CHECK(state.position.x < .016f && state.position.y >= .5f);
    CHECK(world.statistics().lastContactEventCount == 1);
    world.destroy_body(id);
    CHECK(world.statistics().activeDynamicBodyCount == 0);
    return true;
}
} // namespace

int main() {
    if (!reference_scene() || !chain_and_lifecycle() || !compounds() || !primitives() ||
        !capsule_queries() || !mesh_and_capacity() || !precision_and_sleep() || !integration())
        return 1;
    std::cout << "Simple physics reference and regression tests passed\n";
    return 0;
}
