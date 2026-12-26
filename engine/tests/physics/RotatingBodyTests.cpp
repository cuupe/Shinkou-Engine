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

PhysicsWorldConfig settings() {
    PhysicsWorldConfig c;
    c.backend = PhysicsBackend::Simple;
    c.simpleGroundPlane = false;
    c.gravity = {};
    c.workerThreads = 1;
    c.enableContactEvents = true;
    return c;
}

BodyDesc rotor(float angle) {
    BodyDesc d;
    d.angularVelocity.z = angle / dt;
    d.angularDamping = d.linearDamping = 0;
    d.shapes = {ShapeDesc::box({1, .015f, .02f})};
    d.shapes[0].material = {0, 0, .3f};
    d.continuousCollision = true;
    return d;
}
BodyDesc pin(Vec3 p) {
    BodyDesc d;
    d.position = p;
    d.dynamic = false;
    d.shapes = {ShapeDesc::sphere(.03f)};
    d.shapes[0].material = {0, 0, .3f};
    return d;
}

bool first_contact() {
    // The center has no translation. Both endpoint poses miss the pin,
    // including a complete revolution and a sweep in the opposite direction.
    for (float angle : {.5f * Pi, -Pi, TwoPi, -2 * TwoPi}) {
        for (int mode = 0; mode < 8; ++mode) {
            auto c = settings();
            c.maxCcdPasses = mode == 1 ? 0 : 1;
            c.enableContactEvents = mode != 5;
            c.collectContactPoints = mode != 6;
            SimplePhysicsWorld w(c);
            auto blade = rotor(angle);
            blade.continuousCollision = mode != 2;
            const float sign = std::copysign(1.f, angle);
            const float r = mode == 3 ? 1.06f : .8f;
            auto obstacle = pin({r * std::cos(.7f), sign * r * std::sin(.7f), 0});
            if (mode == 4)
                obstacle.filter.mask = 2;
            if (mode == 7)
                blade.shapes[0].queryEnabled = false;
            BodyId a, b;
            if (angle > 0) {
                a = w.create_body(blade);
                b = w.create_body(obstacle);
            } else {
                b = w.create_body(obstacle);
                a = w.create_body(blade);
            }
            CHECK(a && b);
            w.step(dt);
            const auto stats = w.statistics();
            BodyState s;
            CHECK(w.get_body_state(a, s));
            std::vector<ContactEvent> events;
            w.drain_contact_events(events);
            if (mode >= 1 && mode <= 4) {
                CHECK(!stats.lastCcdHits && !stats.lastAngularCcdHits && events.empty());
                CHECK(Length(s.linearVelocity) == 0);
                continue;
            }
            CHECK(stats.lastAngularCcdTests == 1 && stats.lastAngularCcdHits == 1);
            CHECK(stats.lastCcdHits == 1 && stats.lastCcdClamps == 1);
            const float exact = sign * (.7f - std::asin(.045f / r));
            CHECK(std::abs(2 * std::atan2(s.rotation.z, s.rotation.w) - exact) < 5.e-6f);
            CHECK(Length(s.linearVelocity) > 1 &&
                  std::abs(s.angularVelocity.z) < std::abs(blade.angularVelocity.z));
            if (!c.enableContactEvents) {
                CHECK(events.empty());
                continue;
            }
            CHECK(events.size() == 1 && events[0].phase == ContactPhase::Begin);
            const auto &e = events[0];
            if (c.collectContactPoints) {
                CHECK(std::abs(Length(e.point - obstacle.position) - .03f) < 2.e-6f);
                CHECK(Length(e.impulse * (a < b ? -1.f : 1.f) - s.linearVelocity) < 1.e-4f);
            } else
                CHECK(Length(e.impulse) == 0 && Length(e.point) == 0);
        }
    }
    return true;
}

bool moving_pair() {
    // The moving pin owns CCD. The unflagged rotating actor still needs
    // an angular envelope and the correct center of mass at the impact.
    for (bool capsule : {false, true}) {
        auto c = settings();
        SimplePhysicsWorld w(c);
        auto d = rotor(Pi / 2);
        d.continuousCollision = false;
        d.mass = 2;
        d.position = {-2, 0, 0};
        d.velocity = {2, 1, 0};
        if (capsule) {
            d.shapes = {ShapeDesc::capsule(.025f, 1)};
            d.shapes[0].localRotation = FromAxisAngle({0, 0, 1}, Pi * .5f);
            d.shapes[0].localPosition.x = 2;
        } else {
            d.shapes = {ShapeDesc::sphere(.025f), ShapeDesc::sphere(.025f)};
            d.shapes[0].localPosition.x = 1;
            d.shapes[1].localPosition.x = 3;
        }
        auto target = pin({.6f, .8f, 0});
        target.dynamic = true;
        target.continuousCollision = true;
        target.velocity = d.velocity;
        target.linearDamping = target.angularDamping = 0;
        const auto a = w.create_body(d), b = w.create_body(target);
        BodyState x, y;
        CHECK(w.get_body_state(a, x) && w.get_body_state(b, y));
        const auto momentum = [&] {
            return Cross(x.centerOfMass, x.linearVelocity * d.mass) + x.angularMomentum +
                   Cross(y.centerOfMass, y.linearVelocity) + y.angularMomentum;
        };
        const auto before = momentum();
        w.step(dt);
        CHECK(w.get_body_state(a, x) && w.get_body_state(b, y));
        CHECK(w.statistics().lastAngularCcdHits == 1 && !w.statistics().lastCcdClamps);
        CHECK(Length(x.linearVelocity * 2 + y.linearVelocity - d.velocity * 3) < 2.e-4f);
        CHECK(Length(momentum() - before) < .001f);
        CHECK(Length(y.linearVelocity - d.velocity) > 1 &&
              Length(x.centerOfMass - d.velocity * dt) > .01f);
        CHECK(Length(x.position + Rotate(x.rotation, {2, 0, 0}) - x.centerOfMass) < 1.e-5f);
        std::vector<ContactEvent> events;
        w.drain_contact_events(events);
        CHECK(events.size() == 1 && events[0].shapeA == (capsule ? 0u : 1u));
    }
    return true;
}

bool implicit_floor() {
    for (float turn : {0.f, Pi, -TwoPi}) {
        auto c = settings();
        SimplePhysicsWorld explicitFloor(c);
        c.simpleGroundPlane = true;
        SimplePhysicsWorld implicitFloor(c);
        auto d = rotor(turn);
        d.position.y = .7f;
        if (!turn)
            d.velocity.y = -120;
        BodyDesc plane;
        plane.dynamic = false;
        plane.shapes.resize(1);
        plane.shapes[0].type = ShapeType::Plane;
        plane.shapes[0].material = d.shapes[0].material;
        CHECK(explicitFloor.create_body(plane));
        const auto a = explicitFloor.create_body(d), b = implicitFloor.create_body(d);
        explicitFloor.step(dt);
        implicitFloor.step(dt);
        const auto stats = implicitFloor.statistics();
        CHECK(stats.lastCcdHits && stats.lastCcdHits == explicitFloor.statistics().lastCcdHits);
        CHECK(bool(stats.lastAngularCcdHits) == (turn != 0) && !stats.lastAngularCcdUnresolved);
        CHECK(!stats.lastContactEventCount && explicitFloor.statistics().lastContactEventCount);
        BodyState x, y;
        CHECK(explicitFloor.get_body_state(a, x) && implicitFloor.get_body_state(b, y));
        CHECK(Length(x.position - y.position) < 1.e-5f && y.linearVelocity.y > 0);
        CHECK(Length(x.angularVelocity - y.angularVelocity) < 1.e-4f);
        CHECK(Length(x.linearVelocity - y.linearVelocity) < 1.e-4f);
    }
    return true;
}

bool precession_hit() {
    auto d = rotor(0);
    d.angularVelocity = {5, 45, 85};
    d.continuousCollision = false;
    // Use an independent half step of the ordinary free-top integrator to
    // place the pin inside the swept volume and clear of both endpoint poses.
    auto c = settings();
    c.fixedTimeStep = dt / 2;
    SimplePhysicsWorld reference(c);
    const auto id = reference.create_body(d);
    reference.step(dt / 2);
    BodyState mid;
    CHECK(reference.get_body_state(id, mid));
    auto target = pin(Rotate(mid.rotation, {.8f, 0, 0}));
    c.fixedTimeStep = dt;
    c.maxCcdPasses = 1;
    for (bool enabled : {false, true}) {
        SimplePhysicsWorld w(c);
        d.continuousCollision = enabled;
        const auto blade = w.create_body(d);
        CHECK(w.create_body(target));
        w.step(dt);
        BodyState s;
        CHECK(w.get_body_state(blade, s));
        std::vector<ContactEvent> events;
        w.drain_contact_events(events);
        if (!enabled) {
            CHECK(events.empty() && Length(s.linearVelocity) == 0);
            continue;
        }
        CHECK(w.statistics().lastAngularCcdHits == 1 && events.size() == 1);
        CHECK(std::abs(Length(events[0].point - target.position) - .03f) < 2.e-5f);
        CHECK(Length(s.linearVelocity) > 1 &&
              Length(Rotate(s.rotation, {.8f, 0, 0}) - target.position) < .08f);
    }
    return true;
}

bool free_trajectory() {
    auto c = settings();
    SimplePhysicsWorld a(c), b(c);
    auto d = rotor(0);
    d.angularVelocity = {13, 45, -29};
    d.angularDamping = .1f;
    d.velocity = {1, -.2f, .1f};
    d.shapes[0].halfExtents = {1, .3f, .2f};
    d.shapes[0].localPosition = {.3f, 1, 0};
    const auto i = a.create_body(d);
    d.continuousCollision = false;
    const auto j = b.create_body(d);
    for (auto world : {&a, &b})
        CHECK(world->create_body(pin({100, 0, 0})));
    for (int n = 0; n < 180; ++n) {
        if (!(n % 7)) {
            CHECK(a.add_torque(i, {1, 3, 2}));
            CHECK(b.add_torque(j, {1, 3, 2}));
        }
        a.step(dt);
        b.step(dt);
        BodyState x, y;
        CHECK(a.get_body_state(i, x) && b.get_body_state(j, y));
        CHECK(!a.statistics().lastCcdHits && LengthSquared(x.rotation - y.rotation) == 0);
        CHECK(LengthSquared(x.angularMomentum - y.angularMomentum) == 0);
        CHECK(LengthSquared(x.angularVelocity - y.angularVelocity) == 0);
        CHECK(Length(x.centerOfMass - y.centerOfMass) < 1.e-5f);
    }
    return true;
}
} // namespace

int main() {
    return first_contact() && moving_pair() && implicit_floor() && precession_hit() &&
                   free_trajectory()
               ? 0
               : 1;
}
