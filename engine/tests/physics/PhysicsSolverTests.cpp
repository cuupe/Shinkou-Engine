#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <vector>

namespace {
using namespace shinkou::math;
using namespace shinkou::physics;
constexpr float dt = 1.f / 60;
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << __func__ << " line " << __LINE__ << " failed: " #expr "\n";               \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

PhysicsWorldConfig config() {
    PhysicsWorldConfig cfg;
    cfg.simpleGroundPlane = false;
    cfg.gravity = {};
    cfg.enableContactEvents = true;
    cfg.collectContactPoints = true;
    cfg.workerThreads = 1;
    return cfg;
}

BodyDesc wall(float x) {
    BodyDesc d;
    d.dynamic = false;
    d.position.x = x;
    d.shapes = {ShapeDesc::box({.01f, 10, 10})};
    d.shapes.front().material.restitution = 1;
    return d;
}

BodyDesc shot() {
    BodyDesc d;
    d.position.x = -4;
    d.velocity.x = 480;
    d.linearDamping = 0;
    d.shapes = {ShapeDesc::sphere(.05f)};
    d.shapes.front().material.restitution = 0;
    d.continuousCollision = true;
    return d;
}

bool thin_wall() {
    for (int mode = 0; mode < 8; ++mode) {
        auto cfg = config();
        if (mode == 1)
            cfg.maxCcdPasses = 0;
        if (mode == 6)
            cfg.collectContactPoints = false;
        if (mode == 7)
            cfg.enableContactEvents = false;
        SimplePhysicsWorld w(cfg);
        auto projectile = shot(), obstacle = wall(0);
        if (mode == 2)
            projectile.continuousCollision = false;
        if (mode == 3)
            obstacle.filter.mask = 2;
        if (mode == 4)
            obstacle.shapes.front().simulationEnabled = false;
        if (mode == 5) {
            projectile.shapes = {ShapeDesc::capsule(.05f, .4f)};
            projectile.shapes.front().material.restitution = 0;
            projectile.shapes.insert(projectile.shapes.begin(), ShapeDesc::box({.05f, .05f, .05f}));
            projectile.shapes[0].simulationEnabled = false;
        }
        BodyId a, b;
        if (mode % 2) {
            b = w.create_body(obstacle);
            a = w.create_body(projectile);
        } else {
            a = w.create_body(projectile);
            b = w.create_body(obstacle);
        }
        CHECK(a && b);
        w.step(dt);
        BodyState s;
        CHECK(w.get_body_state(a, s));
        std::vector<ContactEvent> events;
        w.drain_contact_events(events);
        if (mode >= 1 && mode <= 4) {
            CHECK(s.position.x > 3.9f && events.empty() && !w.statistics().lastCcdHits);
            continue;
        }
        CHECK(std::abs(s.position.x + .06f) < 2.e-5f && std::abs(s.linearVelocity.x) < 1.e-4f);
        CHECK(w.statistics().lastCcdHits == 1 && !w.statistics().lastCcdClamps);
        if (mode == 7) {
            CHECK(events.empty());
            continue;
        }
        CHECK(events.size() == 1 && events[0].phase == ContactPhase::Begin);
        CHECK(events[0].bodyA == 1 && events[0].bodyB == 2 && events[0].shapeB == (mode == 5));
        if (mode == 6)
            CHECK(LengthSquared(events[0].impulse) == 0 && LengthSquared(events[0].normal) == 0);
        else
            CHECK(std::abs(std::abs(events[0].impulse.x) - 480) < 1.e-3f);
        w.step(dt);
        w.drain_contact_events(events);
        CHECK(events.size() == 1 && events[0].phase == ContactPhase::Persist);
        CHECK(w.set_linear_velocity(a, {-10, 0, 0}));
        w.step(dt);
        w.drain_contact_events(events);
        CHECK(events.size() == 1 && events[0].phase == ContactPhase::End);
    }
    return true;
}

bool trajectories() {
    auto cfg = config();
    SimplePhysicsWorld w(cfg);
    auto x = shot(), y = shot();
    x.shapes.front().material.restitution = y.shapes.front().material.restitution = 1;
    y.velocity.x = -480;
    y.position.x = 4;
    y.continuousCollision = false;
    auto a = w.create_body(x), b = w.create_body(y);
    // The unmarked target now moves toward the wall after a momentum transfer.
    w.create_body(wall(4.14f));
    w.step(dt);
    BodyState sa, sb;
    CHECK(w.get_body_state(a, sa) && w.get_body_state(b, sb));
    CHECK(sa.position.x < -4 && sb.position.x > 4 && sb.linearVelocity.x < 0 &&
          w.statistics().lastCcdHits == 2);
    w.destroy_body(3);
    CHECK(w.set_body_transform(a, {-4, 0, 0}, {}) && w.set_body_transform(b, {4, 0, 0}, {}));
    CHECK(w.set_linear_velocity(a, x.velocity) && w.set_linear_velocity(b, y.velocity));
    w.step(dt);
    CHECK(w.get_body_state(a, sa) && w.get_body_state(b, sb));
    CHECK(std::abs(sa.position.x + 4.1f) < 1.e-4f && std::abs(sb.position.x - 4.1f) < 1.e-4f);
    CHECK(sa.linearVelocity.x == -480 && sb.linearVelocity.x == 480);
    CHECK(w.statistics().lastCcdHits == 1);
    // Two walls on a single compound actor must both be visible after a bounce.
    {
        auto compound = wall(0);
        compound.shapes.push_back(compound.shapes.front());
        compound.shapes[0].localPosition.x = 1;
        compound.shapes[1].localPosition.x = -1;
        cfg.maxCcdPasses = 8;
        SimplePhysicsWorld chamber(cfg);
        chamber.create_body(compound);
        x.position = {};
        const auto id = chamber.create_body(x);
        chamber.step(dt);
        CHECK(chamber.get_body_state(id, sa) && std::abs(sa.position.x - .48f) < 1.e-4f);
        CHECK(chamber.statistics().lastCcdHits == 4);
        std::vector<ContactEvent> events;
        chamber.drain_contact_events(events);
        CHECK(events.size() == 2 && events[0].shapeA == 0 && events[1].shapeA == 1);
    }
    // Many independent bullets bounce off the same two walls. Each receives
    // a separate impact budget, and contact phases survive a within-step bounce.
    for (unsigned budget : {1u, 8u}) {
        cfg.maxCcdPasses = budget;
        SimplePhysicsWorld scene(cfg);
        scene.create_body(wall(-1));
        scene.create_body(wall(1));
        for (int i = 0; i < 64; ++i) {
            x.position = {0, float(i - 32) * .25f, 0};
            CHECK(scene.create_body(x));
        }
        y.position = {0, 20, 0};
        CHECK(scene.create_body(y));
        scene.step(dt);
        CHECK(scene.statistics().lastCcdHits == 64u * (budget == 1 ? 1 : 4));
        CHECK(scene.statistics().lastCcdClamps == (budget == 1 ? 64u : 0u));
        for (int i = 0; i < 64; ++i) {
            CHECK(scene.get_body_state(i + 3, sa));
            CHECK(std::abs(sa.position.x - (budget == 1 ? .94f : .48f)) < 1.e-4f);
        }
        CHECK(scene.get_body_state(67, sb) && std::abs(sb.position.x + 8) < 1.e-4f);
        std::vector<ContactEvent> events;
        scene.drain_contact_events(events);
        CHECK(events.size() == (budget == 1 ? 64u : 128u));
        for (auto &e : events)
            CHECK(e.phase == ContactPhase::Begin);
    }
    return true;
}

bool glancing_impacts() {
    for (int i = 1; i < 1400; ++i) {
        auto cfg = config();
        SimplePhysicsWorld w(cfg);
        auto obstacle = wall(0);
        obstacle.rotation = FromAxisAngle({0, 0, 1}, float(i) * .001f);
        auto ball = shot();
        obstacle.shapes[0].material = ball.shapes[0].material = {0, 0, 0};
        w.create_body(obstacle);
        auto id = w.create_body(ball);
        w.step(dt);
        BodyState state;
        CHECK(w.get_body_state(id, state));
        CHECK(w.statistics().lastCcdHits == 1 && !w.statistics().lastCcdClamps);
        const auto tangent = Rotate(obstacle.rotation, {0, 1, 0});
        const auto normal = Rotate(obstacle.rotation, {1, 0, 0});
        CHECK(std::abs(Dot(state.position - Vec3{4, 0, 0}, tangent)) < 1.e-5f);
        CHECK(std::abs(Dot(state.position, normal) + .06f) < 1.e-5f);
    }
    return true;
}

BodyDesc floor_desc() {
    BodyDesc d;
    d.dynamic = false;
    d.position.y = -.5f;
    d.halfExtents = {200, .5f, 200};
    return d;
}

bool towers() {
    for (int mode = 0; mode < 7; ++mode) {
        auto cfg = config();
        cfg.gravity = {0, -9.81f, 0};
        cfg.simpleGroundPlane = mode == 2;
        if (mode == 3)
            cfg.velocityIterations = cfg.positionIterations = 1;
        constexpr unsigned count = 16;
        SimplePhysicsWorld w(cfg);
        BodyId ids[count], base = 0;
        if (!mode || mode == 3 || mode == 4 || mode == 6)
            base = w.create_body(floor_desc());
        if (mode == 5) {
            auto floor = floor_desc();
            floor.halfExtents.x = 1;
            floor.position.x = -1;
            w.create_body(floor);
            floor.position.x = 1;
            w.create_body(floor);
        }
        for (unsigned i = 0; i < count; ++i) {
            const auto k = mode == 1 ? count - 1 - i : i;
            BodyDesc d;
            d.position.y = k + .5f;
            if (mode == 6)
                d.position.y += 3;
            d.mass = mode == 1 ? 1.f + float(k % 3) : 1.f;
            ids[k] = w.create_body(d);
            if (mode == 4) {
                d.position.x = 1;
                w.create_body(d);
            }
        }
        if (mode == 1)
            base = w.create_body(floor_desc());
        float height = 0, speed = 0;
        BodyState s;
        for (unsigned step = 0; step < 1200; ++step) {
            w.step(dt);
            if (step < 900)
                continue;
            for (unsigned i = 0; i < count; ++i) {
                CHECK(w.get_body_state(ids[i], s) && std::isfinite(s.position.y) &&
                      std::isfinite(s.linearVelocity.y));
                height = std::max(height, std::abs(s.position.y - i - .5f));
                speed = std::max(speed, Length(s.linearVelocity));
            }
        }
        std::cout << "tower mode=" << mode << " height_error=" << height << " max_speed=" << speed
                  << '\n';
        if (mode == 3)
            continue;
        CHECK(height < .001f && speed < .005f);
        if (base) {
            w.destroy_body(base);
            for (int i = 0; i < 20; ++i)
                w.step(dt);
            CHECK(w.get_body_state(ids[0], s) && s.position.y < 0);
        }
    }
    return true;
}

bool same(Vec3 a, Vec3 b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

bool reset_momentum(unsigned count, bool reset) {
    // Explicit gameplay velocity writes invalidate previous contact impulses.
    SimplePhysicsWorld w(config());
    BodyDesc d;
    d.dynamic = false;
    d.position.x = -.5f;
    d.shapes = {ShapeDesc::box({.5f, 10, 10})};
    d.shapes.front().material = {0, 0, 0};
    w.create_body(d);
    d.dynamic = true;
    d.shapes = {ShapeDesc::sphere(.5f)};
    d.shapes.front().material = {0, 0, 0};
    d.velocity.x = -12;
    d.linearDamping = 0;
    for (unsigned i = 0; i < count; ++i) {
        d.position.x = .5f + i;
        CHECK(w.create_body(d) == 2 + i);
    }
    float previous = 72.f * count;
    for (unsigned step = 0; step < 60; ++step) {
        if (reset && step == 1) {
            for (unsigned i = 2; i < count + 2; ++i)
                CHECK(w.set_linear_velocity(i, {}));
            previous = 0;
        }
        w.step(dt);
        float energy = 0;
        for (unsigned i = 2; i < count + 2; ++i) {
            BodyState s;
            CHECK(w.get_body_state(i, s));
            energy += .5f * LengthSquared(s.linearVelocity);
        }
        CHECK(energy <= previous * (1 + 1.e-5f));
        previous = energy;
    }
    return true;
}

bool scheduling() {
    for (unsigned count : {15u, 30u, 60u, 120u}) {
        auto cfg = config();
        cfg.maxSubSteps = count;
        SimplePhysicsWorld w(cfg);
        w.step(cfg.fixedTimeStep * count);
        CHECK(w.statistics().simulationSteps == count);
        CHECK(w.statistics().accumulatorSeconds == 0);
    }
    SimplePhysicsWorld w(config());
    w.create_body(wall(0));
    auto ball = shot();
    w.create_body(ball);
    ball.position.y = 2;
    w.create_body(ball);
    int callbacks = 0;
    w.set_contact_listener([&](const ContactEvent &) {
        ++callbacks;
        w.set_contact_listener({});
    });
    w.step(dt);
    CHECK(callbacks == 1 && w.statistics().lastContactEventCount == 2);
    return true;
}

bool parallel_islands() {
    auto cfg = config();
    cfg.gravity = {0, -9.81f, 0};
    SimplePhysicsWorld serial(cfg);
    cfg.workerThreads = 4;
    SimplePhysicsWorld parallel(cfg);
    constexpr int count = 67, levels = 7;
    for (auto w : {&serial, &parallel}) {
        CHECK(w->create_body(floor_desc()));
        for (int i = 0; i < levels; ++i)
            for (int k = 0; k < count; ++k) {
                BodyDesc d;
                d.position = {float(k) * 2, i + .5f, 0};
                d.mass = 1.f + float((k + i) % 4);
                CHECK(w->create_body(d));
            }
    }
    std::vector<BodyState> a, b;
    std::vector<ContactEvent> e, f;
    for (int frame = 0; frame < 200; ++frame) {
        if (frame == 3) {
            serial.add_force(6, {5, 0, 4});
            parallel.add_force(6, {5, 0, 4});
        }
        if (frame == 80)
            for (int i = 2; i <= 150; ++i) {
                serial.destroy_body(i);
                parallel.destroy_body(i);
            }
        serial.step(dt);
        parallel.step(dt);
        if (frame < 3) {
            CHECK(serial.statistics().lastIslandCount == count &&
                  parallel.statistics().lastIslandCount == count);
            CHECK(serial.statistics().lastIslandTasks == 1 &&
                  parallel.statistics().lastIslandTasks == 4);
        }
        serial.get_body_states(a);
        parallel.get_body_states(b);
        CHECK(a.size() == b.size());
        for (std::size_t i = 0; i < a.size(); ++i)
            CHECK(a[i].body == b[i].body && same(a[i].position, b[i].position) &&
                  same(a[i].linearVelocity, b[i].linearVelocity) && a[i].awake == b[i].awake);
        serial.drain_contact_events(e);
        parallel.drain_contact_events(f);
        CHECK(e.size() == f.size());
        for (std::size_t i = 0; i < e.size(); ++i)
            CHECK(e[i].bodyA == f[i].bodyA && e[i].bodyB == f[i].bodyB &&
                  e[i].phase == f[i].phase && same(e[i].point, f[i].point) &&
                  same(e[i].impulse, f[i].impulse));
    }
    return true;
}
} // namespace

int main() {
    return thin_wall() && trajectories() && glancing_impacts() && towers() &&
                   reset_momentum(4, true) && reset_momentum(4, false) &&
                   reset_momentum(16, false) && scheduling() && parallel_islands()
               ? 0
               : 1;
}
