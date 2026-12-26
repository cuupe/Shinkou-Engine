#pragma once
#include "shinkou/Math.h"
#include <cmath>

namespace shinkou::physics::simple {

// Double intermediates keep sweep times and the angular solve accurate
// when subtracting nearby witnesses or inverting a slender body's tensor.
struct D3 {
    double x{}, y{}, z{};
    D3() = default;
    D3(double x, double y, double z) : x(x), y(y), z(z) {}
    D3(math::Vec3 v) : x(v.x), y(v.y), z(v.z) {}
    math::Vec3 value() const { return {float(x), float(y), float(z)}; }
    D3 operator+(D3 b) const { return {x + b.x, y + b.y, z + b.z}; }
    D3 operator-(D3 b) const { return {x - b.x, y - b.y, z - b.z}; }
    D3 operator*(double s) const { return {x * s, y * s, z * s}; }
    double dot(D3 b) const { return x * b.x + y * b.y + z * b.z; }
    D3 cross(D3 b) const { return {y * b.z - z * b.y, z * b.x - x * b.z, x * b.y - y * b.x}; }
    double norm2() const { return dot(*this); }
    D3 unit() const { return *this * (1. / std::sqrt(norm2())); }
};

} // namespace shinkou::physics::simple
