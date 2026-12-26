#pragma once
#include "PhysicsCommon.h"

namespace shinkou::physics::simple {
using namespace math;

inline Vec3 transform(const Mat3 &m, Vec3 v) {
    return {m(0, 0) * v.x + m(0, 1) * v.y + m(0, 2) * v.z,
            m(1, 0) * v.x + m(1, 1) * v.y + m(1, 2) * v.z,
            m(2, 0) * v.x + m(2, 1) * v.y + m(2, 2) * v.z};
}

inline Mat3 diagonal(float value) {
    Mat3 result{};
    result(0, 0) = result(1, 1) = result(2, 2) = value;
    return result;
}

// Inertia and constraint matrices are symmetric. A determinant cutoff in
// world units rejects small but well-conditioned objects, so use double
// cofactors and reject nonpositive or unrepresentable inverses instead.
inline bool inverse_tensor(const Mat3 &m, Mat3 &out) {
    const double a = m(0, 0), b = m(0, 1), c = m(0, 2), d = m(1, 1), e = m(1, 2), f = m(2, 2);
    const double x = d * f - e * e, y = c * e - b * f, z = b * e - c * d;
    const double det = a * x + b * y + c * z;
    if (!(a > 0 && a * d > b * b && det > 0))
        return false;
    out(0, 0) = float(x / det);
    out(1, 1) = float((a * f - c * c) / det);
    out(2, 2) = float((a * d - b * b) / det);
    out(0, 1) = out(1, 0) = float(y / det);
    out(0, 2) = out(2, 0) = float(z / det);
    out(1, 2) = out(2, 1) = float((b * c - a * e) / det);
    for (float v : out.m)
        if (!std::isfinite(v))
            return false;
    return true;
}

inline Vec3 rotated_product(const Mat3 &tensor, Quat q, Vec3 v) {
    return Rotate(q, transform(tensor, Rotate(Conjugate(q), v)));
}

inline Mat3 rotate_tensor(const Mat3 &tensor, Quat q) {
    if (q.x == 0 && q.y == 0 && q.z == 0)
        return tensor;
    Mat3 out{};
    for (int i = 0; i < 3; ++i) {
        Vec3 axis{};
        axis[i] = 1;
        const auto column = rotated_product(tensor, q, axis);
        for (int j = 0; j <= i; ++j)
            out(i, j) = out(j, i) = column[j];
    }
    return out;
}

inline Quat turn(Quat orientation, Vec3 rotationVector) {
    const float angle2 = LengthSquared(rotationVector);
    if (angle2 == 0)
        return orientation;
    const float half = .5f * std::sqrt(angle2);
    const auto v = rotationVector * (angle2 < 1.e-8f ? .5f : .5f * std::sin(half) / half);
    return Normalize(Quat{v.x, v.y, v.z, std::cos(half)} * orientation);
}

inline double volume(const ShapeDesc &s) {
    if (!s.simulationEnabled)
        return 0;
    if (s.type == ShapeType::Box)
        return 8. * s.halfExtents.x * s.halfExtents.y * s.halfExtents.z;
    const double r = s.radius;
    if (s.type == ShapeType::Sphere || s.type == ShapeType::Capsule)
        return Pi * r * r * (4. * r / 3 + (s.type == ShapeType::Capsule ? 2. * s.halfHeight : 0.));
    return 0;
}

// Equal density solids, local Y capsules, then rotate and apply the parallel
// axis theorem about the compound center. Query proxies contribute no mass.
inline bool mass_properties(const ShapeDesc *shapes, std::size_t count, float bodyMass,
                            Vec3 &center, Mat3 &inertia, Mat3 &inverse) {
    double total = 0, first[3]{};
    for (std::size_t k = 0; k < count; ++k) {
        const auto &s = shapes[k];
        const double v = volume(s);
        total += v;
        for (int i = 0; i < 3; ++i)
            first[i] += v * s.localPosition[i];
    }
    if (total == 0) {
        // Integration-only spring particles use their own angular drive.
        center = {};
        inertia = diagonal(bodyMass);
        inverse = diagonal(1.f / bodyMass);
        return true;
    }
    for (int i = 0; i < 3; ++i)
        center[i] = float(first[i] / total);
    double tensor[3][3]{};
    for (std::size_t index = 0; index < count; ++index) {
        const auto &s = shapes[index];
        const double mass = bodyMass * volume(s) / total;
        if (!mass)
            continue;
        double moments[3];
        if (s.type == ShapeType::Box) {
            for (int i = 0; i < 3; ++i) {
                const double a = s.halfExtents[(i + 1) % 3], b = s.halfExtents[(i + 2) % 3];
                moments[i] = mass * (a * a + b * b) / 3;
            }
        } else {
            const double h = s.type == ShapeType::Capsule ? s.halfHeight : 0, r = s.radius;
            const double barrel = mass * h / (h + 2 * r / 3), caps = mass - barrel;
            moments[1] = (.5 * barrel + .4 * caps) * r * r;
            moments[0] = moments[2] =
                barrel * (.25 * r * r + h * h / 3) + caps * (.4 * r * r + h * h + .75 * h * r);
        }
        const auto d = s.localPosition - center;
        const auto q = Normalize(s.localRotation);
        for (int k = 0; k < 3; ++k) {
            Vec3 axis{};
            axis[k] = 1;
            const auto column = Rotate(q, axis);
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j <= i; ++j) {
                    tensor[i][j] += moments[k] * column[i] * column[j];
                    if (i == j && k != i)
                        tensor[i][j] += mass * d[k] * d[k];
                }
        }
        for (int i = 1; i < 3; ++i)
            for (int j = 0; j < i; ++j)
                tensor[i][j] -= mass * d[i] * d[j];
    }
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j <= i; ++j)
            inertia(i, j) = inertia(j, i) = float(tensor[i][j]);
    return inverse_tensor(inertia, inverse);
}

inline bool mass_properties(const BodyDesc &body, Vec3 &center, Mat3 &inertia, Mat3 &inverse) {
    return !body.dynamic || body.kinematic ||
           mass_properties(body.shapes.data(), body.shapes.size(), body.mass, center, inertia,
                           inverse);
}

inline float angular_weight(const Mat3 &inv, Vec3 arm, Vec3 axis) {
    const auto torque = Cross(arm, axis);
    return Dot(torque, transform(inv, torque));
}

} // namespace shinkou::physics::simple
