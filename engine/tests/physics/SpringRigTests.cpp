#include "shinkou/physics/SpringRig.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <iterator>
#include <limits>
#include <numeric>
#include <random>

namespace {
using namespace shinkou::math;
using namespace shinkou::physics;

bool moved_bounds() {
    // A pushes C past both D and E on a separate layer. The B,D,E chain
    // behind C must see two complete sweeps, despite C's new lower bound.
    SpringRig rig({0, 0, 0});
    auto sphere = [&](float y, float radius, unsigned layer, bool anchor) {
        BodyDesc b;
        b.kinematic = anchor;
        b.position.y = y;
        b.filter = {layer, layer};
        b.shapes = {ShapeDesc::sphere(radius)};
        b.shapes.front().material = {0, 0, 0};
        return rig.add_body(b);
    };
    if (!sphere(0, 1, 1, true) || !sphere(.3f, .1f, 2, true) || !sphere(.45f, .2f, 1, false) ||
        !sphere(.48f, .1f, 2, false) || !sphere(.695f, .1f, 2, false))
        return false;
    rig.step();
    return std::abs(rig.state(4).position.y - .69875f) < 1.e-6f;
}

bool compare_sweeps() {
    // Compare many overlapping spheres with an exhaustive Gauss-Seidel
    // reference in the same contact order. Shuffle and change axes between
    // steps so sorting cannot assume a coherent previous frame.
    constexpr int count = 97;
    std::array<Vec3, count> p;
    std::array<float, count> radius;
    std::array<int, count> index;
    std::iota(index.begin(), index.end(), 0);
    std::mt19937 random(12345);
    SpringRig rig({0, 0, 0});
    for (int i = 0; i < count; ++i) {
        radius[i] = .08f + .01f * float(i % 5);
        BodyDesc b;
        b.shapes = {ShapeDesc::sphere(radius[i])};
        b.shapes.front().material = {0, 0, 0};
        if (!rig.add_body(b))
            return false;
    }
    for (int trial = 0; trial < 18; ++trial) {
        const int axis = trial % 3;
        for (int i = 0; i < count; ++i) {
            for (int k = 0; k < 3; ++k)
                p[i][k] = float(random() % 4096) / 4096.f * (k == axis ? 3.f : .4f);
            rig.teleport(i, p[i], {});
        }
        rig.step();
        unsigned contacts = 0;
        for (int pass = 0; pass < 2; ++pass) {
            std::sort(index.begin(), index.end(), [&](int i, int j) {
                const float a = p[i][axis] - radius[i], b = p[j][axis] - radius[j];
                return a == b ? i < j : a < b;
            });
            for (int a = 0; a < count; ++a) {
                for (int b = a + 1; b < count; ++b) {
                    const int i = index[a], j = index[b];
                    const auto delta = p[j] - p[i];
                    const float sum = radius[i] + radius[j], d2 = LengthSquared(delta);
                    if (d2 >= sum * sum)
                        continue;
                    ++contacts;
                    const float d = std::sqrt(d2);
                    const auto push = (delta / d) * (sum - d) * .5f;
                    p[i] -= push;
                    p[j] += push;
                }
            }
        }
        if (contacts != rig.contacts())
            return false;
        for (int i = 0; i < count; ++i)
            if (!(Length(rig.state(i).position - p[i]) < 1.e-5f))
                return false;
    }
    return true;
}

bool capsule_axes() {
    // Two skew rods meet away from both centers. Changing the unit of
    // length must not make the short case look like parallel segments.
    for (float scale : {.000008f, .001f, 1.f, 10.f}) {
        SpringRig rig({0, 0, 0});
        BodyDesc b;
        b.shapes = {ShapeDesc::capsule(.2f * scale, 3.f * scale)};
        b.kinematic = true;
        if (!rig.add_body(b))
            return false;
        b.kinematic = false;
        b.shapes[0].localRotation = FromAxisAngle({0, 0, 1}, -.25f * Pi);
        b.position = Vec3{1, 1, .1f} * scale;
        if (!rig.add_body(b))
            return false;
        rig.step();
        if (!rig.contacts() || !(std::abs(rig.state(1).position.z / scale - .4f) < 1.e-5f))
            return false;
    }
    // Fully coincident rods must separate perpendicular to their long axis.
    SpringRig rig({0, 0, 0});
    BodyDesc b;
    b.shapes = {ShapeDesc::box({2, .1f, .1f})};
    if (!rig.add_body(b) || !rig.add_body(b))
        return false;
    rig.step();
    const auto d = rig.state(1).position - rig.state(0).position;
    if (!(std::abs(d.x) < 1.e-6f && std::abs(Length(d) - .2f) < 1.e-6f))
        return false;

    SpringRig spheres({0, 0, 0});
    b.shapes = {ShapeDesc::sphere(.2f)};
    b.kinematic = true;
    if (!spheres.add_body(b))
        return false;
    b.kinematic = false;
    b.position.y = SpringRig::stepSeconds;
    b.velocity.y = -1.f;
    if (!spheres.add_body(b))
        return false;
    spheres.step();
    return spheres.state(1).position.y >= .4f;
}

bool inputs() {
    SpringRig rig({0, 0, 0});
    BodyDesc b;
    b.shapes = {ShapeDesc::sphere(.2f)};
    b.shapes[0].localPosition.x = .1f;
    if (rig.add_body(b))
        return false;
    b.shapes[0].localPosition = {};
    b.kinematic = true;
    if (!rig.add_body(b))
        return false;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    b.kinematic = false;
    b.velocity = {1, 0, 0};
    b.linearDamping = nan;
    b.shapes[0].simulationEnabled = false;
    if (!rig.add_body(b))
        return false;
    b.shapes[0].simulationEnabled = true;
    b.shapes[0].filter.mask = 0;
    if (!rig.add_body(b))
        return false;
    SpringJoint j;
    j.b = 1;
    j.angularSpring.x = nan;
    if (rig.add_joint(j) || rig.joints())
        return false;
    rig.teleport(1, {nan, 0, 0}, {});
    rig.drive(2, {3, 0, 0}, {nan, 0, 0, 1}, 5, 3);
    rig.step();
    return !rig.contacts() && std::abs(rig.state(1).position.x - SpringRig::stepSeconds) < 1.e-6f &&
           rig.state(1).linearVelocity.x > .99f && rig.state(2).position.x == rig.state(1).position.x;
}

bool drive_mass() {
    // Drive frequencies specify accelerations, independent of the body's
    // mass. Exercise both the rig's lower mass limit and tiny inverse mass.
    SpringRig rig({0, 0, 0});
    BodyDesc b;
    b.filter.mask = 0;
    b.shapes = {ShapeDesc::sphere(.1f)};
    constexpr float masses[] = {1.f, .001f, .0001f, 0.f, 1.e7f};
    for (float mass : masses) {
        b.mass = mass;
        if (!rig.add_body(b))
            return false;
    }
    for (std::size_t i = 0; i < std::size(masses); ++i)
        rig.drive(i, {1, 0, 0}, FromAxisAngle({0, 0, 1}, .5f), 1, 2);
    rig.step();
    const auto &reference = rig.state(0);
    if (!(reference.position.x > 0 && reference.rotation.z > 0))
        return false;
    for (std::size_t i = 1; i < std::size(masses); ++i) {
        const auto &s = rig.state(i);
        if (!(Length(s.position - reference.position) < 1.e-6f &&
              LengthSquared(s.rotation - reference.rotation) < 1.e-12f))
            return false;
    }
    return true;
}
} // namespace

int main() {
    if (!moved_bounds()) return 1;
    if (!compare_sweeps()) return 2;
    if (!capsule_axes()) return 3;
    if (!inputs()) return 4;
    if (!drive_mass()) return 5;
    std::cout << "spring rig tests passed\n";
    return 0;
}
