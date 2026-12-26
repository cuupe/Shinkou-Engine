#pragma once
#include "shinkou/physics/PhysicsWorld.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <vector>

inline int RunIslandBenchmarks() {
    using namespace shinkou::physics;
    using Clock = std::chrono::steady_clock;
    constexpr int stacks = 256, levels = 16, steps = 90;
    for (bool sliding : {false, true}) {
        double reference = 0;
        for (auto lanes : {1u, 4u}) {
            PhysicsWorldConfig cfg;
            cfg.backend = PhysicsBackend::Simple;
            cfg.simpleGroundPlane = false;
            cfg.workerThreads = lanes;
            auto world = create_physics_world(cfg);
            BodyDesc floor;
            floor.dynamic = false;
            floor.halfExtents = {100, .5f, 100};
            floor.position.y = -.5f;
            world->create_body(floor);
            for (int i = 0; i < stacks; ++i) {
                BodyDesc d;
                d.position = {3.f * (i % 16), .5f, 3.f * (i / 16)};
                for (int j = 0; j < levels; ++j) {
                    d.mass = 1.f + float((i + j) % 3);
                    if (!world->create_body(d))
                        return 1;
                    d.position.y += 1;
                }
            }
            std::vector<double> times;
            for (int i = -20; i < steps; ++i) {
                if (sliding) {
                    for (unsigned k = 0; k < stacks; ++k)
                        world->add_force(1 + (k + 1) * levels, {float(i % 2 ? 5 : -5), 0, 0});
                }
                const auto start = Clock::now();
                world->step(cfg.fixedTimeStep);
                const auto elapsed =
                    std::chrono::duration<double, std::milli>(Clock::now() - start);
                if (i >= 0)
                    times.push_back(elapsed.count());
            }
            std::sort(times.begin(), times.end());
            std::vector<BodyState> states;
            world->get_body_states(states);
            double checksum = 0;
            for (const auto &s : states)
                checksum += double(s.position.x) + s.position.y * 3. + s.linearVelocity.x;
            const auto &stats = world->statistics();
            std::cout << "Simple stacks=" << stacks << " levels=" << levels << " shear=" << sliding
                      << " islands=" << stats.lastIslandCount << " tasks=" << stats.lastIslandTasks
                      << " points=" << stats.lastManifoldPoints
                      << " reused=" << stats.lastReusedPoints
                      << " compact=" << stats.lastCompactManifolds
                      << " median_ms=" << times[steps / 2] << " p95_ms=" << times[steps * 95 / 100]
                      << " checksum=" << std::setprecision(16) << checksum << std::setprecision(6)
                      << std::endl;
            if (lanes == 1)
                reference = checksum;
            if (!std::isfinite(checksum) || checksum != reference ||
                stats.lastIslandCount != stacks || stats.lastIslandTasks != lanes ||
                stats.lastCompactManifolds != stacks * levels ||
                stats.lastManifoldPoints != stacks * levels * 4 ||
                stats.lastReusedPoints != stats.lastManifoldPoints)
                return 2;
        }
    }
    return 0;
}

inline int RunJointBenchmarks() {
    using namespace shinkou::math;
    using namespace shinkou::physics;
    using Clock = std::chrono::steady_clock;
    constexpr unsigned chains = 256, links = 4;
    constexpr int steps = 90;
    const auto anchor = [](unsigned i) { return Vec3{float(i % 16) * 3, 5, float(i / 16) * 3}; };
    double reference = 0;
    for (auto lanes : {1u, 4u}) {
        PhysicsWorldConfig cfg;
        cfg.backend = PhysicsBackend::Simple;
        cfg.simpleGroundPlane = false;
        cfg.workerThreads = lanes;
        auto world = create_physics_world(cfg);
        for (unsigned i = 0; i < chains; ++i) {
            BodyId previous = InvalidBodyId;
            for (unsigned k = 0; k < links; ++k) {
                BodyDesc d;
                d.halfExtents = {.12f, .45f, .12f};
                d.position = anchor(i) - Vec3{0, k + .5f, 0};
                JointDesc j;
                j.bodyA = previous;
                j.bodyB = world->create_body(d);
                j.localAnchorA = k ? Vec3{0, -.5f, 0} : anchor(i);
                j.localAnchorB = {0, .5f, 0};
                j.type = k ? JointType::Ball : JointType::Hinge;
                j.enableMotor = j.enableLimit = k == 0;
                j.motorSpeed = (i % 2 ? 1.f : -1.f);
                j.maxMotorTorque = 2;
                j.lowerLimit = -.3f;
                j.upperLimit = .3f;
                if (!j.bodyB || !world->create_joint(j))
                    return 1;
                previous = j.bodyB;
            }
        }
        std::vector<double> times;
        std::vector<BodyState> states;
        float maxError = 0;
        double checksum = 0;
        for (int i = -20; i < steps; ++i) {
            const auto start = Clock::now();
            world->step(cfg.fixedTimeStep);
            if (i >= 0)
                times.push_back(
                    std::chrono::duration<double, std::milli>(Clock::now() - start).count());
            world->get_body_states(states);
            if (states.size() != chains * links)
                return 2;
            for (unsigned k = 0; k < chains; ++k) {
                auto pivot = anchor(k);
                for (unsigned l = 0; l < links; ++l) {
                    const auto &s = states[k * links + l];
                    const auto arm = Rotate(s.rotation, {0, .5f, 0});
                    const float error = Length((s.position + arm) - pivot);
                    if (!std::isfinite(error))
                        return 2;
                    maxError = std::max(maxError, error);
                    pivot = s.position - arm;
                    checksum += double(s.position.y) + LengthSquared(s.angularVelocity);
                }
            }
        }
        std::sort(times.begin(), times.end());
        const auto &stats = world->statistics();
        std::cout << "Simple chains=" << chains << " links=" << links
                  << " tasks=" << stats.lastIslandTasks << " joints=" << stats.jointCount
                  << " max_error=" << maxError << " median_ms=" << times[steps / 2]
                  << " p95_ms=" << times[steps * 95 / 100] << " checksum=" << std::setprecision(16)
                  << checksum << std::setprecision(6) << std::endl;
        if (lanes == 1)
            reference = checksum;
        if (!std::isfinite(checksum) || checksum != reference || maxError > .005f ||
            stats.jointCount != chains * links || stats.lastIslandCount != chains ||
            stats.lastIslandTasks != lanes)
            return 2;
    }
    return 0;
}

inline int RunAngularBenchmarks() {
    using namespace shinkou::physics;
    using namespace shinkou::math;
    using Clock = std::chrono::steady_clock;
    constexpr unsigned count = 256;
    constexpr int steps = 60;
    for (bool enabled : {false, true}) {
        PhysicsWorldConfig cfg;
        cfg.backend = PhysicsBackend::Simple;
        cfg.simpleGroundPlane = false;
        cfg.gravity = {};
        auto world = create_physics_world(cfg);
        BodyDesc d;
        d.continuousCollision = enabled;
        d.shapes = {ShapeDesc::box({1, .015f, .02f})};
        d.shapes[0].material = {0, 0, .3f};
        d.linearDamping = d.angularDamping = 0;
        BodyDesc pin;
        pin.dynamic = false;
        pin.shapes = {ShapeDesc::sphere(.03f)};
        const auto center = [](unsigned k) {
            return Vec3{float(k % 16) * 8, float(k / 16) * 8, 0};
        };
        std::vector<BodyId> ids;
        for (unsigned i = 0; i < count; ++i) {
            d.position = center(i);
            ids.push_back(world->create_body(d));
            // Every other pin misses by more than the contact skin, even
            // though it overlaps the conservative swept bounds.
            const float r = i % 2 ? 1.07f : .8f;
            pin.position = d.position + Vec3{r * std::cos(.7f), r * std::sin(.7f), 0};
            if (!ids.back() || !world->create_body(pin))
                return 1;
        }
        std::vector<double> times;
        for (int frame = -10; frame < steps; ++frame) {
            for (unsigned i = 0; i < count; ++i) {
                world->set_body_transform(ids[i], center(i), {});
                world->set_linear_velocity(ids[i], {});
                world->set_angular_velocity(ids[i], {0, 0, Pi * .5f / cfg.fixedTimeStep});
            }
            const auto start = Clock::now();
            world->step(cfg.fixedTimeStep);
            if (frame >= 0)
                times.push_back(
                    std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        }
        std::sort(times.begin(), times.end());
        unsigned stopped = 0, falseHits = 0;
        for (unsigned i = 0; i < count; ++i) {
            BodyState s;
            if (!world->get_body_state(ids[i], s) || !IsFinite(s.angularVelocity) ||
                !IsFinite(s.linearVelocity))
                return 2;
            if (LengthSquared(s.linearVelocity) > 0)
                (i % 2 ? falseHits : stopped)++;
        }
        const auto &stats = world->statistics();
        std::cout << "Simple angular CCD=" << enabled << " rotors=" << count
                  << " intercepted=" << stopped << " false_hits=" << falseHits
                  << " sweeps=" << stats.lastAngularCcdTests << " hits=" << stats.lastAngularCcdHits
                  << " unresolved=" << stats.lastAngularCcdUnresolved
                  << " clamps=" << stats.lastCcdClamps << " median_ms=" << times[steps / 2]
                  << " p95_ms=" << times[steps * 95 / 100] << std::endl;
        if (stopped != (enabled ? count / 2 : 0) || falseHits || stats.lastCcdClamps ||
            stats.lastAngularCcdUnresolved || stats.lastAngularCcdHits != stopped)
            return 2;
    }
    return 0;
}

inline int RunCcdBenchmarks() {
    using namespace shinkou::physics;
    using Clock = std::chrono::steady_clock;
    constexpr int count = 512, steps = 90;
    for (bool enabled : {false, true}) {
        PhysicsWorldConfig cfg;
        cfg.backend = PhysicsBackend::Simple;
        cfg.simpleGroundPlane = false;
        cfg.gravity = {};
        auto world = create_physics_world(cfg);
        BodyDesc wall;
        wall.dynamic = false;
        wall.halfExtents = {.01f, 100, 100};
        world->create_body(wall);
        BodyDesc d;
        d.continuousCollision = enabled;
        d.shapes = {ShapeDesc::sphere(.05f)};
        d.shapes[0].material.restitution = 0;
        d.linearDamping = 0;
        for (int i = 0; i < count; ++i) {
            d.position = {-4, float(i % 32) * .25f, float(i / 32) * .25f};
            if (!world->create_body(d))
                return 1;
        }
        std::vector<double> times;
        for (int i = -20; i < steps; ++i) {
            for (int j = 0; j < count; ++j) {
                world->set_body_transform(j + 2, {-4, float(j % 32) * .25f, float(j / 32) * .25f},
                                          {});
                world->set_linear_velocity(j + 2, {480, 0, 0});
            }
            const auto start = Clock::now();
            world->step(cfg.fixedTimeStep);
            const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start);
            if (i >= 0)
                times.push_back(elapsed.count());
        }
        std::sort(times.begin(), times.end());
        std::vector<BodyState> states;
        world->get_body_states(states);
        int stopped = 0;
        for (const auto &s : states)
            stopped +=
                s.dynamic && std::abs(s.position.x + .06f) < 1.e-4f && s.linearVelocity.x == 0;
        const auto &stats = world->statistics();
        std::cout << "Simple CCD=" << enabled << " shots=" << count << " stopped=" << stopped
                  << " sweeps=" << stats.lastCcdTests << " hits=" << stats.lastCcdHits
                  << " median_ms=" << times[steps / 2] << " p95_ms=" << times[steps * 95 / 100]
                  << std::endl;
        if (stopped != (enabled ? count : 0))
            return 2;
    }
    return 0;
}
