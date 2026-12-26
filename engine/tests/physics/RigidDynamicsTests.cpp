#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <cmath>
#include <iostream>

namespace {
using namespace shinkou::math;
using namespace shinkou::physics;

#define CHECK(expr)                                                                               \
    do {                                                                                          \
        if (!(expr)) {                                                                            \
            std::cerr << __func__ << " line " << __LINE__ << " failed: " #expr "\n";              \
            return false;                                                                         \
        }                                                                                         \
    } while (false)

PhysicsWorldConfig config(float hz = 60) {
    PhysicsWorldConfig c;
    c.workerThreads = 1;
    c.gravity = {};
    c.simpleGroundPlane = false;
    c.fixedTimeStep = 1.f / hz;
    return c;
}

BodyDesc solid(ShapeDesc shape, Vec3 position = {}, float friction = 0) {
    BodyDesc d;
    d.position = position;
    d.linearDamping = d.angularDamping = 0;
    shape.material = {friction, friction, 0};
    d.shapes = {shape};
    return d;
}

bool near(Vec3 actual, Vec3 expected, float tolerance = 1.e-5f) {
    return Length(actual - expected) <= tolerance;
}

bool elastic_spheres() {
    const auto c = config();
    SimplePhysicsWorld w(c);
    auto a = solid(ShapeDesc::sphere(.25f), {-1 - 4 * c.fixedTimeStep, 0, 0});
    auto b = solid(ShapeDesc::sphere(.75f));
    a.velocity.x = 4;
    b.mass = 3;
    a.shapes[0].material.restitution = b.shapes[0].material.restitution = 1;
    const auto light = w.create_body(a), heavy = w.create_body(b);
    w.step(c.fixedTimeStep);
    BodyState x, y;
    CHECK(w.get_body_state(light, x) && w.get_body_state(heavy, y));
    CHECK(near(x.linearVelocity, {-2, 0, 0}) && near(y.linearVelocity, {2, 0, 0}));
    CHECK(near(x.angularMomentum, {}) && near(y.angularMomentum, {}));
    CHECK(near(x.linearVelocity + b.mass * y.linearVelocity, a.velocity));
    const float energy = LengthSquared(x.linearVelocity) + b.mass * LengthSquared(y.linearVelocity);
    CHECK(std::abs(energy - LengthSquared(a.velocity)) < 1.e-4f);
    return true;
}

bool eccentric_impact() {
    const auto c = config();
    SimplePhysicsWorld w(c);
    auto stop = solid(ShapeDesc::sphere(.25f), {0, .3f, 0});
    stop.dynamic = false;
    CHECK(w.create_body(stop));
    auto box = solid(ShapeDesc::box({.5f, .5f, .5f}), {-.75f - 3 * c.fixedTimeStep, 0, 0});
    box.velocity.x = 3;
    const auto id = w.create_body(box);
    w.step(c.fixedTimeStep);
    BodyState s;
    CHECK(w.get_body_state(id, s));
    // The inelastic contact must stop the impact point, leaving the
    // center moving. Its normal effective inverse mass is 1/m + r_y^2/Izz.
    constexpr float inertia = 1.f / 6, arm = .3f;
    const float impulse = 3 / (1 + arm * arm / inertia);
    CHECK(near(s.linearVelocity, {3 - impulse, 0, 0}));
    CHECK(near(s.angularMomentum, {0, 0, arm * impulse}));
    CHECK(near(s.angularVelocity, {0, 0, arm * impulse / inertia}));
    CHECK(std::abs(s.linearVelocity.x - arm * s.angularVelocity.z) < 1.e-5f);
    return true;
}

bool rolling() {
    auto c = config(240);
    c.gravity.y = -9.81f;
    for (const float friction : {0.f, .5f}) {
        SimplePhysicsWorld w(c);
        ShapeDesc plane;
        plane.type = ShapeType::Plane;
        auto floor = solid(plane, {}, friction);
        floor.dynamic = false;
        CHECK(w.create_body(floor));
        auto sphere = solid(ShapeDesc::sphere(.5f), {0, .5f, 0}, friction);
        sphere.velocity.x = 7;
        const auto id = w.create_body(sphere);
        BodyState s;
        for (int i = 0; i < 240; ++i)
            w.step(c.fixedTimeStep);
        CHECK(w.get_body_state(id, s));
        CHECK(std::abs(s.centerOfMass.y - .5f) < 1.e-4f);
        // I = 2mr^2/5. The friction impulse gives v = v0 - J/m and
        // omega = -Jr/I, hence v = 5v0/7 once v + omega*r reaches zero.
        CHECK(near(s.linearVelocity, {friction ? 5.f : 7.f, 0, 0}, .002f));
        CHECK(near(s.angularVelocity, {0, 0, friction ? -10.f : 0.f}, .003f));
    }
    return true;
}

bool compound_impulses() {
    const auto c = config(120);
    SimplePhysicsWorld w(c);
    auto d = solid(ShapeDesc::sphere(.5f), {8, 1, -4});
    d.mass = 9;
    d.rotation = FromAxisAngle({0, 0, 1}, Pi / 2);
    d.shapes.front().localPosition.x = -2;
    d.shapes.push_back(ShapeDesc::sphere(1));
    d.shapes.back().localPosition.x = 2;
    d.shapes.push_back(ShapeDesc::box({12, 12, 12}));
    d.shapes.back().simulationEnabled = false;
    const auto id = w.create_body(d);
    BodyState s;
    CHECK(w.get_body_state(id, s));
    // The two spheres weigh 1 and 8. The query proxy contributes no mass.
    const Vec3 center = d.position + Vec3{0, 14.f / 9, 0};
    CHECK(near(s.centerOfMass, center));
    CHECK(w.add_impulse_at_point(id, {9, 0, 0}, center));
    CHECK(w.get_body_state(id, s) && near(s.angularMomentum, {}));
    CHECK(w.add_impulse_at_point(id, {0, 0, 9}, center + Vec3{1, 0, 0}));
    CHECK(w.add_impulse_at_point(id, {-9, 0, 0}, center + Vec3{0, 1, 0}));
    CHECK(w.get_body_state(id, s));
    CHECK(near(s.linearVelocity, {0, 0, 1}) && near(s.angularMomentum, {0, -9, 9}));
    // Perpendicular inertia adds the parallel-axis term m1*m2/(m1+m2)*d^2.
    constexpr float axial = .4f * (1 * .25f + 8), transverse = axial + 8.f / 9 * 16;
    CHECK(near(s.angularVelocity, {0, -9 / axial, 9 / transverse}));
    for (int i = 0; i < 240; ++i)
        w.step(c.fixedTimeStep);
    CHECK(w.get_body_state(id, s));
    CHECK(near(s.centerOfMass, center + Vec3{0, 0, 2}, 2.e-4f));
    CHECK(near(s.position + Rotate(s.rotation, {14.f / 9, 0, 0}), s.centerOfMass));
    return true;
}

bool driven_spin() {
    const auto c = config();
    SimplePhysicsWorld w(c);
    auto d = solid(ShapeDesc::capsule(.5f, .5f));
    d.mass = 2;
    d.shapes.front().localRotation = FromAxisAngle({0, 0, 1}, Pi / 2);
    d.maxAngularVelocity = .6f;
    d.angularDamping = 2;
    const auto id = w.create_body(d);
    // The barrel has 60% of the mass. A torque at the first step would
    // produce 0.8 rad/s before the cap, followed by passive damping.
    constexpr float inertia = 2 * .25f * (.6f * .5f + .4f * .4f);
    CHECK(w.add_torque(id, {.8f * inertia / c.fixedTimeStep, 0, 0}));
    float angle = 0, speed = .6f;
    for (int i = 0; i < 30; ++i) {
        angle += speed * c.fixedTimeStep;
        speed *= std::exp(-d.angularDamping * c.fixedTimeStep);
        w.step(c.fixedTimeStep);
        BodyState s;
        CHECK(w.get_body_state(id, s));
        CHECK(near(s.angularVelocity, {speed, 0, 0}));
        CHECK(near(s.angularMomentum, {speed * inertia, 0, 0}));
        CHECK(near(Rotate(s.rotation, {0, 1, 0}), {0, std::cos(angle), std::sin(angle)}));
    }
    return true;
}

bool precession() {
    const auto c = config(240);
    SimplePhysicsWorld w(c);
    auto d = solid(ShapeDesc::box({.3f, .3f, .8f}));
    d.angularVelocity = {2, 1, 3};
    const auto id = w.create_body(d);
    for (int i = 0; i < 240; ++i)
        w.step(c.fixedTimeStep);
    BodyState s;
    CHECK(w.get_body_state(id, s));
    // A symmetric top's longitudinal axis precesses about fixed L at
    // |L|/I_transverse radians/s. This checks the sign and phase as well
    // as the conserved quantities measured in free_spin.
    constexpr float transverse = .73f / 3, axial = .06f;
    const Vec3 momentum{2 * transverse, transverse, 3 * axial};
    const auto turn = FromAxisAngle(momentum, Length(momentum) / transverse);
    const auto axis = Rotate(turn, {0, 0, 1});
    const auto speed = momentum / transverse + axis * (3 * (1 - axial / transverse));
    CHECK(near(Rotate(s.rotation, {0, 0, 1}), axis, .0003f));
    CHECK(near(s.angularVelocity, speed, .0006f));
    return true;
}

bool free_spin(Vec3 half, Vec3 omega, Quat local, int hz = 60) {
    const auto c = config(float(hz));
    SimplePhysicsWorld w(c);
    auto d = solid(ShapeDesc::box(half));
    d.shapes.front().localRotation = local;
    d.mass = 1.75f;
    d.rotation = FromAxisAngle({1, -2, 4}, .6f);
    d.angularVelocity = omega;
    const auto id = w.create_body(d);
    const auto squared = half * half;
    const auto moments = (d.mass / 3) * Vec3{squared.y + squared.z, squared.x + squared.z,
                                            squared.x + squared.y};
    auto momentum = [&](Quat rotation, Vec3 speed) {
        const auto q = rotation * local;
        return Rotate(q, moments * Rotate(Conjugate(q), speed));
    };
    const auto initial = momentum(d.rotation, omega);
    const float energy = Dot(initial, omega);
    float precession = 0;
    BodyState s;
    for (int i = 0; i < 10 * hz; ++i) {
        w.step(c.fixedTimeStep);
        CHECK(w.get_body_state(id, s));
        CHECK(std::abs(LengthSquared(s.rotation) - 1) < 1.e-5f);
        CHECK(near(s.angularMomentum, initial, 2.e-5f * Length(initial)));
        CHECK(near(momentum(s.rotation, s.angularVelocity), initial, 2.e-5f * Length(initial)));
        CHECK(std::abs(Dot(s.angularMomentum, s.angularVelocity) / energy - 1) < 5.e-4f);
        precession = std::max(precession, Length(s.angularVelocity - omega));
    }
    CHECK(precession > .1f);
    return true;
}
} // namespace

int main() {
    if (!elastic_spheres() || !eccentric_impact() || !rolling() || !compound_impulses() ||
        !driven_spin() || !precession() ||
        !free_spin({.3f, .5f, .85f}, {1.1f, 2, .7f}, FromAxisAngle({2, 1, -1}, .8f)) ||
        !free_spin({.005f, .0075f, 1}, {20, 40, 30}, FromAxisAngle({2, 1, -1}, .8f)) ||
        !free_spin({.05f, .2f, 1}, {240, 480, 360}, {}, 8) ||
        !free_spin({.05f, .2f, 1}, {20, 40, 30}, {}))
        return 1;
    std::cout << "Rigid dynamics tests passed\n";
    return 0;
}
