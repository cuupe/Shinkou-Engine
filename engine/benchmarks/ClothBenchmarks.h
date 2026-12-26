#pragma once
#include "shinkou/physics/ClothSurface.h"
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <vector>

inline void RunClothLayerBenchmarks() {
    using shinkou::math::Vec3;
    using shinkou::physics::ClothSurface;
    using Clock = std::chrono::steady_clock;
    constexpr unsigned count = 3840;
    constexpr int warmup = 5, steps = 30;
    for (unsigned layers : {1u, 5u}) {
        std::vector<ClothSurface::Node> nodes;
        std::vector<std::uint32_t> triangles;
        std::vector<Vec3> positions;
        // Same vertex budget in both cases. The stacked panels have a
        // pinned base and start at 25% of the required layer separation.
        for (unsigned i = 0; i < count; ++i) {
            const auto tile = i / (3 * layers), layer = i / 3 % layers;
            const Vec3 p{3.f * (tile % 32) + float(i % 3 == 1),
                         3.f * (tile / 32) + float(i % 3 == 2), .005f * layer};
            positions.push_back(p);
            nodes.push_back({p, layer || layers == 1 ? 1.f : 0.f, .01f});
            triangles.push_back(i);
        }
        for (int budget : {-1, 0, 12, 24, 32}) {
            if (layers == 1 && budget != -1 && budget != 24)
                continue;
            ClothSurface cloth;
            if (!cloth.bind(nodes, triangles))
                throw std::runtime_error("layer benchmark bind failed");
            cloth.set_self_collision_enabled(true);
            cloth.set_contact_refinement_enabled(budget >= 0, unsigned(std::max(0, budget)));
            Clock::duration elapsed{};
            for (int frame = -warmup; frame < steps; ++frame) {
                // Replay the same compression, including its first projection.
                cloth.reset();
                const auto t = Clock::now();
                if (!cloth.solve(0, positions, {}, 1, {}))
                    throw std::runtime_error("layer benchmark solve failed");
                if (frame >= 0)
                    elapsed += Clock::now() - t;
            }
            const auto &r = cloth.report().layers;
            std::cout << "cloth layers=" << layers << " nodes=" << count
                      << " budget=" << budget << " steps=" << steps << " ms/step="
                      << std::chrono::duration<double, std::milli>(elapsed).count() / steps;
            if (r.measured)
                std::cout << " passes=" << r.passes << " initial_depth=" << r.initialDepth
                          << " final_depth=" << r.depth << " tolerance=" << r.tolerance
                          << " face_pairs=" << r.facePairs << " converged=" << r.converged();
            if (layers > 1) {
                float gap = 1;
                const auto &p = cloth.positions();
                for (unsigned i = 3; i < count; ++i)
                    if (i / 3 % layers)
                        gap = std::min(gap, p[i].z - p[i - 3].z);
                std::cout << " min_signed_gap=" << gap;
                if (budget >= 24 && (!r.converged() || r.facePairs ||
                                     gap < .02f - r.tolerance - 1.e-6f))
                    throw std::runtime_error("layer benchmark lost spacing or layer order");
            }
            std::cout << '\n';
        }
    }
}

inline void RunClothContinuousBenchmarks() {
    using shinkou::math::Vec3;
    using shinkou::physics::ClothSurface;
    using Clock = std::chrono::steady_clock;
    constexpr int warmup = 10, steps = 60;
    // Replay identical one-frame crossings. Prime each trajectory outside
    // the timed interval so corrections cannot remove the next frame's work.
    for (int mode = 0; mode < 3; ++mode) {
        std::vector<ClothSurface::Node> nodes;
        std::vector<std::uint32_t> triangles;
        std::vector<Vec3> start, end;
        std::vector<ClothSurface::Capsule> from, to;
        if (!mode) {
            for (unsigned i = 0; i < 4096; ++i) {
                const Vec3 p{.04f * (i % 64), .04f * (i / 64), 0};
                nodes.push_back({p, 1.f, .005f});
                start.push_back(p);
                if (i >= 64 && i % 64)
                    triangles.insert(triangles.end(), {i - 65, i - 64, i, i - 65, i, i - 1});
            }
            end = start;
            for (int j = 0; j < 8; ++j) {
                const float x = .04f * (8 * j + 4);
                from.push_back({{x, -1, -.5f}, {x, 3, -.5f}, .01f});
                to.push_back({{x, -1, .5f}, {x, 3, .5f}, .01f});
            }
        } else {
            for (unsigned tile = 0; tile < 1024; ++tile) {
                const Vec3 offset{6.f * (tile % 32), 6.f * (tile / 32), 0};
                const Vec3 faces[]{{.2f, .2f, 0}, {.4f, .2f, 0}, {.2f, .4f, 0},
                                   {0, 0, -.5f},  {2, 0, -.5f},  {0, 2, -.5f}};
                const Vec3 edges[]{{-1, 0, 0},    {1, 0, 0},    {0, 0, 2},
                                   {0, -1, -.5f}, {0, 1, -.5f}, {0, 0, -2.5f}};
                for (unsigned j = 0; j < 6; ++j) {
                    const auto p = offset + (mode == 1 ? faces[j] : edges[j]);
                    nodes.push_back({p, j < 3 ? 1.f : 0.f, .01f});
                    triangles.push_back(6 * tile + j);
                    start.push_back(p);
                    end.push_back(p + Vec3{0, 0, j < 3 ? 0.f : 1.f});
                }
            }
        }
        for (bool enabled : {false, true}) {
            ClothSurface cloth;
            if (!cloth.bind(nodes, triangles))
                throw std::runtime_error("continuous cloth bind failed");
            cloth.set_self_collision_enabled(mode != 0);
            cloth.set_self_edge_collision_enabled(mode == 2);
            cloth.set_continuous_collision_enabled(enabled);
            Clock::duration elapsed{};
            for (int frame = -warmup; frame < steps; ++frame) {
                cloth.reset();
                if (!cloth.solve(0, start, from, 1, {}))
                    throw std::runtime_error("continuous cloth priming failed");
                const auto t = Clock::now();
                if (!cloth.solve(1. / 60, end, to, 1, {}))
                    throw std::runtime_error("continuous cloth solve failed");
                if (frame >= 0)
                    elapsed += Clock::now() - t;
            }
            const auto &r = cloth.report();
            const auto ms = std::chrono::duration<double, std::milli>(elapsed).count() / steps;
            float gap = 1.f;
            for (std::size_t i = mode ? 0 : 4; i < nodes.size(); i += mode ? 6 : 8) {
                const float distance = cloth.positions()[i].z - .5f;
                if (!std::isfinite(distance))
                    throw std::runtime_error("nonfinite cloth position");
                gap = std::min(gap, distance);
            }
            const float expectedTime = enabled ? (mode ? .48f : .485f) : 1.f;
            const float expectedGap = enabled ? (mode ? .02f : .015f) : -.5f;
            if (r.ccdCapsuleContacts != (enabled && mode == 0 ? 512u : 0u) ||
                r.ccdFaceContacts != (enabled && mode == 1 ? 3072u : 0u) ||
                r.ccdEdgeContacts != (enabled && mode == 2 ? 1024u : 0u) ||
                !(std::abs(r.ccdFirstTime - expectedTime) < 1.e-5f) ||
                std::abs(gap - expectedGap) > 1.e-5f)
                throw std::runtime_error("continuous cloth crossing regression");
            std::cout << "cloth "
                      << (mode == 0   ? "capsules"
                          : mode == 1 ? "faces"
                                      : "edges")
                      << " nodes=" << nodes.size() << " ccd=" << enabled << " steps=" << steps
                      << " ms/step=" << ms << " candidates=" << r.ccdCandidates
                      << " hits=" << r.ccdCapsuleContacts + r.ccdFaceContacts + r.ccdEdgeContacts
                      << " first_t=" << r.ccdFirstTime << " min_signed_gap=" << gap << '\n';
        }
    }
}

inline void RunClothBenchmarks() {
    using shinkou::math::Vec3;
    using shinkou::physics::ClothSurface;
    using Clock = std::chrono::steady_clock;
    constexpr unsigned width = 128, height = 64;
    constexpr int warmup = 30, iterations = 180;
    std::vector<ClothSurface::Node> nodes;
    std::vector<Vec3> targets;
    std::vector<std::uint32_t> triangles;
    // A skirt with a pinned waistband, widening towards the hem.
    for (unsigned i = 0; i < width * height; ++i) {
        const float t = float(i / width) / (height - 1);
        const float angle = shinkou::math::TwoPi * float(i % width) / width;
        const float r = .42f + .27f * t;
        targets.push_back({r * std::cos(angle), -1.3f * t, .65f * r * std::sin(angle)});
        nodes.push_back({targets.back(), i < width ? 0.f : 1.f, .01f});
        if (i >= width) {
            const auto j = i % width == 0 ? i + width - 1 : i - 1;
            triangles.insert(triangles.end(), {j - width, i - width, i, j - width, i, j});
        }
    }

    for (unsigned count : {2u, 8u, 128u}) {
        ClothSurface cloth;
        if (!cloth.bind(nodes, triangles))
            throw std::runtime_error("cloth benchmark bind failed");
        std::vector<ClothSurface::Capsule> shapes(count);
        // Extra moving-body proxies distributed around the same height as the skirt.
        for (unsigned i = 8; i < count; ++i) {
            Vec3 a{.18f * (float(i % 12) - 5.5f), -1.f, .17f * (float(i / 12) - 5.f)};
            shapes[i] = {a, a + Vec3{0, .25f, .05f}, .04f};
        }
        Clock::duration measured{};
        std::size_t contacts = 0, residual = 0;
        for (int step = -warmup; step < iterations; ++step) {
            const float swing = .32f * std::sin(.06f * float(step));
            for (unsigned side = 0; side < 2; ++side) {
                const float sign = side == 0 ? -1.f : 1.f;
                Vec3 hip{sign * .19f, -.06f, 0}, knee{sign * .24f, -.94f, sign * swing};
                shapes[side] = {hip, knee, .25f};
                if (count >= 8) {
                    shapes[side + 2] = {knee, knee + Vec3{0, -.8f, .12f}, .18f};
                    shapes[side + 4] = {hip, hip, .26f};
                    Vec3 wrist{sign * .54f, -.27f, -sign * swing};
                    shapes[side + 6] = {wrist, wrist + Vec3{0, -.19f, 0}, .08f};
                }
            }
            const auto start = Clock::now();
            if (!cloth.solve((step + warmup) / 60., targets, shapes, .22f, {0, -9.81f, 0}))
                throw std::runtime_error("cloth benchmark solve failed");
            if (step >= 0) {
                measured += Clock::now() - start;
                contacts += cloth.report().contacts;
                residual += cloth.report().insideAfter;
            }
        }
        double checksum = 0;
        for (auto p : cloth.positions())
            checksum += shinkou::math::Dot(p, Vec3{1, 2, 3});
        const double ms = std::chrono::duration<double, std::milli>(measured).count() / iterations;
        std::cout << "cloth nodes=" << nodes.size() << " edges=" << cloth.edges()
                  << " capsules=" << count << " steps=" << iterations
                  << " ms/step=" << std::setprecision(6) << ms << " contacts=" << contacts
                  << " residual=" << residual << " checksum=" << std::setprecision(17) << checksum
                  << '\n';
    }
}

inline void RunClothSelfBenchmarks() {
    using shinkou::math::Vec3;
    using shinkou::physics::ClothSurface;
    using Clock = std::chrono::steady_clock;
    constexpr int warmup = 10, steps = 60;
    // A single strip doubled back over a pinned half. Offset the free grid
    // laterally so its points land inside the opposite faces, far from vertices.
    for (unsigned width : {16u, 32u, 64u}) {
        std::vector<ClothSurface::Node> nodes;
        std::vector<Vec3> targets;
        std::vector<std::uint32_t> triangles;
        for (unsigned i = 0; i < 2 * width * width; ++i) {
            const unsigned row = i / width;
            const bool free = row >= width;
            const auto y = free ? 2 * width - 1 - row : row;
            const Vec3 p{.04f * float(i % width) + (free ? .013f : 0.f),
                         .04f * float(y) + (free ? .008f : 0.f), free ? .002f : 0.f};
            targets.push_back(p);
            nodes.push_back({p, free ? 1.f : 0.f, .004f});
            if (row && i % width)
                triangles.insert(triangles.end(), {i - width - 1, i - width, i, i - width - 1, i, i - 1});
        }
        for (bool enabled : {false, true}) {
            ClothSurface cloth;
            if (!cloth.bind(nodes, triangles))
                throw std::runtime_error("folded cloth bind failed");
            cloth.set_self_collision_enabled(enabled);
            Clock::duration measured{};
            std::size_t candidates = 0, contacts = 0;
            float minGap = 1.f, maxGap = 0;
            for (int frame = 0; frame < warmup + steps; ++frame) {
                const auto start = Clock::now();
                if (!cloth.solve(frame / 60., targets, {}, .1f, {}))
                    throw std::runtime_error("folded cloth solve failed");
                if (frame < warmup)
                    continue;
                measured += Clock::now() - start;
                candidates += cloth.report().selfCandidates;
                contacts += cloth.report().selfContacts;
                for (unsigned y = width + 2; y < 2 * width - 2; ++y)
                    for (unsigned x = 2; x < width - 2; ++x) {
                        const float gap = cloth.positions()[y * width + x].z;
                        minGap = std::min(minGap, gap);
                        maxGap = std::max(maxGap, gap);
                    }
            }
            const auto ms = std::chrono::duration<double, std::milli>(measured).count() / steps;
            std::cout << "folded cloth nodes=" << nodes.size() << " triangles=" << triangles.size() / 3
                      << " self=" << enabled << " steps=" << steps << " ms/step=" << ms
                      << " candidates/step=" << double(candidates) / steps
                      << " contacts/step=" << double(contacts) / steps
                      << " interior_gap_min=" << minGap << " interior_gap_max=" << maxGap << '\n';
        }
    }

    // Independent crossings with all endpoints well outside the opposite
    // face's thickness. Vertex/face projection alone cannot separate them.
    for (unsigned width : {8u, 32u}) {
        std::vector<ClothSurface::Node> nodes;
        std::vector<Vec3> targets;
        std::vector<std::uint32_t> triangles;
        for (unsigned tile = 0; tile < width * width; ++tile) {
            const Vec3 origin{6.f * float(tile % width), 6.f * float(tile / width), 0};
            for (auto p : {Vec3{-1, 0, .01f}, Vec3{1, 0, .01f}, Vec3{0, 0, 2},
                           Vec3{0, -1, 0}, Vec3{0, 1, 0}, Vec3{0, 0, -2}}) {
                const auto i = static_cast<std::uint32_t>(nodes.size());
                nodes.push_back({origin + p, i % 6 < 3 ? 1.f : 0.f, .02f});
                targets.push_back(origin + p);
                triangles.push_back(i);
            }
        }
        for (bool enabled : {false, true}) {
            ClothSurface cloth;
            cloth.set_self_collision_enabled(true);
            cloth.set_self_edge_collision_enabled(enabled);
            if (!cloth.bind(nodes, triangles))
                throw std::runtime_error("crossing edges bind failed");
            Clock::duration measured{};
            std::size_t candidates = 0, contacts = 0;
            float minGap = 1.f;
            for (int frame = 0; frame < warmup + steps; ++frame) {
                const auto start = Clock::now();
                if (!cloth.solve(frame / 60., targets, {}, 1.f, {}))
                    throw std::runtime_error("crossing edges solve failed");
                if (frame < warmup)
                    continue;
                measured += Clock::now() - start;
                candidates += cloth.report().selfEdgeCandidates;
                contacts += cloth.report().selfEdgeContacts;
                const auto &p = cloth.positions();
                for (std::size_t i = 0; i < p.size(); i += 6)
                    minGap = std::min(minGap, .5f * (p[i].z + p[i + 1].z));
            }
            const auto ms = std::chrono::duration<double, std::milli>(measured).count() / steps;
            std::cout << "crossings=" << width * width << " nodes=" << nodes.size()
                      << " self_edges=" << enabled << " steps=" << steps << " ms/step=" << ms
                      << " edge_candidates/step=" << double(candidates) / steps
                      << " edge_contacts/step=" << double(contacts) / steps
                      << " midpoint_gap_min=" << minGap << '\n';
        }
    }
}
