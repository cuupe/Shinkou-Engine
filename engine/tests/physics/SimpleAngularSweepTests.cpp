#include "../../src/physics/SimpleAngularSweep.h"
#include <iostream>
#include <random>

namespace {
using namespace shinkou::math;
using namespace shinkou::physics;
using namespace shinkou::physics::simple;

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << __func__ << " line " << __LINE__ << " failed: " #expr "\n";               \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

constexpr Vec3 z{0, 0, 1};

struct Fixture {
    ShapeDesc shape;
    BodyDesc body;
    AngularMotion motion;

    Fixture(ShapeDesc s, Vec3 center, Vec3 turn = {}) : shape(s) {
        body.position = center;
        motion.turn = turn;
    }
    // Reference trajectory constructed in the public transform API.
    Primitive at(float t = 0) const {
        auto d = body;
        const auto q = FromAxisAngle(motion.turn, t * Length(motion.turn));
        d.rotation = q * d.rotation;
        d.position = motion.pivot + t * motion.delta + Rotate(q, d.position - motion.pivot);
        return Primitive(d, shape);
    }
};

bool hit(const Fixture &a, const Fixture &b, float expected, Contact &c) {
    float t = -1, u = -1;
    Contact back;
    CHECK(angular_trace(a.at(), a.motion, b.at(), b.motion, t, c) == AngularResult::Hit);
    CHECK(angular_trace(b.at(), b.motion, a.at(), a.motion, u, back) == AngularResult::Hit);
    CHECK(t >= 0 && t <= 1 && std::abs(t - expected) < 2.e-6f && std::abs(t - u) < 1.e-6f);
    CHECK(std::abs(Length(c.normal) - 1) < 1.e-6f);
    CHECK(Dot(c.normal, back.normal) < -.99999f && Length(c.point - back.point) < 2.e-5f);
    return true;
}

bool miss(const Fixture &a, const Fixture &b) {
    float t;
    Contact c;
    return angular_trace(a.at(), a.motion, b.at(), b.motion, t, c) == AngularResult::Miss &&
           angular_trace(b.at(), b.motion, a.at(), a.motion, t, c) == AngularResult::Miss;
}

bool rods() {
    // A full revolution ends clear. The target is too narrow to rely on
    // regularly spaced orientation samples, particularly at eight turns.
    Fixture rod(ShapeDesc::box({2, .0002f, .05f}), {});
    Fixture pin(ShapeDesc::sphere(.0001f), {0, 1.7f, 0});
    Fixture post(ShapeDesc::box({.001f, .001f, .02f}), pin.body.position);
    Contact c;
    for (float angle : {Pi / 2, 2 * Pi, 16 * Pi}) {
        rod.motion.turn = z * angle;
        const auto theta = std::acos(.0003f / 1.7f);
        CHECK(hit(rod, pin, theta / angle, c));
        CHECK(c.normal.x < -.999f);
        CHECK(Length(c.point + c.normal * pin.shape.radius - pin.body.position) < 2.e-6f);
        const auto corner =
            std::acos(.0002f / std::hypot(.001f, 1.699f)) - std::atan2(.001f, 1.699f);
        CHECK(hit(rod, post, corner / angle, c));
        CHECK(std::abs(c.point.x - .001f) < 2.e-6f && std::abs(c.point.z) < 2.e-6f);
    }
    Fixture capsule(ShapeDesc::capsule(.03f, 1.8f), {}, -z * Pi);
    Fixture ball(ShapeDesc::sphere(.07f), {1.6f, 0, 0});
    CHECK(hit(capsule, ball, std::acos(.1f / 1.6f) / Pi, c));
    CHECK(c.normal.y < -.99f && Length(c.point + .07f * c.normal - ball.body.position) < 1.e-5f);
    // At the shared corner X closes, but Y opens. A single face normal
    // would incorrectly stop the rotation at time zero.
    const auto box = ShapeDesc::box({.5f, .5f, .5f});
    CHECK(miss(Fixture(box, {}, -.1f * z), Fixture(box, {1, 1, 0})));
    // Pathological angular travel must terminate without certifying an
    // unexamined interval as clear or reporting a fabricated contact.
    rod.motion.turn = z * 50000.f;
    pin.body.position.y = 2.05f;
    float fraction = -1;
    CHECK(angular_trace(rod.at(), rod.motion, pin.at(), pin.motion, fraction, c) ==
          AngularResult::Inconclusive);
    CHECK(fraction == -1);
    return true;
}

bool planes() {
    ShapeDesc shape;
    shape.type = ShapeType::Plane;
    Fixture floor(shape, {});
    Fixture rod(ShapeDesc::box({2, .05f, .1f}), {0, 1.3f, 0}, z * Pi);
    rod.motion.pivot = rod.body.position;
    const auto theta = std::asin(1.3f / std::hypot(2.f, .05f)) - std::atan2(.05f, 2.f);
    Contact c;
    CHECK(hit(rod, floor, theta / Pi, c));
    CHECK(c.normal.y < -.999f && c.point.x < -1 && std::abs(c.point.y) < 1.e-6f);
    rod.shape.halfExtents = {1, .75f, .1f};
    rod.motion.pivot.y = rod.body.position.y = 1.25f;
    CHECK(miss(rod, floor)); // support reaches exactly 1.25, then recedes
    rod.motion.pivot.y = rod.body.position.y = .75f;
    rod.motion.turn = {0, 10, 0};
    rod.motion.delta.x = 10;
    CHECK(miss(rod, floor)); // persistent sliding contact
    Fixture orbit(ShapeDesc::sphere(.125f), {1, 0, 0}, 2 * Pi * z);
    CHECK(hit(orbit, floor, (Pi - std::asin(.125f)) / (2 * Pi), c));
    floor.motion.turn = z * Pi;
    Fixture ball(ShapeDesc::sphere(.125f), {2, 1, 0});
    CHECK(hit(floor, ball, (std::acos(.125f / std::sqrt(5.f)) - std::atan2(2.f, 1.f)) / Pi, c));
    CHECK(Length(c.point + .125f * c.normal - ball.body.position) < 1.e-5f);
    return true;
}

bool orbits() {
    const auto sphere = ShapeDesc::sphere(.125f);
    Fixture a(sphere, {2, 0, 0}, z * (2 * Pi)), b(sphere, {0, 2.25f, 0});
    Contact c;
    CHECK(miss(a, b)); // external tangency
    b.body.position.y = 2;
    b.motion.turn = -z * Pi;
    a.motion.delta = b.motion.delta = {4, -2, 1};
    const float time = (Pi / 2 - 2 * std::asin(.25f / 4)) / (3 * Pi);
    CHECK(hit(a, b, time, c));
    CHECK(Length(c.point - .5f * (a.at(time).center + b.at(time).center)) < 2.e-5f);

    // The second body moves into the orbit after one full revolution.
    a.motion = {{}, {}, z * (4 * Pi)};
    b.body.position.z = 1.125f;
    b.motion = {{}, {0, 0, -2}, {}};
    float lo = .55f, hi = .625f;
    for (int i = 0; i < 24; ++i) {
        const auto t = (lo + hi) * .5f;
        if (Length(a.at(t).center - b.at(t).center) < .25f)
            hi = t;
        else
            lo = t;
    }
    CHECK(hit(a, b, hi, c));

    // Initially separating, then returning from the opposite side.
    a.body.position.x = 1;
    a.motion.turn = z * (2 * Pi);
    b = Fixture(sphere, {1, -.25f, 0});
    CHECK(hit(a, b, 1 - std::atan(.25f) / Pi, c));
    b.body.position.y = -.2f;
    const float arc = std::acos((2.04f - .25f * .25f) / (2 * std::sqrt(1.04f)));
    CHECK(hit(a, b, 1 - (std::atan(.2f) + arc) / (2 * Pi), c));
    b.body.position.y = .25f;
    CHECK(hit(a, b, 0, c));
    a.motion.turn = -z;
    b.body.position.y = .24f;
    CHECK(miss(a, b));
    a.motion.turn = {};
    CHECK(miss(a, b));
    return true;
}

bool sampled_reference() {
    std::mt19937 rng(19471);
    std::uniform_real_distribution<float> random(-1.f, 1.f);
    auto vec = [&] { return Vec3{random(rng), random(rng), random(rng)}; };
    auto fixture = [&](unsigned kind) {
        ShapeDesc s;
        s.type = ShapeType(kind);
        s.halfExtents = {.45f, .12f, .28f};
        s.radius = .21f;
        s.halfHeight = .52f;
        s.localPosition = .2f * vec();
        s.localRotation = FromAxisAngle(vec(), Pi * random(rng));
        Fixture f(s, vec(), 4 * vec());
        f.body.rotation = FromAxisAngle(vec(), Pi * random(rng));
        f.motion.pivot = f.body.position + .4f * vec();
        f.motion.delta = vec();
        return f;
    };
    unsigned entries = 0;
    for (unsigned k = 0; k < 480; ++k) {
        const auto a = fixture(k % 3), b = fixture((k / 3) % 4);
        Contact c;
        if (collide(a.at(), b.at(), c))
            continue;
        float t = 1;
        const bool found =
            angular_trace(a.at(), a.motion, b.at(), b.motion, t, c) == AngularResult::Hit;
        if (found) {
            CHECK(t > 0 && t <= 1 && collide(a.at(t), b.at(t), c));
            CHECK(c.depth < 1.e-5f);
            ++entries;
        }
        // Independent discrete poses bound the first positive penetration
        // from above. A thin entry can occur between any two samples.
        for (int i = 1; i <= 512; ++i) {
            const float sample = i / 512.f;
            if (found && sample >= t)
                break;
            CHECK(!collide(a.at(sample), b.at(sample), c) || c.depth < 1.e-5f);
        }
    }
    CHECK(entries > 40);
    return true;
}
} // namespace

int main() {
    if (!rods() || !planes() || !orbits() || !sampled_reference())
        return 1;
    std::cout << "Angular sweep tests passed\n";
    return 0;
}
