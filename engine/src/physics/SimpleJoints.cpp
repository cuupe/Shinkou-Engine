#include "SimpleDynamics.h"
#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <cmath>

namespace shinkou::physics {
using namespace math;
namespace {
std::uint64_t pair_id(BodyId a, BodyId b) {
    return (std::uint64_t(std::min(a, b)) << 32) | std::max(a, b);
}

Vec3 rotation_error(Quat q) {
    if (q.w < 0)
        q = -q;
    const Vec3 v{q.x, q.y, q.z};
    const float length = Length(v);
    return v * (length < 1.e-6f ? 2.f : 2 * std::atan2(length, q.w) / length);
}

Vec3 solve_block(const Mat3 &m, Vec3 error) {
    Mat3 inverse;
    return simple::inverse_tensor(m, inverse) ? -simple::transform(inverse, error) : Vec3{};
}
} // namespace

bool SimplePhysicsWorld::suppressed(BodyId a, BodyId b) const {
    return !suppressed_.empty() && suppressed_.find(pair_id(a, b)) != suppressed_.end();
}

JointId SimplePhysicsWorld::create_joint(const JointDesc &input) {
    auto *a = find_body(input.bodyA), *b = find_body(input.bodyB);
    const auto movable = [](const Body *p) { return p && p->desc.dynamic && !p->desc.kinematic; };
    if (!nextJoint_ || !detail::valid_joint(input) || (input.bodyA && (!a || !a->desc.enabled)) ||
        (input.bodyB && (!b || !b->desc.enabled)) || !(movable(a) || movable(b))) {
        lastError_ = "invalid joint or missing movable endpoint";
        return InvalidJointId;
    }
    JointDesc j = input;
    j.localRotationA = Normalize(j.localRotationA);
    j.localRotationB = Normalize(j.localRotationB);
    joints_.push_back({nextJoint_, j});
    if (a && b && !j.collideConnected)
        ++suppressed_[pair_id(a->id, b->id)];
    for (auto *body : {a, b})
        if (movable(body))
            set_awake(*body, true);
    statistics_.jointCount = joints_.size();
    lastError_.clear();
    return nextJoint_++;
}

bool SimplePhysicsWorld::is_joint_valid(JointId id) const noexcept {
    const auto it = std::lower_bound(joints_.begin(), joints_.end(), id,
                                     [](const Joint &j, JointId value) { return j.id < value; });
    return it != joints_.end() && it->id == id;
}

void SimplePhysicsWorld::destroy_joint(JointId id) {
    const auto it = std::lower_bound(joints_.begin(), joints_.end(), id,
                                     [](const Joint &j, JointId value) { return j.id < value; });
    if (it == joints_.end() || it->id != id)
        return;
    const auto &d = it->desc;
    if (!d.collideConnected && d.bodyA && d.bodyB) {
        auto f = suppressed_.find(pair_id(d.bodyA, d.bodyB));
        if (--f->second == 0)
            suppressed_.erase(f);
    }
    for (auto endpoint : {d.bodyA, d.bodyB})
        if (auto *body = find_body(endpoint))
            set_awake(*body, true);
    joints_.erase(it);
    statistics_.jointCount = joints_.size();
}

void SimplePhysicsWorld::remove_body_joints(BodyId id) {
    for (std::size_t i = joints_.size(); i-- > 0;) {
        const auto &j = joints_[i];
        if (j.desc.bodyA == id || j.desc.bodyB == id)
            destroy_joint(j.id);
    }
}

void SimplePhysicsWorld::append_joints() {
    for (std::size_t i = 0; i < joints_.size(); ++i) {
        auto &j = joints_[i];
        j.motorImpulse = 0;
        auto &row = constraints_.emplace_back();
        row.joint = i;
        row.a = j.desc.bodyA ? bodyLookup_.at(j.desc.bodyA) : bodies_.size();
        row.b = j.desc.bodyB ? bodyLookup_.at(j.desc.bodyB) : bodies_.size();
        row.event = none;
    }
}

void SimplePhysicsWorld::SolverBody::project(Vec3 move, Vec3 angle) {
    if (!weight)
        return;
    position += move;
    const float length = Length(angle);
    if (length > 0) {
        // A bounded correction keeps the linearized arm valid until the next
        // nonlinear iteration. Reorient world inverse inertia along with it.
        const auto delta = simple::turn({}, angle * std::min(1.f, .5f / length));
        rotation = Normalize(delta * rotation);
        inverse = simple::rotate_tensor(inverse, delta);
    }
}

void SimplePhysicsWorld::solve_joint(const Constraint &row, bool position) {
    auto &joint = joints_[row.joint];
    const auto &j = joint.desc;
    auto &a = solverBodies_[row.a], &b = solverBodies_[row.b];
    auto apply_angular = [&](Vec3 impulse) {
        const auto da = -simple::transform(a.inverse, impulse),
                   db = simple::transform(b.inverse, impulse);
        if (position) {
            a.project({}, da);
            b.project({}, db);
        } else {
            if (a.weight)
                a.omega += da;
            if (b.weight)
                b.omega += db;
        }
    };
    if (j.type == JointType::Fixed || j.type == JointType::Hinge) {
        const auto qa = a.rotation * j.localRotationA, qb = b.rotation * j.localRotationB;
        Mat3 mass{};
        for (int k = 0; k < 9; ++k)
            mass.m[k] = a.inverse.m[k] + b.inverse.m[k];
        if (j.type == JointType::Fixed) {
            const auto error = position ? rotation_error(qb * Conjugate(qa)) : b.omega - a.omega;
            apply_angular(solve_block(mass, error));
        } else {
            const auto x = Rotate(qa, {1, 0, 0}), y = Rotate(qa, {0, 1, 0}),
                       z = Rotate(qa, {0, 0, 1});
            const auto axis = Rotate(qb, {1, 0, 0});
            auto error = b.omega - a.omega;
            if (position) {
                const auto cross = Cross(x, axis);
                const float sine = Length(cross), cosine = Dot(x, axis);
                error = sine > 1.e-6f ? cross * (std::atan2(sine, cosine) / sine)
                                      : (cosine < 0 ? y * Pi : cross);
            }
            // Remove swing as a coupled two-row block. Twist stays free.
            const auto my = simple::transform(mass, y), mz = simple::transform(mass, z);
            const double yy = Dot(y, my), yz = Dot(y, mz), zz = Dot(z, mz);
            const double det = yy * zz - yz * yz;
            if (det > 0) {
                const double u = Dot(error, y), v = Dot(error, z);
                apply_angular(y * float((yz * v - zz * u) / det) +
                              z * float((yz * u - yy * v) / det));
            }
        }
    }

    const auto arm = [&](std::size_t slot, const SolverBody &s, Vec3 anchor) {
        return slot == bodies_.size() ? anchor
                                      : Rotate(s.rotation, anchor - bodies_[slot].localCenter);
    };
    const auto ra = arm(row.a, a, j.localAnchorA), rb = arm(row.b, b, j.localAnchorB);
    const auto separation = (b.position + rb) - (a.position + ra);
    const auto speed = b.velocity_at(rb) - a.velocity_at(ra);
    // Schur complement of the angular block. A force at an eccentric
    // anchor would otherwise undo the angular constraint on every iteration.
    Mat3 compliance{};
    Vec3 axisX{}, twistTorque{};
    const bool lock = j.type == JointType::Fixed || j.type == JointType::Hinge;
    if (lock) {
        Mat3 mass{};
        for (int k = 0; k < 9; ++k)
            mass.m[k] = a.inverse.m[k] + b.inverse.m[k];
        if (!simple::inverse_tensor(mass, compliance))
            return;
        if (j.type == JointType::Hinge) {
            axisX = Rotate(a.rotation * j.localRotationA, {1, 0, 0});
            const auto u = simple::transform(compliance, axisX);
            const auto denom = Dot(u, axisX);
            if (!(denom > 0))
                return;
            // Unit torque along X plus the reaction that keeps swing locked.
            twistTorque = u * (1.f / denom);
            for (int i = 0; i < 3; ++i)
                for (int k = 0; k < 3; ++k)
                    compliance(i, k) -= u[i] * twistTorque[k];
        }
    }
    auto reaction = [&](Vec3 force) {
        if (!lock)
            return Vec3{};
        const auto spin = simple::transform(a.inverse, Cross(ra, force)) +
                          simple::transform(b.inverse, Cross(rb, force));
        return -simple::transform(compliance, spin);
    };
    const auto response = [&](Vec3 axis) {
        const auto torque = reaction(axis);
        return axis * (a.weight + b.weight) +
               Cross(simple::transform(a.inverse, Cross(ra, axis) + torque), ra) +
               Cross(simple::transform(b.inverse, Cross(rb, axis) + torque), rb);
    };
    Vec3 impulse;
    Mat3 anchorInverse{};
    if (j.type == JointType::Distance && j.maxDistance > 0) {
        const float length = Length(separation);
        const auto axis = length > 1.e-8f ? separation * (1.f / length)
                                          : Rotate(a.rotation * j.localRotationA, {1, 0, 0});
        const float error =
            position ? length - std::clamp(length, j.minDistance, j.maxDistance) : Dot(speed, axis);
        if (!position && j.minDistance < j.maxDistance &&
            !((length >= j.maxDistance - 1.e-5f && error > 0) ||
              (length <= j.minDistance + 1.e-5f && error < 0)))
            return;
        const float k = Dot(response(axis), axis);
        if (!(k > 0))
            return;
        impulse = axis * (-error / k);
    } else {
        // Full anchor effective mass, including cross-axis response from
        // noncentral levers and the rotated compound inertia tensor.
        Mat3 block{};
        for (int i = 0; i < 3; ++i) {
            Vec3 unit{};
            unit[i] = 1;
            const auto col = response(unit);
            for (int k = 0; k < 3; ++k)
                block(k, i) = col[k];
        }
        if (!simple::inverse_tensor(block, anchorInverse))
            return;
        impulse = -simple::transform(anchorInverse, position ? separation : speed);
    }
    auto torque = reaction(impulse);
    if (j.type == JointType::Hinge && (j.enableLimit || (j.enableMotor && !position))) {
        // Project the drive through both the swing and anchor rows. Using
        // free-body inverse inertia here lets the next anchor correction
        // undo a stop, most noticeably when the pivot is far from the COM.
        const auto twist = [&](Vec3 force, Vec3 moment) {
            return Dot(axisX, simple::transform(a.inverse, Cross(ra, force) + moment) +
                                  simple::transform(b.inverse, Cross(rb, force) + moment));
        };
        auto relative = Conjugate(a.rotation * j.localRotationA) * (b.rotation * j.localRotationB);
        if (relative.w < 0)
            relative = -relative;
        const float angle = 2 * std::atan2(relative.x, relative.w);
        const float value =
            (position ? angle : Dot(b.omega - a.omega, axisX)) + twist(impulse, torque);
        const bool lower =
            j.enableLimit && (position ? value < j.lowerLimit : angle <= j.lowerLimit + 1.e-5f);
        const bool upper =
            j.enableLimit && (position ? value > j.upperLimit : angle >= j.upperLimit - 1.e-5f);
        if (lower || upper || (!position && j.enableMotor)) {
            const auto slip = Cross(simple::transform(a.inverse, twistTorque), ra) +
                              Cross(simple::transform(b.inverse, twistTorque), rb);
            const auto unitForce = -simple::transform(anchorInverse, slip);
            const auto unitTorque = twistTorque + reaction(unitForce);
            const float k = twist(unitForce, unitTorque);
            if (k > 0) {
                float delta = 0;
                if (position)
                    delta = (std::clamp(value, j.lowerLimit, j.upperLimit) - value) / k;
                else {
                    if (j.enableMotor) {
                        const float cap = j.maxMotorTorque * stepSeconds_;
                        const float next =
                            std::clamp(joint.motorImpulse + (j.motorSpeed - value) / k, -cap, cap);
                        delta = next - joint.motorImpulse;
                        joint.motorImpulse = next;
                    }
                    if ((lower && value + delta * k < 0) || (upper && value + delta * k > 0))
                        delta = -value / k;
                }
                impulse += unitForce * delta;
                torque += unitTorque * delta;
            }
        }
    }
    if (position) {
        a.project(-impulse * a.weight, -simple::transform(a.inverse, Cross(ra, impulse) + torque));
        b.project(impulse * b.weight, simple::transform(b.inverse, Cross(rb, impulse) + torque));
    } else {
        a.impulse(ra, -impulse);
        b.impulse(rb, impulse);
        if (lock)
            apply_angular(torque);
    }
}
} // namespace shinkou::physics
