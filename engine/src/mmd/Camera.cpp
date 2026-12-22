#include "shinkou/mmd/Camera.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <utility>

namespace shinkou::mmd {
namespace {

std::uint32_t little32(const std::uint8_t *p) noexcept {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
           (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

float little_float(const std::uint8_t *p) noexcept {
    const auto bits = little32(p);
    float value;
    static_assert(sizeof(value) == sizeof(bits));
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// The destination camera key has six independent curves stored as
// x1, x2, y1, y2. Invert x with bounded bisection, including flat endpoints.
float camera_curve(const std::uint8_t *p, float fraction) noexcept {
    if ((p[0] == p[2] && p[1] == p[3]) || fraction <= 0.f || fraction >= 1.f)
        return fraction;
    const auto cubic = [](float t, float a, float b) {
        const float u = 1.f - t;
        return t * (3.f * u * (u * a + t * b) + t * t);
    };
    float lo = 0, hi = 1;
    for (unsigned step = 0; step < 20; ++step) {
        const float mid = (lo + hi) * .5f;
        if (cubic(mid, p[0] / 127.f, p[1] / 127.f) < fraction)
            lo = mid;
        else
            hi = mid;
    }
    return cubic((lo + hi) * .5f, p[2] / 127.f, p[3] / 127.f);
}

} // namespace

bool VmdCamera::load(const std::filesystem::path &path, std::string &error) {
    const auto fail = [&](const char *message) {
        error = message;
        return false;
    };
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = stream.tellg();
    if (!stream || size < 52 || size > (256 << 20))
        return fail("VMD camera file unavailable or outside size limits");
    stream.seekg(0);
    std::size_t remaining = static_cast<std::size_t>(size);
    const auto read = [&](void *out, std::size_t n) {
        if (n > remaining || !stream.read(static_cast<char *>(out), static_cast<std::streamsize>(n)))
            return false;
        remaining -= n;
        return true;
    };
    const auto skip = [&](std::size_t n) {
        if (n > remaining || !stream.seekg(static_cast<std::streamoff>(n), std::ios::cur))
            return false;
        remaining -= n;
        return true;
    };
    char header[30];
    if (!read(header, sizeof(header)))
        return fail("Truncated VMD camera header");
    const bool modern = std::memcmp(header, "Vocaloid Motion Data 0002", 25) == 0;
    if (!modern && std::memcmp(header, "Vocaloid Motion Data file", 25) != 0)
        return fail("Unknown VMD camera signature");
    if (!skip(modern ? 20 : 10))
        return fail("Truncated VMD model name");
    std::uint8_t buf[61];
    for (const auto stride : {111u, 23u}) { // bone, morph
        if (!read(buf, 4))
            return fail("Missing VMD channel count");
        const auto count = little32(buf);
        if (count > remaining / stride || !skip(count * stride))
            return fail("Truncated VMD channels");
    }
    if (!read(buf, 4))
        return fail("Missing VMD camera key count");
    const auto count = little32(buf);
    if (count == 0 || count > 1'000'000 || count > remaining / sizeof(buf))
        return fail("Missing, excessive or truncated VMD camera keys");
    std::vector<Key> keys(count);
    for (auto &key : keys) {
        if (!read(buf, sizeof(buf)))
            return fail("Truncated VMD camera key");
        key.frame = little32(buf);
        float values[7];
        for (unsigned i = 0; i < 7; ++i) {
            values[i] = little_float(buf + 4 + i * 4);
            if (!std::isfinite(values[i]))
                return fail("Non-finite VMD camera data");
        }
        key.pose.distance = values[0];
        key.pose.target = {values[1], values[2], values[3]};
        key.pose.rotation = {values[4], values[5], values[6]};
        std::copy_n(buf + 32, key.curves.size(), key.curves.begin());
        for (auto v : key.curves)
            if (v > 127)
                return fail("VMD camera curve control out of range");
        const auto fov = little32(buf + 56);
        if (fov == 0 || fov >= 180 || buf[60] > 1)
            return fail("Invalid VMD camera projection");
        key.pose.fovDegrees = static_cast<float>(fov);
        key.pose.orthographic = buf[60] != 0;
    }
    std::stable_sort(keys.begin(), keys.end(), [](const Key &a, const Key &b) {
        return a.frame < b.frame;
    });
    // Keep the last key for duplicate frame numbers.
    std::size_t used = 0;
    for (const auto &key : keys) {
        if (used && keys[used - 1].frame == key.frame)
            --used;
        keys[used++] = key;
    }
    keys.resize(used);
    keys_ = std::move(keys);
    error.clear();
    return true;
}

CameraPose VmdCamera::sample(float seconds) const {
    if (keys_.empty())
        return {};
    const double frame = std::isfinite(seconds) ? static_cast<double>(seconds) * 30.0 : 0.0;
    if (frame <= keys_.front().frame)
        return keys_.front().pose;
    if (frame >= keys_.back().frame)
        return keys_.back().pose;
    const auto next = std::upper_bound(keys_.begin(), keys_.end(), frame,
        [](double time, const Key &key) { return time < key.frame; });
    const auto &a = *(next - 1), &b = *next;
    const float t = static_cast<float>((frame - a.frame) / (b.frame - a.frame));
    const auto mix = [&](float x, float y, unsigned channel) {
        const auto u = camera_curve(b.curves.data() + channel * 4, t);
        return x * (1.f - u) + y * u;
    };
    CameraPose pose = a.pose;
    for (unsigned i = 0; i < 3; ++i)
        pose.target[i] = mix(a.pose.target[i], b.pose.target[i], i);
    // Euler interpolation preserves authored full turns.
    const auto u = camera_curve(b.curves.data() + 12, t);
    pose.rotation = a.pose.rotation * (1.f - u) + b.pose.rotation * u;
    pose.distance = mix(a.pose.distance, b.pose.distance, 4);
    pose.fovDegrees = mix(a.pose.fovDegrees, b.pose.fovDegrees, 5);
    return pose;
}

} // namespace shinkou::mmd
