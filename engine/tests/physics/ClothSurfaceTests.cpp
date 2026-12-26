#include "shinkou/physics/ClothSurface.h"
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <string_view>
using shinkou::physics::ClothSurface;
using shinkou::math::Vec3;

namespace {
// A second solve at the same time isolates contacts from inertia and edge
// constraints. Compare every particle and report field against a full scan.
bool compare_contacts(bool scattered) {
    using namespace shinkou::math;
    std::vector<ClothSurface::Node> nodes;
    std::vector<Vec3> targets;
    std::vector<std::uint32_t> indices;
    for (unsigned i = 0; i < 65; ++i) {
        const float offset = scattered ? 0.f : .5f * (int(i / 16) - 2);
        const Vec3 p{offset + .051f * (int(i % 16) - 8), .087f * (int(i / 16) - 2), .063f};
        targets.push_back(i == 64 ? Vec3{} : p);
        // A wholly pinned block, mixed weights, varying thickness and a one-node tail.
        nodes.push_back({targets.back(), i < 16 || i % 7 == 0 ? 0.f : .7f, .01f * (i % 5)});
        if (i >= 2)
            indices.insert(indices.end(), {i - 2, i - 1, i});
    }
    std::vector<ClothSurface::Capsule> shapes;
    for (int i = 0; i < 73; ++i) {
        Vec3 a{float(i - 36), -.13f, .02f};
        shapes.push_back({a, a + Vec3{.05f, .2f, .01f}, .16f});
    }
    shapes[0] = {{}, {}, .32f};
    shapes[1] = {{-.25f, -.4f, 0}, {-.25f, .12f, .02f}, .14f};
    // A push from the first sphere carries the tail into this later subtree.
    shapes[72] = {{0, 0, -.28f}, {0, 0, -.28f}, .21f};
    constexpr float travel = .4f;
    ClothSurface cloth;
    if (!cloth.bind(nodes, indices))
        return false;
    for (unsigned count : {73u, 0u, 2u, 16u, 17u, 39u}) {
        std::vector<ClothSurface::Capsule> subset(shapes.begin(), shapes.begin() + count);
        cloth.reset();
        if (!cloth.solve(0, targets, {}, travel, {}) || !cloth.solve(0, targets, subset, travel, {}))
            return false;
        ClothSurface::Report expected{};
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            Vec3 p = targets[i];
            auto scan = [&](bool project, std::size_t &countInside, float &depth) {
                bool touched = false;
                for (const auto &shape : subset) {
                    const auto axis = shape.b - shape.a;
                    const float l2 = LengthSquared(axis);
                    auto d = p - shape.a;
                    if (l2 > 0)
                        d -= axis * Clamp01(Dot(d, axis) * (1.f / l2));
                    const float radius = shape.radius + (project ? nodes[i].thickness : 0.f);
                    const float d2 = LengthSquared(d);
                    if (d2 >= radius * radius)
                        continue;
                    const float distance = std::sqrt(d2);
                    if (project) {
                        const Vec3 normal = distance > 0 ? d / distance : Vec3{0, 0, -1};
                        p += normal * radius - d;
                        ++expected.contacts;
                    } else if (radius - distance > travel * 1.e-4f) {
                        ++countInside;
                        depth = std::max(depth, radius - distance);
                    } else {
                        continue;
                    }
                    touched = true;
                }
                return touched;
            };
            if (nodes[i].mobility) {
                scan(false, expected.insideBefore, expected.depthBefore);
                std::size_t ignored = 0;
                float depth = 0;
                for (int j = 0; j < 3; ++j)
                    scan(true, ignored, depth);
                if (scan(false, ignored, depth))
                    for (int j = 0; j < 20; ++j)
                        if (!scan(true, ignored, depth))
                            break;
                scan(false, expected.insideAfter, expected.depthAfter);
            }
            if (Length(p - cloth.positions()[i]) > 1.e-6f)
                return false;
        }
        const auto &actual = cloth.report();
        if (actual.contacts != expected.contacts || actual.insideBefore != expected.insideBefore ||
            actual.insideAfter != expected.insideAfter ||
            std::abs(actual.depthBefore - expected.depthBefore) > 1.e-6f ||
            std::abs(actual.depthAfter - expected.depthAfter) > 1.e-6f)
            return false;
    }
    return true;
}

bool tiny_contacts_and_alias() {
    using shinkou::math::Length;
    ClothSurface cloth;
    const std::vector<Vec3> targets{{0, 0, 0}, {2.e-7f, 0, 0}, {0, 2.e-6f, 0}};
    std::vector<ClothSurface::Node> nodes;
    for (auto p : targets)
        nodes.push_back({p, 1.f, 0});
    const std::vector<ClothSurface::Capsule> shapes{
        {{}, {}, 4.e-7f}, {{0, 1.8e-6f, 0}, {0, 2.2e-6f, 0}, 3.e-7f}};
    if (!cloth.bind(nodes, {0, 1, 2}) || !cloth.solve(0, targets, {}, 1.e-6f, {}) ||
        !cloth.solve(0, targets, shapes, 1.e-6f, {}) ||
        cloth.report().insideAfter || cloth.positions()[1].x < 3.99e-7f ||
        Length(cloth.positions()[2] - targets[2]) < 2.99e-7f)
        return false;
    const float huge = std::numeric_limits<float>::max();
    if (cloth.solve(0, targets, {{{-huge, 0, 0}, {huge, 0, 0}, 1}}, 1, {}) ||
        cloth.solve(0, targets, {{{}, {}, huge}}, 1, {}))
        return false;
    auto reference = cloth;
    const auto snapshot = cloth.positions();
    for (double t : {.05, .066}) {
        if (!cloth.solve(t, t == .05 ? cloth.positions() : snapshot, {}, 1, {0, -9, 0}) ||
            !reference.solve(t, snapshot, {}, 1, {0, -9, 0}))
            return false;
        for (std::size_t i = 0; i < nodes.size(); ++i)
            if (Length(cloth.positions()[i] - reference.positions()[i]) > 1.e-9f)
                return false;
    }
    return true;
}

bool self_contact_weights() {
    // A point over the interior of a triangle, clear of all three vertices.
    // Its barycentric coordinates are (.5, .25, .25).
    ClothSurface cloth;
    std::vector<Vec3> p{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {.25f, .25f, .01f}};
    std::vector<ClothSurface::Node> nodes{
        {p[0], .25f, .01f}, {p[1], .5f, .03f}, {p[2], 0, .05f}, {p[3], 1, .015f}};
    if (!cloth.bind(nodes, {0, 1, 2}) || cloth.self_collision_enabled() ||
        !cloth.solve(0, p, {}, .2f, {}) || cloth.report().selfCandidates ||
        cloth.positions()[3].z != p[3].z)
        return false;
    cloth.set_self_collision_enabled(true);
    if (!cloth.solve(0, p, {}, .2f, {}))
        return false;
    const auto &out = cloth.positions();
    const auto &report = cloth.report();
    const float lambda = .03f / (1.f + .25f * .25f + .5f * .0625f);
    if (report.selfCandidates != 1 || report.selfContacts != 1 || report.contacts ||
        std::abs(report.selfDepth - .03f) > 1.e-6f ||
        std::abs(out[3].z - .01f - lambda) > 1.e-6f ||
        std::abs(out[0].z + .125f * lambda) > 1.e-6f ||
        std::abs(out[1].z + .125f * lambda) > 1.e-6f || out[2].z != 0)
        return false;

    for (float scale : {1.e-12f, 1.e12f}) {
        auto scaled = nodes;
        std::vector<Vec3> targets;
        for (auto &node : scaled) {
            node.rest *= scale;
            node.thickness *= scale;
            targets.push_back(node.rest);
        }
        if (!cloth.bind(scaled, {0, 1, 2}) || !cloth.solve(0, targets, {}, .2f * scale, {}) ||
            cloth.report().selfContacts != 1 ||
            std::abs(out[3].z / scale - .01f - lambda) > 1.e-6f)
            return false;
    }

    // A pin can still push a mobile face. Rebinding must discard old exclusions.
    nodes[3].mobility = 0;
    if (!cloth.bind(nodes, {0, 1, 2}) || !cloth.solve(0, p, {}, .2f, {}) ||
        cloth.positions()[3].z != p[3].z || cloth.positions()[0].z >= 0 ||
        cloth.positions()[1].z >= 0 || cloth.positions()[2].z != 0)
        return false;
    // Link the pin to a pinned corner. This edge has no stretch constraint
    // but must exclude the whole adjacent face from self collision.
    if (!cloth.bind(nodes, {0, 1, 2, 2, 3, 2}) || !cloth.solve(0, p, {}, .2f, {}) ||
        cloth.report().selfCandidates || cloth.report().selfContacts)
        return false;

    // Coincident point and segment on a collapsed face. The fallback normal
    // must be deterministic, finite and perpendicular to its surviving edge.
    nodes[3].mobility = 1;
    nodes[2].rest = p[2] = {.5f, 0, 0};
    nodes[3].rest = p[3] = {.25f, 0, 0};
    if (!cloth.bind(nodes, {0, 1, 2}) || !cloth.solve(0, p, {}, .2f, {}) ||
        cloth.report().selfContacts != 1 || out[3].x != p[3].x ||
        shinkou::math::Length(out[3] - p[3]) <= 0)
        return false;
    for (auto &node : nodes)
        node.thickness = 0;
    if (!cloth.bind(nodes, {0, 1, 2}) || !cloth.solve(0, p, {}, .2f, {}) ||
        cloth.report().selfCandidates || cloth.report().selfContacts)
        return false;
    return true;
}

bool folded_strip() {
    using shinkou::math::Length;
    ClothSurface cloth;
    std::vector<ClothSurface::Node> nodes;
    std::vector<Vec3> p;
    std::vector<std::uint32_t> triangles;
    constexpr unsigned width = 12;
    for (unsigned i = 0; i < 2 * width * width; ++i) {
        const unsigned row = i / width;
        const bool upper = row >= width;
        const auto y = upper ? 2 * width - 1 - row : row;
        p.push_back({.04f * float(i % width) + (upper ? .013f : 0.f),
                     .04f * float(y) + (upper ? .008f : 0.f), upper ? .002f : 0.f});
        nodes.push_back({p.back(), upper ? 1.f : 0.f, .004f});
        if (row && i % width)
            triangles.insert(triangles.end(), {i - width - 1, i - width, i, i - width - 1, i, i - 1});
    }
    cloth.set_self_collision_enabled(true);
    if (!cloth.bind(nodes, triangles))
        return false;
    for (int step = 0; step < 120; ++step) {
        if (!cloth.solve(step / 60., p, {}, .1f, {0, 0, -.2f}) ||
            !cloth.report().selfContacts || cloth.report().selfCandidates > 10 * nodes.size())
            return false;
        for (unsigned i = 0; i < width * width; ++i)
            if (Length(cloth.positions()[i] - p[i]) != 0)
                return false;
        for (unsigned row = width + 2; row < 2 * width - 2; ++row)
            for (unsigned x = 2; x < width - 2; ++x)
                if (std::abs(cloth.positions()[row * width + x].z - .008f) > 1.e-5f)
                    return false;
    }
    // Seek, ask for multiple passes and make a capsule push the same patch.
    const unsigned mid = width * (width + width / 2) + width / 2;
    const auto q = p[mid] - Vec3{0, 0, .004f};
    cloth.set_self_collision_enabled(true, 3);
    if (!cloth.solve(0, p, {{q, q, .01f}}, .1f, {}) || !cloth.report().selfContacts ||
        !cloth.report().contacts || cloth.report().insideAfter || cloth.positions()[mid].z < .0119f)
        return false;
    cloth.set_self_collision_enabled(false);
    cloth.reset();
    return cloth.solve(0, p, {}, .1f, {}) && !cloth.report().selfContacts &&
           cloth.positions()[mid].z == p[mid].z;
}

bool edge_contacts() {
    using shinkou::math::Length;
    // Both triangles terminate near the same crossing. No vertex is close
    // to the opposite triangle, even though the two long edges overlap.
    std::vector<Vec3> p{{-1, 0, .02f}, {1, 0, .02f}, {0, 0, 2},
                        {0, -1, 0}, {0, 1, 0}, {0, 0, -2}};
    std::vector<ClothSurface::Node> nodes;
    for (auto point : p)
        nodes.push_back({point, 0, .02f});
    nodes[0].mobility = .25f;
    nodes[1].mobility = .75f;
    nodes[0].thickness = .01f;
    nodes[1].thickness = .03f;
    ClothSurface cloth;
    if (!cloth.bind(nodes, {0, 1, 2, 3, 4, 5}))
        return false;
    cloth.set_self_edge_collision_enabled(true);
    if (!cloth.solve(0, p, {}, 1, {}) || cloth.report().selfEdgeCandidates)
        return false;
    cloth.set_self_collision_enabled(true);
    cloth.set_self_edge_collision_enabled(false);
    if (!cloth.solve(0, p, {}, 1, {}) || cloth.report().selfContacts ||
        cloth.report().selfEdgeContacts || cloth.positions()[0].z != .02f)
        return false;
    cloth.set_self_edge_collision_enabled(true);
    if (!cloth.solve(0, p, {}, 1, {}) || cloth.report().selfEdgeContacts != 1 ||
        std::abs(cloth.report().selfEdgeDepth - .02f) > 1.e-6f ||
        std::abs(cloth.positions()[0].z - .03f) > 1.e-6f ||
        std::abs(cloth.positions()[1].z - .05f) > 1.e-6f)
        return false;
    for (std::size_t i = 2; i < p.size(); ++i)
        if (Length(cloth.positions()[i] - p[i]) != 0)
            return false;
    // Exact intersection, duplicate faces and reversed winding. The corrected
    // side must stay deterministic across seeks, with one projection per pair.
    nodes[0].mobility = nodes[1].mobility = 1;
    nodes[0].rest.z = nodes[1].rest.z = p[0].z = p[1].z = 0;
    if (!cloth.bind(nodes, {2, 1, 0, 0, 1, 2, 5, 4, 3}))
        return false;
    for (double t : {1., 0.})
        if (!cloth.solve(t, p, {}, 1, {}) || cloth.report().selfEdgeContacts != 1 ||
            std::abs(cloth.positions()[0].z - .04f) > 1.e-6f)
            return false;
    // A direct topological link excludes the crossing. Rebind once more to
    // exercise a parallel overlap and a zero-length segment.
    if (!cloth.bind(nodes, {0, 1, 2, 3, 4, 5, 0, 3, 3}) ||
        !cloth.solve(0, p, {}, 1, {}) || cloth.report().selfEdgeContacts)
        return false;
    nodes[3].rest = p[3] = {-.5f, 0, 0};
    nodes[4].rest = p[4] = {.5f, 0, 0};
    if (!cloth.bind(nodes, {0, 1, 1, 3, 4, 4}) ||
        !cloth.solve(0, p, {}, 1, {}) || cloth.report().selfEdgeContacts != 1 ||
        std::abs(Length(cloth.positions()[0] - p[0]) - .04f) > 1.e-6f)
        return false;
    p[4] = p[3];
    cloth.reset();
    if (!cloth.solve(0, p, {}, 1, {}) || cloth.report().selfEdgeContacts)
        return false;

    // Exercise spatial queries with both ordinary and oversized segments,
    // negative cell coordinates and one known contact per independent strip.
    std::vector<std::uint32_t> indices;
    nodes.clear();
    p.clear();
    constexpr unsigned pairs = 64;
    for (unsigned j = 0; j < pairs; ++j) {
        const float y = (int(j) - 32) * 4.f;
        const float span = j == 43 ? 500.f : 1.f;
        const float x = span * .6f;
        const auto k = j * 4;
        for (auto position : {Vec3{-span, y, .01f}, Vec3{span, y, .01f},
                              Vec3{x, y - 1, 0}, Vec3{x, y + 1, 0}}) {
            nodes.push_back({position, nodes.size() % 4 < 2 ? 1.f : 0.f, .02f});
            p.push_back(position);
        }
        indices.insert(indices.end(), {k, k + 1, k, k + 2, k + 3, k + 2});
    }
    cloth.set_contact_refinement_enabled(true);
    if (!cloth.bind(nodes, indices) || !cloth.solve(0, p, {}, 1, {}) ||
        !cloth.report().layers.converged() || cloth.report().layers.edgePairs ||
        cloth.report().selfEdgeCandidates != pairs || cloth.report().selfEdgeContacts != pairs)
        return false;
    for (unsigned i = 0; i < p.size(); i += 4) {
        const auto &q = cloth.positions();
        if (std::abs(.2f * q[i].z + .8f * q[i+1].z - .04f) > 1.e-6f)
            return false;
    }
    return true;
}

bool swept_capsules() {
    ClothSurface cloth;
    std::vector<Vec3> p{{10, 0, 0}, {11, 0, 0}, {10, 1, 0}, {}};
    std::vector<ClothSurface::Node> nodes;
    for (auto q : p)
        nodes.push_back({q, 1, .05f});
    const auto shape = [](float z) {
        return ClothSurface::Capsule{{0, -1, z}, {0, 1, z}, .2f};
    };
    // Both sampled poses are clear. The capsule crosses a stationary point
    // at t=(1-.25)/2, including when the interval is split across substeps.
    if (!cloth.bind(nodes, {0, 1, 2}) || !cloth.solve(0, p, {shape(-1)}, .05f, {}) ||
        !cloth.solve(.016, p, {shape(1)}, .05f, {}) || cloth.positions()[3].z != 0)
        return false;
    cloth.set_continuous_collision_enabled(true);
    for (double seconds : {.016, .05}) {
        cloth.reset();
        if (!cloth.solve(0, p, {shape(-1)}, .05f, {}) ||
            !cloth.solve(seconds, p, {shape(1)}, .05f, {}) ||
            !cloth.report().ccdCapsuleContacts ||
            std::abs(cloth.report().ccdFirstTime - .375f) > 2.e-5f ||
            std::abs(cloth.positions()[3].z - 1.25f) > 2.e-5f)
            return false;
    }
    // A travelling particle and a static capsule. The tangential coordinate
    // must survive the impact and a just-clear trajectory must stay clear.
    for (float x : {0.f, .251f}) {
        cloth.reset();
        p[3] = {x, 0, -1};
        if (!cloth.solve(0, p, {shape(0)}, .05f, {}))
            return false;
        p[3] = {x, .25f, 1};
        if (!cloth.solve(.016, p, {shape(0)}, .05f, {}))
            return false;
        if (x == 0) {
            if (cloth.report().ccdCapsuleContacts != 1 || cloth.positions()[3].y < .2f ||
                std::abs(cloth.positions()[3].z + .25f) > 2.e-5f)
                return false;
        } else if (cloth.report().ccdCapsuleContacts || cloth.positions()[3].z < .9f)
            return false;
    }
    // A changing sphere radius moves the contact time. Reset, seek and
    // rebind must each discard the previous shape trajectory.
    p[3] = {};
    const ClothSurface::Capsule start{{0, 0, -1}, {0, 0, -1}, .1f};
    const ClothSurface::Capsule end{{0, 0, 1}, {0, 0, 1}, .3f};
    cloth.reset();
    if (!cloth.solve(0, p, {start}, .05f, {}) || !cloth.solve(.016, p, {end}, .05f, {}) ||
        std::abs(cloth.report().ccdFirstTime - .85f / 2.2f) > 2.e-5f ||
        std::abs(cloth.positions()[3].z - 1.35f) > 2.e-5f)
        return false;
    return cloth.solve(.01, p, {start}, .05f, {}) && !cloth.report().ccdCandidates &&
           cloth.solve(.5, p, {end}, .05f, {}) && !cloth.report().ccdCandidates &&
           cloth.bind(nodes, {0, 1, 2}) && cloth.solve(.51, p, {start}, .05f, {}) &&
           !cloth.report().ccdCandidates && cloth.positions()[3].z == 0;
}

bool swept_self_contacts() {
    ClothSurface cloth;
    cloth.set_continuous_collision_enabled(true);
    cloth.set_self_collision_enabled(true);
    std::vector<Vec3> p{{0, 0, -1}, {2, 0, -1}, {0, 2, -1},
                        {.2f, .2f, 0}, {.4f, .2f, 0}, {.2f, .4f, 0}};
    std::vector<ClothSurface::Node> nodes;
    for (auto q : p)
        nodes.push_back({q, q.z == 0 ? 1.f : 0.f, .02f});
    if (!cloth.bind(nodes, {0, 1, 2, 3, 4, 5}) || !cloth.solve(0, p, {}, .1f, {}))
        return false;
    for (unsigned i = 0; i < 3; ++i)
        p[i].z = 1;
    if (!cloth.solve(.016, p, {}, .1f, {}) || cloth.report().ccdFaceContacts != 3 ||
        std::abs(cloth.report().ccdFirstTime - .48f) > 1.e-5f)
        return false;
    for (unsigned i = 0; i < 6; ++i)
        if (std::abs(cloth.positions()[i].z - (i < 3 ? 1.f : 1.04f)) > 1.e-5f)
            return false;
    // Only the interiors of two moving edges meet. Reverse the trajectory
    // and check the opposite normal, including an exactly zero margin.
    cloth.set_self_edge_collision_enabled(true);
    for (float thickness : {.02f, 0.f}) {
        p = {{-1, 0, 0}, {1, 0, 0}, {0, 0, 2}, {0, -1, -.5f}, {0, 1, -.5f}, {0, 0, -2.5f}};
        nodes.clear();
        for (auto q : p)
            nodes.push_back({q, q.z < 0 ? 0.f : 1.f, thickness});
        if (!cloth.bind(nodes, {0, 1, 2, 3, 4, 5}) || !cloth.solve(0, p, {}, .1f, {}))
            return false;
        for (unsigned i = 3; i < 6; ++i)
            p[i].z += 1;
        if (!cloth.solve(.016, p, {}, .1f, {}) || !cloth.report().ccdEdgeContacts ||
            cloth.report().ccdFaceContacts ||
            std::abs(cloth.report().ccdFirstTime - (.5f - 2 * thickness)) > 1.e-5f ||
            std::abs(cloth.positions()[0].z - (.5f + 2 * thickness)) > 1.e-5f)
            return false;
    }
    return true;
}

bool compressed_layers() {
    ClothSurface cloth;
    cloth.set_self_collision_enabled(true);
    std::vector<Vec3> p;
    std::vector<ClothSurface::Node> nodes;
    std::vector<std::uint32_t> tris;
    // Five overlapping panels at one quarter of their required spacing.
    // The bottom layer is immovable. Check the signed gaps independently,
    // so swapping layers cannot masquerade as convergence.
    for (unsigned layer = 0; layer < 5; ++layer) {
        for (auto pos : {Vec3{}, Vec3{1, 0, 0}, Vec3{0, 1, 0}}) {
            pos.z = layer * .005f;
            p.push_back(pos);
            nodes.push_back({pos, layer ? 1.f : 0.f, .01f});
            tris.push_back(static_cast<std::uint32_t>(tris.size()));
        }
    }
    if (!cloth.bind(nodes, tris) || !cloth.solve(0, p, {}, 1, {}) || cloth.report().layers.measured)
        return false;
    const auto baseline = cloth.positions();
    cloth.set_contact_refinement_enabled(true, 0);
    cloth.reset();
    if (!cloth.solve(0, p, {}, 1, {}) || cloth.report().layers.passes ||
        cloth.report().layers.depth < .01f || !cloth.report().layers.facePairs)
        return false;
    for (unsigned i = 0; i < p.size(); ++i)
        if (shinkou::math::Length(baseline[i] - cloth.positions()[i]) != 0)
            return false;
    cloth.set_contact_refinement_enabled(true);
    cloth.reset();
    if (!cloth.solve(0, p, {}, 1, {}))
        return false;
    const auto &r = cloth.report().layers;
    if (!r.converged() || !r.passes || r.passes > 24 || r.facePairs || r.depth > .01f * r.initialDepth)
        return false;
    float worst = 0;
    for (unsigned i = 0; i < p.size(); ++i) {
        if (i < 3 && cloth.positions()[i].z != 0)
            return false;
        if (i >= 3)
            worst = std::max(worst, .02f - (cloth.positions()[i].z - cloth.positions()[i-3].z));
    }
    if (std::abs(worst - r.depth) > 1.e-6f)
        return false;
    // Keep pushing the stack into the pins. A residual from the preceding
    // frame must not be reused as evidence of convergence in this frame.
    for (int frame = 1; frame <= 120; ++frame) {
        if (!cloth.solve(frame / 60., p, {}, 1, {0, 0, -9.8f}) || !r.converged())
            return false;
        for (unsigned i = 3; i < p.size(); ++i)
            if (cloth.positions()[i].z - cloth.positions()[i-3].z < .02f - r.tolerance - 1.e-6f)
                return false;
    }
    // The same sheets well apart need no extra projection passes.
    for (auto &v : p)
        v.z *= 10;
    cloth.reset();
    if (!cloth.solve(0, p, {}, 1, {}) || !r.converged() || r.passes)
        return false;

    // Two opposed spheres leave .01 for a point needing .02. Neither
    // unpadded shape is penetrated, but at least .005 of padding must be lost.
    cloth.set_self_collision_enabled(false);
    p = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    nodes.clear();
    for (auto v : p)
        nodes.push_back({v, 1, .01f});
    const std::vector<ClothSurface::Capsule> jaws{
        {{0, 0, -.1f}, {0, 0, -.1f}, .095f}, {{0, 0, .1f}, {0, 0, .1f}, .095f}};
    if (!cloth.bind(nodes, {0, 1, 2}) || !cloth.solve(0, p, jaws, 1, {}) ||
        r.converged() || !r.stalled || r.capsulePairs != 2 || r.passes >= 24 ||
        std::abs(r.depth - .005f) > 1.e-6f || std::abs(cloth.positions()[0].z) > 1.e-6f ||
        cloth.report().insideAfter)
        return false;
    cloth.set_contact_refinement_enabled(false);
    return cloth.solve(.016, p, jaws, 1, {}) && !r.measured;
}

bool swept_pinch() {
    ClothSurface cloth;
    cloth.set_continuous_collision_enabled(true);
    cloth.set_contact_refinement_enabled(true, 16);
    cloth.set_self_collision_enabled(true);
    std::vector<Vec3> p{{0, 0, -.5f}, {2, 0, -.5f}, {0, 2, -.5f},
                        {.2f, .2f, 0}, {.4f, .2f, 0}, {.2f, .4f, 0}};
    std::vector<ClothSurface::Node> nodes;
    for (auto v : p)
        nodes.push_back({v, v.z < 0 ? 0.f : 1.f, .02f});
    const std::vector<ClothSurface::Capsule> caps{{{.2f, .2f, .6f}, {.2f, .2f, .6f}, .05f}};
    if (!cloth.bind(nodes, {0, 1, 2, 3, 4, 5}) || !cloth.solve(0, p, caps, 1, {}))
        return false;
    for (unsigned i = 0; i < 3; ++i)
        p[i].z = .5f;
    if (!cloth.solve(.016, p, caps, 1, {}))
        return false;
    const auto &r = cloth.report().layers;
    // The swept layer needs z >= .54 while the capsule requires z <= .53.
    return cloth.report().ccdFaceContacts == 3 && !r.converged() && r.sweepPairs &&
           r.facePairs && r.capsulePairs && std::abs(r.depth - .005f) < 1.e-5f &&
           std::abs(cloth.positions()[3].z - .535f) < 1.e-5f;
}
} // namespace

int main(int argc,char **argv) {
    if (!compare_contacts(false) || !compare_contacts(true)) return 10;
    if (!tiny_contacts_and_alias()) return 11;
    if (!self_contact_weights()) return 12;
    if (!folded_strip()) return 13;
    if (!edge_contacts()) return 14;
    if (!swept_capsules()) return 15;
    if (!swept_self_contacts()) return 16;
    if (!compressed_layers()) return 17;
    if (!swept_pinch()) return 18;
    ClothSurface cloth;
    const std::vector<ClothSurface::Node> nodes{
        {{0,2,0},0,0},{{1,1,0},1,.01f},{{0,0,0},1,.01f},{{1,0,0},1,.01f}};
    const std::vector<unsigned> indices{0,1,2,2,1,3};
    auto bad = nodes;
    bad[0].rest.x=std::numeric_limits<float>::quiet_NaN();
    if (cloth.bind({}, {}) || cloth.bind(bad,indices) || cloth.bind(nodes,{0,1,5}) ||
        !cloth.bind(nodes,indices) || cloth.edges()!=5) return 1;
    std::vector<Vec3> p;
    for (auto n : nodes) p.push_back(n.rest);
    std::vector<ClothSurface::Capsule> caps{{{0,-1,0},{0,1,0},.32f},{{1,0,0},{1,0,0},.26f}};
    if (!cloth.solve(0,p,caps,.4f,{}) || cloth.report().insideBefore!=2 ||
        cloth.report().insideAfter || cloth.positions()[0].y!=2 ||
        std::abs(shinkou::math::Length(cloth.positions()[3]-p[3])-.27f)>1.e-5f) return 2;
    const auto rest = cloth.positions();
    if (!cloth.solve(0,p,caps,.4f,{}) || shinkou::math::Length(cloth.positions()[2]-rest[2])>1.e-5f)
        return 3;
    if (!cloth.solve(.016,p,{},.4f,{0,-9,0}) || cloth.positions()[3].y>=rest[3].y ||
        !cloth.solve(0,p,caps,.4f,{}) || shinkou::math::Length(cloth.positions()[3]-rest[3])>1.e-5f)
        return 4;
    if (cloth.solve(.05,{},caps,.4f,{}) || cloth.solve(.05,p,{{{},{},-1}},.4f,{})) return 5;
    p[0].x=std::numeric_limits<float>::infinity();
    if (cloth.solve(.1,p,caps,.4f,{})) return 6;
    // The second hip can push a node back into the first one. Verify the
    // sparse follow-up pass, including an elapsed-time discontinuity.
    const std::vector<ClothSurface::Capsule> hips{
        {{-.45f,0,0},{-.45f,0,0},.5f},{{.45f,0,0},{.45f,0,0},.5f}};
    p[0]=nodes[0].rest;
    p[2].z=.04f;
    if (!cloth.solve(.5,p,hips,.4f,{}) || cloth.report().insideBefore!=2 ||
        cloth.report().insideAfter || cloth.positions()[2].z<.21f) return 9;
    std::cout << "cloth vertex-face and edge-edge self contacts, folded strip, full-scan comparison, "
                 "aliased targets, tiny contacts, constraints, pins, "
                 "sphere, axial contact, overlapping capsules, seek, invalid inputs passed\n";
    if (argc<2 || std::string_view(argv[1])!="--bench") return 0;
    std::vector<ClothSurface::Node> grid;
    std::vector<unsigned> tris;
    p.clear();
    for (unsigned i=0; i<4096; ++i) {
        p.push_back({(int(i%64)-32)*.05f,(int(i/64)-32)*.05f,.19f});
        grid.push_back({p.back(),i>=4032 ? 0.f : 1.f,.01f});
        if (i>=64 && i%64) tris.insert(tris.end(),{i-65,i-64,i,i-65,i,i-1});
    }
    if (!cloth.bind(grid,tris)) return 7;
    auto begin=std::chrono::steady_clock::now();
    for (int i=0; i<120; ++i) {
        caps[0].a.x=.15f*std::sin(i*.1f);
        if (!cloth.solve(i/60.,p,caps,.35f,{0,-9,0})) return 8;
    }
    std::cout<<"4096 vertices, "<<cloth.edges()<<" edges, 120 steps, ms/step="
             <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count()/120
             <<" residual="<<cloth.report().insideAfter<<"\n";
}
