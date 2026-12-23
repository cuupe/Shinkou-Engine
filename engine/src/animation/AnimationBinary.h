#pragma once
#include "shinkou/animation/AnimationAsset.h"
#include <algorithm>
#include <cstring>
#include <istream>
#include <ostream>
#include <type_traits>
namespace shinkou::animation::detail::animation_stream {
inline constexpr std::size_t maxBytes = 32u << 20;
using Bytes = std::vector<std::uint8_t>;

// Detect torn writes and wrong chunks, not intended as authentication.
inline std::uint32_t checksum(const Bytes &data) noexcept {
    std::uint32_t value = 2166136261u;
    for (auto byte : data)
        value = (value ^ byte) * 16777619u;
    return value;
}

struct Writer {
    Bytes data;
    bool valid{true};

    void word(std::uint32_t value) {
        if (data.size() > maxBytes - 4) {
            valid = false;
            return;
        }
        for (unsigned shift = 0; shift < 32; shift += 8)
            data.push_back(static_cast<std::uint8_t>(value >> shift));
    }
    void scalar(float value) {
        std::uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        word(bits);
    }
    void string(std::string_view value) {
        if (data.size() > maxBytes - 4 || value.size() > maxBytes - 4 - data.size()) {
            valid = false;
            return;
        }
        word(static_cast<std::uint32_t>(value.size()));
        data.insert(data.end(), value.begin(), value.end());
    }
    void put(float f) {
        scalar(f);
    }
    void put(math::Vec3 v) {
        scalar(v.x);
        scalar(v.y);
        scalar(v.z);
    }
    void put(math::Quat q) {
        scalar(q.x);
        scalar(q.y);
        scalar(q.z);
        scalar(q.w);
    }

    template <class Key, class T>
    void channel(const std::vector<Key> &keys, Interpolation mode,
                 const std::vector<Tangents<T>> &derivatives, double begin, double end) {
        // Include both bracketing keys with their original timestamps and derivatives.
        // In particular, clipping quaternion Hermite curves at the seam loses information.
        auto first = std::upper_bound(keys.begin(), keys.end(), begin,
                                      [](double time, const Key &k) { return time < k.time; });
        if (first != keys.begin())
            --first;
        auto last = std::lower_bound(first, keys.end(), end,
                                     [](const Key &k, double time) { return k.time < time; });
        if (last != keys.end())
            ++last;
        word(static_cast<std::uint32_t>(mode));
        word(static_cast<std::uint32_t>(last - first));
        for (auto it = first; valid && it != last; ++it) {
            scalar(it->time);
            put(it->value);
            if (mode == Interpolation::CubicSpline) {
                const auto &t = derivatives[it - keys.begin()];
                put(t.in);
                put(t.out);
            }
        }
    }
    void track(const BoneTrack &t, double begin, double end) {
        channel(t.positions, t.positionInterpolation, t.positionTangents, begin, end);
        channel(t.rotations, t.rotationInterpolation, t.rotationTangents, begin, end);
        channel(t.scales, t.scaleInterpolation, t.scaleTangents, begin, end);
    }
    bool write(std::ostream &out) const {
        if (!valid)
            return false;
        if (!data.empty())
            out.write(reinterpret_cast<const char *>(data.data()), data.size());
        return out.good();
    }
};

struct Reader {
    Bytes data;
    std::size_t pos{};
    bool valid{true};

    bool read(std::istream &in, std::size_t size) {
        if (size > maxBytes)
            return false;
        data.resize(size);
        if (size)
            in.read(reinterpret_cast<char *>(data.data()), size);
        return in.good();
    }
    bool done() const noexcept {
        return valid && pos == data.size();
    }
    bool fits(std::size_t count, std::size_t stride) const noexcept {
        return valid && count <= (data.size() - pos) / stride;
    }
    std::uint32_t word() noexcept {
        if (!fits(1, 4)) {
            valid = false;
            return 0;
        }
        std::uint32_t value = 0;
        for (unsigned shift = 0; shift < 32; shift += 8)
            value |= std::uint32_t(data[pos++]) << shift;
        return value;
    }
    float scalar() noexcept {
        const auto bits = word();
        float result;
        std::memcpy(&result, &bits, sizeof(result));
        return result;
    }
    std::string string() {
        const auto count = word();
        if (!fits(count, 1)) {
            valid = false;
            return {};
        }
        const auto start = pos;
        pos += count;
        return {reinterpret_cast<const char *>(data.data() + start), count};
    }
    void get(float &f) noexcept {
        f = scalar();
    }
    void get(math::Vec3 &v) noexcept {
        v = {scalar(), scalar(), scalar()};
    }
    void get(math::Quat &q) noexcept {
        q = {scalar(), scalar(), scalar(), scalar()};
    }

    template <class Key, class T>
    bool channel(std::vector<Key> &keys, Interpolation &mode,
                 std::vector<Tangents<T>> &derivatives) {
        const auto kind = word();
        const auto count = word();
        if (kind > static_cast<std::uint32_t>(Interpolation::CubicSpline))
            return false;
        mode = static_cast<Interpolation>(kind);
        const bool cubic = mode == Interpolation::CubicSpline;
        constexpr unsigned width = std::is_same_v<T, float>        ? 1
                                   : std::is_same_v<T, math::Quat> ? 4
                                                                   : 3;
        if (!fits(count, 4 * (1 + width * (cubic ? 3 : 1))))
            return false;
        keys.resize(count);
        if (cubic)
            derivatives.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            keys[i].time = scalar();
            get(keys[i].value);
            if (cubic) {
                get(derivatives[i].in);
                get(derivatives[i].out);
            }
        }
        return valid;
    }
    bool track(BoneTrack &t) {
        return channel(t.positions, t.positionInterpolation, t.positionTangents) &&
               channel(t.rotations, t.rotationInterpolation, t.rotationTangents) &&
               channel(t.scales, t.scaleInterpolation, t.scaleTangents);
    }
};

// Bind to bone order, hierarchy, names and rest transforms. Inverse-bind matrices
// belong to the mesh and can legitimately differ between skins.
inline bool rig_signature(const Skeleton &rig, std::uint32_t &result) {
    Writer writer;
    for (std::size_t i = 0; i < rig.bone_count(); ++i) {
        writer.word(rig.parents[i]);
        if (!rig.names.empty())
            writer.string(rig.names[i]);
        const auto &t = rig.bindPose.empty() ? math::Transform{} : rig.bindPose[i];
        writer.put(t.position);
        writer.put(t.rotation);
        writer.put(t.scale);
    }
    result = checksum(writer.data);
    return writer.valid;
}

bool emit(std::ostream &, std::uint32_t tag, const Writer &);
bool receive(std::istream &, std::uint32_t tag, Reader &);
bool encode_rig(Writer &, const Skeleton &);
bool decode_rig(Reader &, Skeleton &);
bool encode_profile(Writer &, const AvatarProfile &);
bool decode_profile(Reader &, const Skeleton &, AvatarProfile &);
} // namespace shinkou::animation::detail::animation_stream
