#pragma once

#include "shinkou/components/SpriteComponents.h"
#include <algorithm>
#include <cmath>

namespace shinkou::components::particle_detail {
using Emitter = ParticleEmitter2DComponent;
using Particle = Emitter::Particle;
using math::Vec2;

inline bool valid(Vec2 v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y);
}

inline std::uint32_t hash(std::uint32_t n) noexcept {
    n = (n ^ (n >> 16)) * 0x7feb352du;
    n = (n ^ (n >> 15)) * 0x846ca68bu;
    return n ^ (n >> 16);
}

inline float symmetric(std::uint32_t word) noexcept {
    return float(hash(word) >> 8) / 8388608.f - 1.f;
}

inline Vec2 direction(float angle) noexcept {
    return {std::cos(angle), std::sin(angle)};
}

struct Spawner {
    const Emitter &e;
    std::uint32_t &sequence;
    static constexpr float radians = math::Pi / 180.f;

    bool ready() const noexcept {
        return valid(e.velocity) && valid(e.origin) && valid(e.shapeSize) &&
               std::isfinite(e.spread) && e.lifetime > 0 && std::isfinite(e.lifetime) &&
               std::isfinite(e.radius) && std::isfinite(e.radialSpeed) &&
               std::isfinite(e.coneDegrees) && std::isfinite(e.speedVariation) &&
               std::isfinite(e.lifetimeVariation) && std::isfinite(e.sizeVariation) &&
               std::isfinite(e.rotationDegrees) && std::isfinite(e.rotationSpread) &&
               std::isfinite(e.spinDegrees) && std::isfinite(e.spinSpread);
    }

    Particle next() const noexcept {
        // Keep the original two draws per particle. Optional channels use
        // independent hashes so enabling animation cannot change trajectories.
        const auto draw = [&] { return symmetric(e.seed + ++sequence * 0x9e3779b9u); };
        Particle p;
        p.velocity = e.velocity + Vec2{draw(), draw()} * e.spread;
        const auto channel = e.seed + sequence * 0x9e3779b9u;
        const auto rnd = [channel](unsigned i) { return symmetric(channel + i * 0x85ebca6bu); };
        const auto scale = [&](float variation, unsigned i) {
            return 1.f + std::clamp(variation, 0.f, 1.f) * rnd(i);
        };
        Vec2 offset{};
        switch (e.shape) {
        case Emitter::Shape::Box:
            offset = Vec2{rnd(1), rnd(2)} * e.shapeSize * .5f;
            break;
        case Emitter::Shape::Line:
            offset = e.shapeSize * (.5f * rnd(1));
            break;
        case Emitter::Shape::Disk:
        case Emitter::Shape::Ring: {
            const auto r = e.shape == Emitter::Shape::Ring ? 1.f : std::sqrt(.5f + .5f * rnd(2));
            offset = direction(math::Pi * rnd(1)) * (r * std::max(0.f, e.radius));
            break;
        }
        default:
            break;
        }
        p.position = e.origin + offset;
        if (e.radialSpeed != 0) {
            const auto length = math::Length(offset);
            const auto axis = length > math::Epsilon ? offset / length : direction(math::Pi * rnd(1));
            p.velocity += axis * e.radialSpeed;
        }
        if (e.coneDegrees > 0) {
            const auto d = direction(.5f * radians * std::min(360.f, e.coneDegrees) * rnd(3));
            p.velocity = {p.velocity.x*d.x - p.velocity.y*d.y,
                          p.velocity.x*d.y + p.velocity.y*d.x};
        }
        if (e.speedVariation > 0) p.velocity *= scale(e.speedVariation, 4);
        if (e.sizeVariation > 0) p.sizeScale = scale(e.sizeVariation, 5);
        if (e.lifetimeVariation > 0) p.lifetimeScale = std::max(.0001f, scale(e.lifetimeVariation, 6));
        p.rotation = radians * e.rotationDegrees;
        if (e.rotationSpread > 0) p.rotation += radians * e.rotationSpread * rnd(7);
        p.spin = radians * e.spinDegrees;
        if (e.spinSpread > 0) p.spin += radians * e.spinSpread * rnd(8);
        if (e.randomStartFrame && e.frameCount)
            p.frameOffset = hash(channel + 9u * 0x85ebca6bu) % e.frameCount;
        return p;
    }
};

// Exact constant acceleration with linear drag. Compute these coefficients
// once per frame for the whole live set. New births have individual ages.
struct Step {
    float time, velocityDecay{1}, travel, accelerationTravel{};
    Step(float dt, float drag) noexcept : time(dt), travel(dt) {
        if (!(drag > 0)) return;
        const double x = double(drag) * dt;
        const double response = -std::expm1(-x) / drag;
        velocityDecay = float(std::exp(-x));
        travel = float(response);
        accelerationTravel = float(x < 1.e-4 ? double(dt)*dt*(.5 - x/6 + x*x/24)
                                              : (dt - response) / drag);
    }
};

struct Motion {
    const Emitter &e;
    Vec2 acceleration, lo, hi;
    bool field, walls;

    explicit Motion(const Emitter &emitter) noexcept : e(emitter) {
        acceleration = e.gravity + e.wind;
        field = e.radialForce != 0 || e.tangentialForce != 0;
        const Vec2 r{e.collisionRadius, e.collisionRadius};
        lo = e.boundsMin + r;
        hi = e.boundsMax - r;
        walls = e.collision != Emitter::Collision::None && valid(lo) && valid(hi) &&
                lo.x < hi.x && lo.y < hi.y && e.collisionRadius >= 0 &&
                std::isfinite(e.friction) && std::isfinite(e.restitution);
    }

    bool ready() const noexcept {
        return e.lifetime > 0 && std::isfinite(e.lifetime) && valid(acceleration) &&
               std::isfinite(e.drag) && e.drag >= 0 &&
               (!field || (valid(e.forceCenter) && std::isfinite(e.radialForce) &&
                           std::isfinite(e.tangentialForce) && std::isfinite(e.forceRadius)));
    }

    void collide(float &position, float &normal, float &tangent, float a, float b) const noexcept {
        if (position >= a && position <= b && !(position == a && normal < 0) &&
            !(position == b && normal > 0)) return;
        bool upper = position >= b;
        const double width = double(b) - a;
        const double over = upper ? double(position) - b : double(a) - position;
        const double bounce = e.collision == Emitter::Collision::Clamp
                                  ? 0. : std::clamp(double(e.restitution), 0., 1.);
        double distance = over * bounce, damping = bounce, hits = 1;
        // Fold the endpoint of the step's chord. Extra crossings for a
        // lossy bounce form a geometric series in the original travel.
        if (distance >= width && bounce == 1) {
            hits += std::floor(distance / width);
            distance = std::fmod(distance, 2 * width);
            if (distance >= width) {
                upper = !upper;
                distance -= width;
            }
        } else if (distance >= width) {
            const auto extra = std::floor(std::log1p(over / width * (1 - bounce)) /
                                          -std::log(bounce));
            const auto factor = std::pow(bounce, extra);
            distance = bounce * (factor * over - (1 - factor) * width / (1 - bounce));
            damping *= factor;
            hits += extra;
            if (std::fmod(extra, 2.) != 0) upper = !upper;
        }
        distance = std::clamp(distance, 0., width);
        position = float(upper ? b - distance : a + distance);
        normal = float((upper ? -1. : 1.) * std::abs(normal) * damping);
        if (e.friction > 0)
            tangent *= float(std::pow(1. - std::min(1.f, e.friction), hits));
    }

    template<bool freeFlight = false>
    bool advance(Particle &p, const Step &step) const noexcept {
        p.age += step.time;
        const auto life = e.lifetime * p.lifetimeScale;
        if (!(p.age < life) || !std::isfinite(life)) return false;
        auto force = acceleration;
        if (!freeFlight && field) {
            const auto offset = p.position - e.forceCenter;
            const auto squared = math::LengthSquared(offset);
            const auto length = std::isfinite(squared) ? std::sqrt(squared) : math::Length(offset);
            if (length > math::Epsilon && (e.forceRadius <= 0 || length < e.forceRadius)) {
                const auto axis = offset / length;
                const float attenuation = e.forceRadius > 0 ? 1 - length/e.forceRadius : 1;
                force += (axis * e.radialForce + Vec2{-axis.y, axis.x} * e.tangentialForce) *
                         attenuation;
            }
        }
        if (freeFlight || e.drag == 0) {
            p.position += (p.velocity + force * (.5f * step.time)) * step.time;
            p.velocity += force * step.time;
        } else {
            p.position += p.velocity * step.travel + force * step.accelerationTravel;
            p.velocity = p.velocity * step.velocityDecay + force * step.travel;
        }
        if (!valid(p.position) || !valid(p.velocity)) return false;
        if (freeFlight || !walls) return true;
        auto &q = p.position;
        if (e.collision == Emitter::Collision::Kill)
            return q.x >= lo.x && q.x <= hi.x && q.y >= lo.y && q.y <= hi.y;
        collide(q.x, p.velocity.x, p.velocity.y, lo.x, hi.x);
        collide(q.y, p.velocity.y, p.velocity.x, lo.y, hi.y);
        return true;
    }
};
} // namespace shinkou::components::particle_detail
