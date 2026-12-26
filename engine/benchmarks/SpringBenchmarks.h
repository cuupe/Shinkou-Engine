#pragma once

#include "shinkou/physics/SpringRig.h"
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <stdexcept>

inline void RunSpringCollisionBenchmarks() {
    using namespace shinkou::physics;
    using namespace shinkou::math;
    using Clock = std::chrono::steady_clock;
    constexpr int warmup = 20, steps = 240;
    // One dynamic capsule in contact with each anchor. A horizontal sheet
    // stresses overlapping Y intervals, a vertical curtain has Y separation.
    for (bool horizontal : {false, true}) {
        constexpr int width = 32, rows = 32, pairs = width * rows;
        SpringRig rig({0, 0, 0});
        auto center = [=](int i) {
            const float row = .5f * float(i / width);
            return Vec3{.5f * float(i % width), horizontal ? 0.f : row, horizontal ? row : 0.f};
        };
        BodyDesc body;
        body.shapes = {ShapeDesc::capsule(.04f, .1f)};
        for (int i = 0; i < pairs; ++i) {
            body.position = center(i);
            body.kinematic = true;
            if (!rig.add_body(body))
                throw std::runtime_error("spring anchor creation failed");
            body.kinematic = false;
            if (!rig.add_body(body))
                throw std::runtime_error("spring link creation failed");
        }
        Clock::duration measured{};
        double checksum = 0;
        unsigned contacts = 0;
        for (int step = -warmup; step < steps; ++step) {
            for (int i = 0; i < pairs; ++i) {
                const float t = .1f * float(step) + .05f * float(i);
                rig.teleport(2 * i + 1, center(i) + Vec3{.055f, .01f * std::sin(t), .01f}, {});
            }
            const auto start = Clock::now();
            rig.step();
            if (step < 0)
                continue;
            measured += Clock::now() - start;
            contacts += rig.contacts();
            for (int i = 0; i < pairs; ++i)
                checksum += Dot(rig.state(2 * i + 1).position - center(i), Vec3{1, 2, 3});
        }
        if (contacts < unsigned(pairs * steps) || !std::isfinite(checksum))
            throw std::runtime_error("invalid spring collision result");
        const auto precision = std::cout.precision();
        std::cout << "spring collision benchmark (" << (horizontal ? "sheet" : "curtain") << ")\n"
                  << "  bodies: " << 2 * pairs << "\n"
                  << "  measured steps: " << steps << "\n"
                  << "  ms/step: " << std::chrono::duration<double, std::milli>(measured).count() / steps
                  << "\n  contacts: " << contacts << "\n  checksum: " << std::setprecision(17)
                  << checksum << "\n";
        std::cout.precision(precision);
    }
}
