#include "../../src/physics/SimpleSweep.h"
#include <iostream>
#include <random>

namespace {
using namespace shinkou::physics;
using namespace shinkou::physics::simple;
using namespace shinkou::math;

#define CHECK(expr)                                                                          \
    do {                                                                                     \
        if (!(expr)) {                                                                       \
            std::cerr << "sweep check failed on line " << __LINE__ << " (" #expr ")\n";       \
            return false;                                                                    \
        }                                                                                    \
    } while (false)

bool cast(const Primitive &a, Vec3 da, const Primitive &b, Vec3 db, float time, Vec3 normal,
          float tolerance = 3.e-5f) {
    for (bool swap : {false, true}) {
        float t = -1;
        Contact hit;
        CHECK(sweep(swap ? b : a, swap ? db : da, swap ? a : b, swap ? da : db, t, hit));
        CHECK(t >= 0 && t <= 1 && std::abs(t - time) <= tolerance);
        CHECK(Length(hit.normal - (swap ? -normal : normal)) < tolerance);
        CHECK(Dot(hit.normal, swap ? da - db : db - da) < 0);
        CHECK(std::isfinite(Length(hit.point)));
        if (t > 0)
            CHECK(hit.depth == 0);
    }
    return true;
}

bool entries() {
    BodyDesc a, b;
    auto ball = ShapeDesc::sphere(.25f);
    auto wall = ShapeDesc::box({.00001f, 2, 2});
    auto rod = ShapeDesc::capsule(.25f, .5f);
    const Vec3 x{1, 0, 0};
    a.position = {-5000, 0, 0};
    CHECK(cast({a, ball}, x * 10000, {b, wall}, {}, .499975f, x, 1.e-7f));
    auto thin = ShapeDesc::box({.02f, .4f, .3f});
    CHECK(cast({a, thin}, x * 10000, {b, wall}, {}, .499998f, x, 1.e-7f));
    a.position.x = -2;
    b.position.x = 2;
    CHECK(cast({a, ball}, x * 4, {b, ball}, x * -3, .5f, x));
    CHECK(cast({a, rod}, x * 4, {b, rod}, x * -3, .5f, x));
    auto cross = rod;
    cross.localRotation = FromAxisAngle(x, Pi / 2);
    CHECK(cast({a, rod}, x * 4, {b, cross}, x * -3, .5f, x));
    float time;
    Contact hit;
    CHECK(sweep({a, ball}, {4, 1, 0}, {b, ball}, {-3, 1, 0}, time, hit));
    CHECK(Length(hit.point - Vec3{.25f, .5f, 0}) < 1.e-6f);
    b.position = {};
    a.position = {-2, 0, 0};
    CHECK(cast({a, ball}, x * 1.5f, {b, ball}, {}, 1, x));

    // Rotated, translated local shape. Approach along its thin face normal.
    wall.localPosition = {1, 2, 3};
    wall.localRotation = FromAxisAngle({1, 2, 3}, .8f);
    const auto n = Rotate(wall.localRotation, x);
    a.rotation = wall.localRotation;
    a.position = wall.localPosition - n * 3;
    CHECK(cast({a, thin}, n * 6, {b, wall}, {}, (3.f - .02f - .00001f) / 6, n));
    CHECK(cast({a, rod}, n * 6, {b, wall}, {}, (3.f - .25f - .00001f) / 6, n));
    ShapeDesc plane;
    plane.type = ShapeType::Plane;
    plane.planeNormal = {-1, 0, 0};
    plane.localPosition = wall.localPosition;
    plane.localRotation = wall.localRotation;
    CHECK(cast({a, rod}, n * 5, {b, plane}, -n, 2.75f / 6, n));
    CHECK(cast({a, thin}, n * 6, {b, plane}, {}, 2.98f / 6, n));
    return true;
}

bool rounded_features() {
    BodyDesc a, b;
    const auto box = ShapeDesc::box({1, 1, 1});
    auto rod = ShapeDesc::capsule(.25f, .5f);
    const auto ball = ShapeDesc::sphere(.25f);
    const Vec3 path{4, 0, 0};
    a.position = {-2, 1.65f, 0};
    CHECK(cast({a, rod}, path, {b, box}, {}, .2f, {.8f, -.6f, 0}));
    a.position = {-2, 1.15f, 0};
    CHECK(cast({a, ball}, path, {b, box}, {}, .2f, {.8f, -.6f, 0}));
    a.position = {-2, 1.65f, 1.12f};
    CHECK(cast({a, rod}, path, {b, box}, {}, .21f, {.64f, -.6f, -.48f}));
    a.position = {-2, 0, 1.15f};
    CHECK(cast({a, rod}, path, {b, box}, {}, .2f, {.8f, 0, -.6f}));
    float t;
    Contact hit;
    a.position = {-2, 1.7f, 1.2f};
    CHECK(!sweep({a, rod}, path, {b, box}, {}, t, hit));
    a.position = {-2, 1.75f, 0};
    CHECK(!sweep({a, rod}, path, {b, box}, {}, t, hit));
    a.position = {-2, .5f, 0};
    CHECK(!sweep({a, ball}, path, {b, ball}, {}, t, hit));
    a.position = {-3, 2, 0};
    CHECK(!sweep({a, box}, path, {b, box}, {}, t, hit));
    return true;
}

bool already_touching() {
    BodyDesc a, b;
    const Vec3 x{1, 0, 0};
    const auto sphere = ShapeDesc::sphere(.5f);
    const auto box = ShapeDesc::box({.5f, .5f, .5f});
    const auto cap = ShapeDesc::capsule(.5f, 1);
    for (auto left : {sphere, box, cap}) {
        for (auto right : {sphere, box, cap}) {
            for (float d : {1.f, .875f}) {
                a.position = {-d, 0, 0};
                CHECK(cast({a, left}, x, {b, right}, {}, 0, x));
                float t;
                Contact hit;
                CHECK(!sweep({a, left}, -x, {b, right}, {}, t, hit));
                CHECK(!sweep({a, left}, {0, 1, 0}, {b, right}, {}, t, hit));
                CHECK(!sweep({a, left}, x, {b, right}, x, t, hit));
                CHECK(!sweep({a, left}, x * std::numeric_limits<float>::infinity(), {b, right},
                             {}, t, hit));
            }
        }
    }
    // The sum of two float radii can round below their exact double sum.
    // A closing pair still starts on the outside face, not its far side.
    const auto small = ShapeDesc::sphere(.1f), large = ShapeDesc::sphere(.3f);
    a.position = {-.4f, 0, 0};
    CHECK(cast({a, large}, x, {b, small}, {}, 0, x));
    CHECK(cast({a, large}, x, {b, ShapeDesc::box({.1f, 1, 1})}, {}, 0, x));
    // A positive gap smaller than the discrete skin is still swept.
    a.position.x = -.40005f;
    CHECK(cast({a, large}, x * .0001f, {b, small}, {}, .5f, x, .001f));
    return true;
}

bool oriented_boxes() {
    // Independent overlap predicate and bisection from a separated pose
    // to coincident centers. Neither box shares the other's local frame.
    std::mt19937 rng(187);
    auto vector = [&] {
        return Vec3{float(rng() % 100), float(rng() % 100), float(rng() % 100)};
    };
    const auto left = ShapeDesc::box({.6f, .08f, .3f});
    const auto right = ShapeDesc::box({.13f, .75f, .22f});
    const Vec3 path{6, 1, 2};
    for (int k = 0; k < 96; ++k) {
        BodyDesc a, b;
        a.position = path * -.5f;
        a.rotation = FromAxisAngle(vector(), 1.6f);
        b.rotation = FromAxisAngle(vector(), -.9f);
        Obb x{{a.position, a.rotation, {1, 1, 1}}, left.halfExtents};
        Obb y{{b.position, b.rotation, {1, 1, 1}}, right.halfExtents};
        float low = 0, high = .5f;
        for (int i = 0; i < 24; ++i) {
            const float mid = (low + high) * .5f;
            x.transform.position = a.position + path * mid;
            if (Intersects(x, y))
                high = mid;
            else
                low = mid;
        }
        float t;
        Contact c;
        CHECK(sweep({a, left}, path, {b, right}, {}, t, c));
        CHECK(std::abs(t - high) < 1.e-5f);
        CHECK(cast({a, left}, path, {b, right}, {}, t, c.normal));
    }
    return true;
}

// Independent scalar reference. Minimize squared distance along the capsule
// axis and then along time, using convexity rather than feature enumeration.
bool reference() {
    std::mt19937 rng(10752);
    auto rand = [&] { return float(rng() % 2048) / 1024 - 1; };
    auto vector = [&] { return Vec3{rand(), rand(), rand()}; };
    auto minimize = [](auto f, float l, float h) {
        for (int j = 0; j < 32; ++j) {
            const float third = (h - l) / 3;
            if (f(l + third) < f(h - third))
                h -= third;
            else
                l += third;
        }
        return (l + h) * .5f;
    };
    int hits = 0, misses = 0;
    for (int k = 0; k < 240; ++k) {
        BodyDesc a, b;
        const auto rod = ShapeDesc::capsule(.25f, .8f);
        const auto other = k % 2 ? ShapeDesc::box({.6f, .25f, .45f})
                                 : ShapeDesc::capsule(.2f, .7f);
        a.position = {-3, rand() * 1.6f, rand() * 1.6f};
        a.rotation = FromAxisAngle(vector(), rand() * Pi);
        b.rotation = FromAxisAngle(vector(), rand() * Pi);
        const Vec3 path{6, rand(), rand()};
        const auto arm = Rotate(a.rotation, {0, rod.halfHeight, 0});
        const auto inverse = Conjugate(b.rotation);
        const float radius = rod.radius + (k % 2 ? 0.f : other.radius);
        auto gap = [&](float t) {
            auto distance2 = [&](float u) {
                auto p = Rotate(inverse, a.position + path * t + arm * u);
                if (k % 2) {
                    const auto h = other.halfExtents;
                    p -= ClosestPoint(Aabb{-h, h}, p);
                } else
                    p.y -= std::clamp(p.y, -other.halfHeight, other.halfHeight);
                return LengthSquared(p);
            };
            return distance2(minimize(distance2, -1, 1)) - radius * radius;
        };
        float low = 0, high = minimize(gap, 0, 1);
        const float minimum = gap(high);
        if (std::abs(minimum) < 1.e-5f)
            continue;
        float t;
        Contact c;
        const bool found = sweep({a, rod}, path, {b, other}, {}, t, c);
        CHECK(found == (minimum < 0));
        if (!found) {
            ++misses;
            continue;
        }
        ++hits;
        for (int i = 0; i < 24; ++i) {
            const float mid = (low + high) * .5f;
            if (gap(mid) > 0)
                low = mid;
            else
                high = mid;
        }
        CHECK(std::abs(t - high) < 1.e-5f);
        CHECK(cast({a, rod}, path, {b, other}, {}, t, c.normal));
    }
    return hits > 40 && misses > 40;
}
} // namespace

int main() {
    if (!entries() || !rounded_features() || !already_touching() || !oriented_boxes() ||
        !reference())
        return 1;
    std::cout << "simple sweep tests passed\n";
}
