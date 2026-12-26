#include "SimpleDynamics.h"
#include "SimplePrecision.h"
#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <cmath>

namespace shinkou::physics {
namespace {
using namespace math;
using simple::D3;

// A rotated long, thin body can have a condition number above 10,000.
// Rounding its inverse to float before the Newton solve can destabilize
// even modest spins. Invert the validated tensor once per active step.
struct SpinInverse {
    D3 x, y, z;

    explicit SpinInverse(const Mat3 &m) {
        const D3 a{m(0, 0), m(1, 0), m(2, 0)}, b{m(0, 1), m(1, 1), m(2, 1)},
            c{m(0, 2), m(1, 2), m(2, 2)};
        const auto cofactor = b.cross(c);
        const double scale = 1. / a.dot(cofactor);
        x = cofactor * scale;
        y = c.cross(a) * scale;
        z = a.cross(b) * scale;
    }
    D3 apply(D3 v) const {
        return {x.dot(v), y.dot(v), z.dot(v)};
    }
};

// In body coordinates, m' = m x (I^-1 m). Implicit midpoint preserves both
// quadratic invariants |m|^2 and m.I^-1.m. Its matching finite rotation is
// the Cayley transform, represented by the quaternion (dt/2 * omega_mid, 1).
Quat spin_step(Quat q, const SpinInverse &inverse, Vec3 momentum, double halfStep) {
    const D3 start = Rotate(Conjugate(q), momentum);
    D3 m = start;
    for (int k = 0; k <= 4; ++k) {
        const auto u = inverse.apply(m) * halfStep;
        const auto error = (m - start) - m.cross(u);
        if (error.norm2() <= 1.e-18 * start.norm2())
            break;
        if (k == 4) {
            // An unconverged update can inject energy. Keep the previous
            // attitude if an extreme user time step exhausts the budget.
            if (error.norm2() > 1.e-12 * start.norm2())
                return q;
            break;
        }

        // Newton columns for F(m) = m - start - m x u(m). The tensor may
        // have off-diagonal terms from compound or locally rotated shapes.
        const auto x = D3{1, u.z, -u.y} + inverse.x.cross(m) * halfStep;
        const auto y = D3{-u.z, 1, u.x} + inverse.y.cross(m) * halfStep;
        const auto z = D3{u.y, -u.x, 1} + inverse.z.cross(m) * halfStep;
        const auto n = y.cross(z);
        const double det = x.dot(n);
        if (!std::isfinite(det) || std::abs(det) < 1.e-12)
            return q;
        const auto t = x.cross(error);
        m = m - D3{n.dot(error), t.dot(z), -t.dot(y)} * (1. / det);
    }
    const auto u = (inverse.apply(m) * halfStep).value();
    if (!std::isfinite(LengthSquared(u)))
        return q;
    return Normalize(q * Quat{u.x, u.y, u.z, 1});
}
} // namespace

void SimplePhysicsWorld::integrate_rotation(Body &body, float dt, Motion *path) {
    auto &d = body.desc;
    if (path) {
        path->first = path->end = spins_.size();
        path->travel = 0;
    }
    if (!body.simulateShapes && !body.queryShapes && d.shapes.size() == 1 &&
        !d.shapes.front().simulationEnabled) {
        // SpringRig owns its inertia and drive gains. Preserve its normalized
        // Euler trajectory for integration-only particles.
        const auto omega = limit_speed(d.angularVelocity + body.torque * ((1.f / d.mass) * dt),
                                       d.maxAngularVelocity);
        if (math::LengthSquared(omega) > 0)
            d.rotation = math::Normalize(d.rotation + math::Quat{omega.x, omega.y, omega.z, 0} *
                                                          d.rotation * (.5f * dt));
        d.angularVelocity = omega * std::exp(-d.angularDamping * dt);
        body.momentum = d.angularVelocity * d.mass;
        return;
    }
    if (math::LengthSquared(body.torque) == 0 && math::LengthSquared(d.angularVelocity) == 0)
        return;

    const auto center = body.center();
    auto momentum = body.momentum + body.torque * dt;
    const SpinInverse inverse(body.inertia);
    auto spin = [&] {
        const auto local = inverse.apply(math::Rotate(math::Conjugate(d.rotation), momentum));
        const auto raw = math::Rotate(d.rotation, local.value());
        const auto omega = limit_speed(raw, d.maxAngularVelocity);
        if (!detail::finite_vec3(raw) || math::LengthSquared(raw - omega) > 0)
            momentum = simple::rotated_product(body.inertia, d.rotation, omega);
        return omega;
    };
    auto omega = spin();
    const auto initial = d.rotation;
    const auto initialOmega = omega, initialMomentum = momentum;
    auto record = [&](Vec3 turn, float until) {
        path->travel += math::Length(turn);
        spins_.push_back({d.rotation, turn, omega, momentum, until});
        path->end = spins_.size();
    };
    // Principal-axis rotation (including spheres) has a constant angular
    // velocity and admits the exact exponential without a nonlinear solve.
    if (math::LengthSquared(math::Cross(momentum, omega)) <=
        1.e-12f * math::LengthSquared(momentum) * math::LengthSquared(omega)) {
        d.rotation = simple::turn(d.rotation, omega * dt);
        if (path)
            record(omega * dt, stepSeconds_);
    } else {
        // Target a quarter radian per solve, with headroom for a variable
        // frame spanning several nominal ticks near the angular speed cap.
        const unsigned steps =
            unsigned(std::clamp(std::ceil(4.f * math::Length(omega) * dt), 1.f, 64.f));
        const double halfStep = .5 * dt / steps;
        for (unsigned i = 0; i < steps; ++i) {
            const auto before = d.rotation;
            d.rotation = spin_step(d.rotation, inverse, momentum, halfStep);
            omega = spin();
            if (path) {
                // Each Cayley step is a short arc. Record the actual arc, not
                // a chord between the first and last pose of a precessing body.
                auto delta = d.rotation * math::Conjugate(before);
                if (delta.w < 0)
                    delta = -delta;
                const math::Vec3 v{delta.x, delta.y, delta.z};
                const float s = math::Length(v);
                const float until =
                    i + 1 == steps ? stepSeconds_ : path->time + dt * ((i + 1.f) / steps);
                record(v * (s < 1.e-7f ? 2.f : 2 * std::atan2(s, delta.w) / s), until);
            }
        }
    }
    if (path) {
        // Commit only up to the first impact. Torque has already been
        // integrated for the step and must not be applied on a re-sweep.
        d.rotation = initial;
        d.angularVelocity = initialOmega;
        body.momentum = initialMomentum;
        return;
    }
    d.position = center - math::Rotate(d.rotation, body.localCenter);
    const float damping = std::exp(-d.angularDamping * dt);
    d.angularVelocity = omega * damping;
    body.momentum = momentum * damping;
}

math::Quat SimplePhysicsWorld::orientation_at(std::size_t slot, std::size_t index,
                                              float time) const {
    const auto &m = motions_[slot];
    if (index == m.end || m.stopped)
        return bodies_[slot].desc.rotation;
    const auto &s = spins_[index];
    if (time >= s.until)
        return s.endRotation;
    const auto start = index == m.first ? m.time : spins_[index - 1].until;
    const auto q = index == m.first ? bodies_[slot].desc.rotation : spins_[index - 1].endRotation;
    return simple::turn(q, s.turn * ((time - start) / (s.until - start)));
}

void SimplePhysicsWorld::advance_pose(std::size_t slot, float time) {
    auto &body = bodies_[slot];
    auto &d = body.desc;
    auto &m = motions_[slot];
    if (m.stopped || time <= m.time)
        return;
    const float dt = time - m.time;
    if (m.rotates()) {
        const auto center = body.center() + d.velocity * dt;
        auto k = m.end - 1;
        while (k > m.first && time <= spins_[k - 1].until)
            --k;
        const auto &s = spins_[k];
        d.rotation = orientation_at(slot, k, time);
        d.position = center - math::Rotate(d.rotation, body.localCenter);
        if (time >= s.until) {
            body.momentum = s.endMomentum;
            d.angularVelocity = s.endVelocity;
        } else {
            if (k > m.first)
                body.momentum = spins_[k - 1].endMomentum;
            const SpinInverse inverse(body.inertia);
            const auto local =
                inverse.apply(math::Rotate(math::Conjugate(d.rotation), body.momentum));
            d.angularVelocity =
                limit_speed(math::Rotate(d.rotation, local.value()), d.maxAngularVelocity);
        }
        const float damping = std::exp(-d.angularDamping * dt);
        d.angularVelocity *= damping;
        body.momentum *= damping;
    } else {
        d.position += d.velocity * dt;
    }
    m.time = time;
}
} // namespace shinkou::physics
