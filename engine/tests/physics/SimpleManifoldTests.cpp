#include "../../src/physics/SimpleManifold.h"
#include <iostream>
#include <random>

namespace {
using namespace shinkou::math;
using namespace shinkou::physics;
using namespace shinkou::physics::simple;

#define CHECK(expr)                                                                               \
    do {                                                                                          \
        if (!(expr)) {                                                                            \
            std::cerr << __func__ << " line " << __LINE__ << " failed: " #expr "\n";              \
            return false;                                                                         \
        }                                                                                         \
    } while (false)

// Independent surface residual in each shape's local frame.
float residual(const Primitive &s, Vec3 point) {
    auto p = Rotate(Conjugate(s.rotation), point - s.center);
    if (s.shape.type == ShapeType::Plane)
        return std::abs(Dot(p, s.shape.planeNormal));
    if (s.shape.type == ShapeType::Box) {
        const auto d = absolute(p) - s.shape.halfExtents;
        return std::abs(std::max({d.x, d.y, d.z}));
    }
    if (s.shape.type == ShapeType::Capsule)
        p.y -= std::clamp(p.y, -s.shape.halfHeight, s.shape.halfHeight);
    return std::abs(Length(p) - s.shape.radius);
}

bool witnesses(const Primitive &a, const Primitive &b, const Contact &base, const Manifold &m) {
    CHECK(m.count && m.count <= 4);
    for (unsigned i = 0; i < m.count; ++i) {
        const auto &p = m.points[i];
        const auto offset = p.normal * (.5f * p.depth);
        CHECK(p.depth >= 0 && p.depth <= base.depth + skin);
        CHECK(LengthSquared(p.normal - base.normal) == 0);
        CHECK(residual(a, p.point + offset) <= 1.1f * skin);
        CHECK(residual(b, p.point - offset) <= 1.1f * skin);
        for (unsigned j = 0; j < i; ++j)
            CHECK(LengthSquared(p.point - m.points[j].point) > 0);
    }
    return true;
}

bool check(const Primitive &a, const Primitive &b, unsigned expected, Manifold &result) {
    Contact c;
    CHECK(collide(a, b, c));
    result = manifold(a, b, c);
    CHECK(result.count == expected && witnesses(a, b, c, result));
    CHECK(collide(b, a, c));
    const auto reverse = manifold(b, a, c);
    CHECK(reverse.count == expected && witnesses(b, a, c, reverse));
    CHECK(Dot(reverse.points[0].normal, result.points[0].normal) < -.9999f);
    return true;
}

bool faces_and_edges() {
    BodyDesc a, b;
    const auto cube = ShapeDesc::box({1, 1, 1});
    Manifold m;
    b.position = {.5f, 1.8f, -.25f};
    CHECK(check({a, cube}, {b, cube}, 4, m));
    for (unsigned i = 0; i < m.count; ++i) {
        const auto &c = m.points[i];
        CHECK(std::abs(c.point.y - .9f) < 1.e-6f && std::abs(c.depth - .2f) < 1.e-6f);
        CHECK(c.point.x == -.5f || c.point.x == 1);
        CHECK(c.point.z == -1 || c.point.z == .75f);
    }
    b.position = {2, 2, 0};
    CHECK(check({a, cube}, {b, cube}, 2, m));
    b.position.z = 2;
    CHECK(check({a, cube}, {b, cube}, 1, m));
    b.position = {0, 2 + .5f * skin, 0};
    CHECK(check({a, cube}, {b, cube}, 4, m) && m.points[0].depth == 0);

    // Clipping the two squares gives an octagon. Retain a wide quadrilateral
    // with stable cyclic correspondence during a small normal displacement.
    b.position = {0, 1.95f, 0};
    b.rotation = FromAxisAngle({0, 1, 0}, Pi / 4);
    CHECK(check({a, cube}, {b, cube}, 4, m));
    const auto u = m.points[2].point - m.points[0].point;
    const auto v = m.points[3].point - m.points[1].point;
    CHECK(.5f * std::abs(Cross(u, v).y) > 2.3f);
    b.position.y += .0001f;
    Manifold next;
    CHECK(check({a, cube}, {b, cube}, 4, next));
    for (unsigned i = 0; i < m.count; ++i)
        CHECK(Length(m.points[i].point - next.points[i].point) < .0001f);
    b.rotation = {};
    CHECK(check({a, cube}, {b, cube}, 4, m));
    for (float yaw : {-.0001f, .0001f}) {
        b.rotation = FromAxisAngle({0, 1, 0}, yaw);
        CHECK(check({a, cube}, {b, cube}, 4, next));
        for (unsigned i = 0; i < m.count; ++i)
            CHECK(Length(m.points[i].point - next.points[i].point) < .0002f);
    }

    // Neither face normal is vertical. The connector between the two
    // supporting edges is vertical, at the X of B's edge and Z of A's.
    const auto left = ShapeDesc::box({1, .1f, .2f}), right = ShapeDesc::box({.1f, .15f, 2});
    a.rotation = FromAxisAngle({1, 0, 0}, .3f);
    b.rotation = FromAxisAngle({0, 0, 1}, .4f);
    const auto pa = Rotate(a.rotation, {0, .1f, -.2f});
    const auto pb = Rotate(b.rotation, {-.1f, -.15f, 0});
    b.position = {.3f, pa.y - pb.y - .02f, .5f};
    CHECK(check({a, left}, {b, right}, 1, m));
    CHECK(Length(m.points[0].point - Vec3{.3f + pb.x, pa.y - .01f, pa.z}) < 1.e-5f);
    return true;
}

bool supports() {
    BodyDesc a, b;
    ShapeDesc plane;
    plane.type = ShapeType::Plane;
    const auto box = ShapeDesc::box({1, 1, 1});
    const auto rod = ShapeDesc::capsule(.25f, 1);
    Manifold m;
    b.position.y = .9f;
    CHECK(check({a, plane}, {b, box}, 4, m));
    b.rotation = FromAxisAngle({0, 0, 1}, .1f);
    b.position.y = std::cos(.1f) + std::sin(.1f) - .01f;
    CHECK(check({a, plane}, {b, box}, 2, m));
    b.rotation = FromAxisAngle({0, 0, 1}, Pi / 2);
    b.position.y = .23f;
    CHECK(check({a, plane}, {b, rod}, 2, m));
    b.rotation = {};
    b.position.y = 1.2f;
    CHECK(check({a, plane}, {b, rod}, 1, m));
    b.position = {.45f, .5f, 0};
    CHECK(check({a, rod}, {b, rod}, 2, m));
    CHECK(m.points[0].point.y == -.5f && m.points[1].point.y == 1);
    b.position.x = 1.2f;
    CHECK(check({a, box}, {b, rod}, 2, m));
    CHECK(m.points[0].point.y == -.5f && m.points[1].point.y == 1);
    b.position = {.85f, 0, 0};
    b.rotation = FromAxisAngle({0, 0, 1}, .7f);
    CHECK(check({a, box}, {b, rod}, 1, m)); // axis enters the box
    return true;
}

bool random_witnesses() {
    std::mt19937 rng(4321);
    auto f = [&] { return float(rng() % 4096) / 2048.f - 1; };
    auto vec = [&] { return Vec3{f(), f(), f()}; };
    unsigned hits = 0;
    for (unsigned k = 0; k < 6000; ++k) {
        BodyDesc a, b;
        a.position = vec();
        b.position = a.position + vec() * 1.25f;
        a.rotation = FromAxisAngle(vec(), f() * Pi);
        b.rotation = FromAxisAngle(vec(), f() * Pi);
        auto s = ShapeDesc::box(absolute(vec()) + Vec3{.01f, .01f, .01f});
        auto t = ShapeDesc::box(absolute(vec()) + Vec3{.01f, .01f, .01f});
        if (k % 5 == 1)
            t = ShapeDesc::sphere(.25f);
        if (k % 5 == 2 || k % 5 == 4)
            t = ShapeDesc::capsule(.25f, .8f);
        if (k % 5 >= 3)
            s.type = ShapeType::Plane;
        Primitive left(a, s), right(b, t);
        Contact c;
        if (collide(left, right, c)) {
            ++hits;
            CHECK(witnesses(left, right, c, manifold(left, right, c)));
        }
    }
    return hits > 2500;
}
} // namespace

int main() {
    if (!faces_and_edges() || !supports() || !random_witnesses())
        return 1;
    std::cout << "simple contact manifold tests passed\n";
}
