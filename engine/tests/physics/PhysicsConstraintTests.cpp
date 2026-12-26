#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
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
    PhysicsWorldConfig c;
    c.backend = PhysicsBackend::Simple;
    c.simpleGroundPlane = false;
    c.enableContactEvents = true;
    c.gravity = {};
    c.workerThreads = 1;
    return c;
}

bool manifold_lifetime() {
    auto c = config();
    c.gravity = {0, -9.81f, 0};
    for (bool report : {false, true}) {
        c.enableContactEvents = report;
        SimplePhysicsWorld w(c);
        BodyDesc d;
        d.dynamic = false;
        d.position.y = -.5f;
        d.halfExtents = {10, .5f, 10};
        const auto base = w.create_body(d);
        d.dynamic = true;
        d.position.y = .5f;
        d.halfExtents = {.5f, .5f, .5f};
        d.linearDamping = 0;
        const auto id = w.create_body(d);
        std::vector<ContactEvent> events;
        for (unsigned frame = 0; frame < 180; ++frame) {
            w.step(dt);
            CHECK(w.statistics().lastManifoldPoints == 4);
            CHECK(w.statistics().lastCompactManifolds == 1);
            CHECK(w.statistics().lastReusedPoints == (frame ? 4u : 0u));
            w.drain_contact_events(events);
            CHECK(events.size() == std::size_t(report));
            if (report) {
                CHECK(events[0].bodyA == base && events[0].bodyB == id);
                CHECK(events[0].phase == (frame ? ContactPhase::Persist : ContactPhase::Begin));
                CHECK(std::abs(events[0].impulse.y - 9.81f * dt) < 1.e-5f);
            }
        }
        CHECK(w.set_body_transform(id, {.002f, .5f, 0}, {}));
        w.step(dt);
        CHECK(w.statistics().lastReusedPoints == 0);
        w.step(dt);
        CHECK(w.statistics().lastReusedPoints == 4);
        w.destroy_body(base);
        w.step(dt);
        CHECK(!w.statistics().lastManifoldPoints && !w.statistics().lastReusedPoints);
    }
    return true;
}

bool compact_transition() {
    auto c = config();
    c.gravity = {0, -9.81f, 0};
    SimplePhysicsWorld w(c);
    BodyDesc d;
    d.dynamic = false;
    d.position.y = -.5f;
    d.halfExtents = {3, .5f, 3};
    CHECK(w.create_body(d));
    d.dynamic = true;
    d.position.y = .5f;
    d.halfExtents = {.5f, .5f, .5f};
    const auto id = w.create_body(d);
    w.step(dt);
    w.step(dt);
    CHECK(w.statistics().lastCompactManifolds == 1);
    // A small twist leaves four matching witnesses, but requires individual
    // corner velocities and tangential impulses.
    CHECK(w.add_torque(id, {0, .5f, 0}));
    w.step(dt);
    CHECK(w.statistics().lastCompactManifolds == 0 && w.statistics().lastReusedPoints == 4);
    BodyState s;
    CHECK(w.get_body_state(id, s) && s.rotation.y > 0 && std::abs(s.angularVelocity.y) < .05f);
    CHECK(w.set_body_transform(id, d.position, {}));
    CHECK(w.set_linear_velocity(id, {}) && w.set_angular_velocity(id, {}));
    w.step(dt);
    CHECK(w.statistics().lastCompactManifolds == 1 && !w.statistics().lastReusedPoints);
    // Adding a slack joint forces the island off the support solver. Expand
    // the cached pressure distribution without dropping any warm starts.
    JointDesc j;
    j.type = JointType::Distance;
    j.bodyB = id;
    j.maxDistance = 10;
    CHECK(w.create_joint(j));
    w.step(dt);
    CHECK(w.statistics().lastCompactManifolds == 0 && w.statistics().lastReusedPoints == 4);
    CHECK(w.get_body_state(id, s) && Length(s.angularVelocity) < .001f);
    return true;
}

bool staggered_stack() {
    auto c = config();
    c.gravity = {0, -9.81f, 0};
    SimplePhysicsWorld w(c);
    BodyDesc d;
    d.dynamic = false;
    d.position.y = -.5f;
    d.halfExtents = {2, .5f, 2};
    const auto base = w.create_body(d);
    d.dynamic = true;
    d.halfExtents = {.5f, .5f, .5f};
    std::vector<BodyId> ids;
    for (int i = 0; i < 16; ++i) {
        d.position = {.01f * (i % 2), .5f + i, -.015f * (i % 3)};
        d.mass = 1.f + .5f * (i % 2);
        ids.push_back(w.create_body(d));
    }
    BodyState s;
    for (int frame = 0; frame < 600; ++frame) {
        w.step(dt);
        CHECK(w.statistics().lastManifoldPoints == 4 * ids.size());
        CHECK(w.statistics().lastCompactManifolds == ids.size());
        for (int i = 0; i < 16; ++i) {
            CHECK(w.get_body_state(ids[i], s));
            const Vec3 rest{.01f * (i % 2), .5f + i, -.015f * (i % 3)};
            CHECK(Length(s.position - rest) < .001f && Length(s.angularVelocity) < .001f);
        }
    }
    w.destroy_body(base);
    for (int frame = 0; frame < 30; ++frame)
        w.step(dt);
    for (auto id : ids)
        CHECK(w.get_body_state(id, s) && s.linearVelocity.y < -4.f);
    return true;
}

bool lifecycle() {
    SimplePhysicsWorld w(config());
    BodyDesc d;
    d.dynamic = false;
    const auto base = w.create_body(d);
    d.dynamic = true;
    auto id = w.create_body(d);
    JointDesc j;
    CHECK(!w.create_joint(j));
    j.bodyA = base;
    CHECK(!w.create_joint(j));
    j.bodyB = base;
    CHECK(!w.create_joint(j));
    j.bodyB = id;
    j.type = JointType::Hinge;
    j.enableLimit = true;
    j.upperLimit = -2;
    CHECK(!w.create_joint(j));
    j.upperLimit = 1;
    j.enableMotor = true;
    j.motorSpeed = std::numeric_limits<float>::quiet_NaN();
    CHECK(!w.create_joint(j));
    j = {};
    j.bodyA = base;
    j.bodyB = id;
    const auto first = w.create_joint(j), second = w.create_joint(j);
    CHECK(first && second && w.statistics().jointCount == 2 && w.is_joint_valid(second));
    w.step(dt);
    CHECK(!w.statistics().lastContactEventCount);
    w.destroy_joint(first);
    w.destroy_joint(first);
    w.step(dt);
    CHECK(!w.statistics().lastContactEventCount && w.statistics().jointCount == 1);
    w.destroy_joint(second);
    j.collideConnected = true;
    const auto third = w.create_joint(j);
    CHECK(third > second);
    w.step(dt);
    CHECK(w.statistics().lastContactEventCount == 1);
    w.destroy_body(id);
    CHECK(!w.is_joint_valid(third) && !w.statistics().jointCount);
    CHECK(!w.create_joint(j));
    // Both discrete and swept pairs respect suppression.
    d.position.x = -3;
    d.velocity.x = 360;
    d.continuousCollision = true;
    d.shapes = {ShapeDesc::sphere(.05f)};
    j.type = JointType::Distance;
    j.maxDistance = 10;
    j.collideConnected = false;
    j.bodyB = w.create_body(d);
    CHECK(w.create_joint(j));
    w.step(dt);
    BodyState s;
    CHECK(w.get_body_state(j.bodyB, s) && s.position.x > 2.9f && !w.statistics().lastCcdHits);
    return true;
}

bool anchors() {
    auto c = config();
    c.gravity = {0, -9.81f, 0};
    for (bool fixed : {false, true}) {
        SimplePhysicsWorld w(c);
        BodyDesc d;
        d.shapes = {ShapeDesc::box({.25f, .25f, .25f})};
        d.shapes[0].localPosition = {.2f, 0, 0};
        const auto id = w.create_body(d);
        JointDesc j;
        j.bodyB = id;
        j.type = fixed ? JointType::Fixed : JointType::Ball;
        j.localAnchorA = j.localAnchorB = {0, 1, 0};
        CHECK(w.create_joint(j));
        CHECK(w.add_impulse_at_point(id, {1, 0, 0}, {0, -.1f, 0}));
        float maxError = 0, spin = 0;
        BodyState s;
        for (int i = 0; i < 600; ++i) {
            w.step(dt);
            CHECK(w.get_body_state(id, s));
            const float error =
                Length(s.position + Rotate(s.rotation, j.localAnchorB) - j.localAnchorA);
            CHECK(std::isfinite(error));
            maxError = std::max(error, maxError);
            spin = std::max(spin, Length(s.angularVelocity));
        }
        std::cout << "anchor fixed=" << fixed << " error=" << maxError << " spin=" << spin << '\n';
        CHECK(maxError < .002f);
        if (fixed)
            CHECK(Length(s.position) < .001f && std::abs(s.rotation.w) > .9999f);
        else
            CHECK(spin > .1f);
    }
    return true;
}

bool hinge() {
    SimplePhysicsWorld w(config());
    BodyDesc d;
    d.angularDamping = 0;
    const auto id = w.create_body(d);
    JointDesc j;
    j.type = JointType::Hinge;
    j.bodyB = id;
    j.localRotationA = j.localRotationB = FromAxisAngle({0, 0, 1}, Pi * .5f);
    j.enableLimit = j.enableMotor = true;
    j.lowerLimit = -.2f;
    j.upperLimit = .35f;
    j.motorSpeed = 3;
    j.maxMotorTorque = 1;
    const auto joint = w.create_joint(j);
    CHECK(joint);
    BodyState s;
    w.step(dt);
    CHECK(w.get_body_state(id, s));
    CHECK(std::abs(s.angularMomentum.y - dt) < 1.e-5f);
    CHECK(w.add_torque(id, {7, 0, 3}));
    for (unsigned i = 0; i < 120; ++i) {
        w.step(dt);
        CHECK(w.get_body_state(id, s));
        const auto axis = Rotate(s.rotation, {0, 1, 0});
        CHECK(Length(axis - Vec3{0, 1, 0}) < 1.e-4f);
        CHECK(2 * std::atan2(s.rotation.y, s.rotation.w) < .3502f);
    }
    CHECK(std::abs(2 * std::atan2(s.rotation.y, s.rotation.w) - .35f) < .0002f);
    CHECK(Length(s.angularVelocity) < .001f);
    w.destroy_joint(joint);
    j.motorSpeed = -3;
    CHECK(w.create_joint(j));
    for (unsigned i = 0; i < 120; ++i)
        w.step(dt);
    CHECK(w.get_body_state(id, s));
    CHECK(std::abs(2 * std::atan2(s.rotation.y, s.rotation.w) + .2f) < .0002f);
    return true;
}

bool eccentric_drive() {
    SimplePhysicsWorld w(config());
    BodyDesc d;
    d.position.y = -2;
    d.angularDamping = d.linearDamping = 0;
    JointDesc j;
    j.type = JointType::Hinge;
    j.bodyB = w.create_body(d);
    j.localAnchorB.y = 2;
    j.enableMotor = j.enableLimit = true;
    j.maxMotorTorque = 1;
    j.motorSpeed = .2f;
    j.upperLimit = .08f;
    CHECK(w.create_joint(j));
    BodyState s;
    for (int frame = 0; frame < 150; ++frame) {
        w.step(dt);
        CHECK(w.get_body_state(j.bodyB, s));
        if (!frame)
            CHECK(std::abs(s.angularVelocity.x - dt / (4 + 1.f / 6)) < 1.e-5f);
        CHECK(Length(s.position + Rotate(s.rotation, j.localAnchorB)) < 1.e-5f);
        CHECK(2 * std::atan2(s.rotation.x, s.rotation.w) <= j.upperLimit + 1.e-5f);
    }
    CHECK(std::abs(2 * std::atan2(s.rotation.x, s.rotation.w) - j.upperLimit) < 1.e-5f);
    CHECK(Length(s.angularVelocity) + Length(s.linearVelocity) < 1.e-4f);
    return true;
}

bool wall_on_floor() {
    auto c = config();
    c.gravity = {0, -9.81f, 0};
    c.defaultMaterial = {0, 0, 0};
    c.velocityIterations = 16;
    SimplePhysicsWorld w(c);
    BodyDesc d;
    d.dynamic = false;
    d.position = {0, -.5f, 0};
    d.halfExtents = {5, .5f, 5};
    w.create_body(d);
    d.position = {1, 1, 0};
    d.halfExtents = {.5f, 1, 5};
    w.create_body(d);
    d.dynamic = true;
    d.halfExtents = {.5f, .5f, .5f};
    d.position = {-.05f, .5f, 0};
    d.velocity = {4, 0, 0};
    const auto id = w.create_body(d);
    w.step(dt);
    BodyState s;
    CHECK(w.get_body_state(id, s) && std::abs(s.linearVelocity.x) < .001f);
    return true;
}

bool distances() {
    for (float initial : {0.f, .5f, 1.5f, 3.f}) {
        SimplePhysicsWorld w(config());
        BodyDesc d;
        d.mass = 3;
        const auto a = w.create_body(d);
        d.mass = 1;
        d.position.x = initial;
        const auto b = w.create_body(d);
        JointDesc j;
        j.bodyA = a;
        j.bodyB = b;
        j.type = JointType::Distance;
        j.minDistance = 1;
        j.maxDistance = 2;
        CHECK(w.create_joint(j));
        BodyState x, y;
        w.step(dt);
        CHECK(w.get_body_state(a, x) && w.get_body_state(b, y));
        CHECK(std::abs(Length(y.position - x.position) - std::clamp(initial, 1.f, 2.f)) < 1.e-5f);
        CHECK(std::abs(3 * x.position.x + y.position.x - initial) < 1.e-5f);
        CHECK(w.set_linear_velocity(b, {10, 0, 0}));
        for (int i = 0; i < 120; ++i)
            w.step(dt);
        CHECK(w.get_body_state(a, x) && w.get_body_state(b, y));
        CHECK(std::abs(Length(y.position - x.position) - 2.f) < 1.e-5f);
        CHECK(Length(y.linearVelocity - x.linearVelocity) < 1.e-4f);
    }
    return true;
}

bool mixed_islands() {
    auto c = config();
    c.gravity = {0, -9.81f, 0};
    SimplePhysicsWorld a(c);
    c.workerThreads = 4;
    SimplePhysicsWorld b(c);
    constexpr unsigned count = 137;
    for (auto w : {&a, &b}) {
        BodyDesc floor;
        floor.position.y = -.5f;
        floor.dynamic = false;
        floor.halfExtents = {1000, .5f, 1};
        w->create_body(floor);
        for (unsigned i = 0; i < count; ++i) {
            BodyDesc d;
            d.position = {3.f * i, .5f, 0};
            JointDesc j;
            j.bodyA = w->create_body(d);
            d.position.y += 1.2f;
            j.bodyB = w->create_body(d);
            j.type = JointType::Ball;
            j.localAnchorA.y = .6f;
            j.localAnchorB.y = -.6f;
            CHECK(w->create_joint(j));
        }
    }
    std::vector<BodyState> x, y;
    float maxError = 0;
    for (int frame = 0; frame < 150; ++frame) {
        a.step(dt);
        b.step(dt);
        if (frame == 0)
            CHECK(b.statistics().lastIslandCount == count && b.statistics().lastIslandTasks == 4);
        a.get_body_states(x);
        b.get_body_states(y);
        CHECK(x.size() == y.size());
        for (std::size_t i = 1; i < x.size(); ++i) {
            CHECK(LengthSquared(x[i].position - y[i].position) == 0 &&
                  LengthSquared(x[i].rotation - y[i].rotation) == 0 &&
                  LengthSquared(x[i].angularVelocity - y[i].angularVelocity) == 0 &&
                  LengthSquared(x[i].linearVelocity - y[i].linearVelocity) == 0);
            if (i % 2) {
                const auto delta = x[i].position + Rotate(x[i].rotation, {0, .6f, 0}) -
                                   x[i + 1].position - Rotate(x[i + 1].rotation, {0, -.6f, 0});
                maxError = std::max(maxError, Length(delta));
            }
        }
    }
    std::cout << "joint/contact islands=" << count << " error=" << maxError << '\n';
    CHECK(maxError < .002f && x[1].position.y > .495f);
    return true;
}

bool swept_torque() {
    SimplePhysicsWorld w(config());
    BodyDesc projectile;
    projectile.position = {-4, .35f, 0};
    projectile.shapes = {ShapeDesc::sphere(.05f)};
    projectile.velocity.x = 480;
    projectile.continuousCollision = true;
    projectile.linearDamping = projectile.angularDamping = 0;
    projectile.maxAngularVelocity = 5000;
    projectile.shapes[0].material = {0, 0, 1};
    const auto a = w.create_body(projectile);
    BodyDesc target;
    target.shapes = {ShapeDesc::box({.5f, .5f, .5f})};
    target.shapes[0].material = {0, 0, 1};
    target.linearDamping = target.angularDamping = 0;
    target.maxAngularVelocity = 5000;
    const auto b = w.create_body(target);
    w.step(dt);
    BodyState x, y;
    CHECK(w.get_body_state(a, x) && w.get_body_state(b, y));
    CHECK(w.statistics().lastCcdHits == 1 && y.angularMomentum.z < -1.f);
    CHECK(Length(x.linearVelocity + y.linearVelocity - Vec3{480, 0, 0}) < .001f);
    const auto L = Cross(x.centerOfMass, x.linearVelocity) + x.angularMomentum +
                   Cross(y.centerOfMass, y.linearVelocity) + y.angularMomentum;
    CHECK(std::abs(L.z + 168.f) < .002f);
    return true;
}
} // namespace

int main() {
    return manifold_lifetime() && compact_transition() && staggered_stack() && lifecycle() &&
                   anchors() && hinge() && eccentric_drive() && wall_on_floor() && distances() &&
                   mixed_islands() && swept_torque()
               ? 0
               : 1;
}
