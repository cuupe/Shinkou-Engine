#include "shinkou/animation/AnimationStream.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <istream>
#include <ostream>
#include <type_traits>

namespace shinkou::animation {
namespace detail {

struct AnimationIndex {
    struct Page {
        std::uint64_t offset;
        std::uint32_t size, checksum;
    };
    const Skeleton *skeleton{};
    AnimationClip timeline;
    float seconds{};
    std::vector<Page> pages;

    std::size_t locate(float time) const noexcept {
        if (!math::IsFinite(time) || time < 0 || time > timeline.duration())
            return pages.size();
        return (std::min)(pages.size() - 1, static_cast<std::size_t>(double(time) / seconds));
    }
};

namespace animation_stream {

// SANM v1: 16-byte prefix, metadata, time-ordered pages, then a directory of
// (byte size, checksum) pairs and its checksum. All fields are little-endian.
// The directory at EOF lets the baker emit one bounded page at a time without seeking.
constexpr std::uint32_t magic = 0x4d4e4153, version = 1;
constexpr std::size_t maxPages = 65536, maxCurves = 65536, maxBytes = 32u << 20;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

std::size_t page_count(float duration, float seconds) noexcept {
    if (!math::IsFinite(duration) || duration < 0 || !math::IsFinite(seconds) || seconds <= 0)
        return 0;
    const double count = std::ceil(double(duration) / seconds);
    return count > maxPages ? 0 : (std::max)(std::size_t{1}, static_cast<std::size_t>(count));
}

using Bytes = std::vector<std::uint8_t>;

// Detect torn writes and wrong chunks, not intended as authentication.
std::uint32_t checksum(const Bytes &data) noexcept {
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
    void put(float f) { scalar(f); }
    void put(math::Vec3 v) { scalar(v.x); scalar(v.y); scalar(v.z); }
    void put(math::Quat q) { scalar(q.x); scalar(q.y); scalar(q.z); scalar(q.w); }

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
    bool done() const noexcept { return valid && pos == data.size(); }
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
    void get(float &f) noexcept { f = scalar(); }
    void get(math::Vec3 &v) noexcept { v = {scalar(), scalar(), scalar()}; }
    void get(math::Quat &q) noexcept { q = {scalar(), scalar(), scalar(), scalar()}; }

    template <class Key, class T>
    bool channel(std::vector<Key> &keys, Interpolation &mode,
                 std::vector<Tangents<T>> &derivatives) {
        const auto kind = word();
        const auto count = word();
        if (kind > static_cast<std::uint32_t>(Interpolation::CubicSpline))
            return false;
        mode = static_cast<Interpolation>(kind);
        const bool cubic = mode == Interpolation::CubicSpline;
        constexpr unsigned width = std::is_same_v<T, float> ? 1 : std::is_same_v<T, math::Quat> ? 4 : 3;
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
bool rig_signature(const Skeleton &rig, std::uint32_t &result) {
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

} // namespace animation_stream
} // namespace detail

namespace sanm = detail::animation_stream;

bool bake_animation(std::ostream &output, const Skeleton &rig, const AnimationClip &clip,
                    float pageSeconds) try {
    const auto count = sanm::page_count(clip.duration(), pageSeconds);
    std::uint32_t signature;
    if (!count || !clip.valid_for(rig) || clip.curves.size() > sanm::maxCurves ||
        clip.events.size() > sanm::maxBytes / 12 || !sanm::rig_signature(rig, signature))
        return false;

    sanm::Writer metadata;
    metadata.word(static_cast<std::uint32_t>(rig.bone_count()));
    metadata.word(signature);
    metadata.scalar(clip.duration());
    metadata.scalar(pageSeconds);
    metadata.string(clip.name());
    metadata.word(static_cast<std::uint32_t>(clip.events.size()));
    for (const auto &event : clip.events) {
        metadata.scalar(event.time);
        metadata.word(event.id);
        metadata.scalar(event.payload);
    }
    metadata.word(static_cast<std::uint32_t>(clip.curves.size()));
    for (const auto &curve : clip.curves)
        metadata.string(curve.name);
    for (std::size_t i = 0; i < rig.bone_count(); ++i)
        if (rig.parents[i] == InvalidBone)
            metadata.track(clip.track(i), 0, clip.duration());

    sanm::Writer prefix;
    prefix.word(sanm::magic);
    prefix.word(sanm::version);
    prefix.word(static_cast<std::uint32_t>(metadata.data.size()));
    prefix.word(sanm::checksum(metadata.data));
    if (!metadata.valid || !prefix.write(output) || !metadata.write(output))
        return false;

    sanm::Writer directory, payload;
    for (std::size_t n = 0; n < count; ++n) {
        const double begin = n * double(pageSeconds), end = (n + 1) * double(pageSeconds);
        payload.data.clear();
        payload.word(static_cast<std::uint32_t>(n));
        for (std::size_t i = 0; i < rig.bone_count(); ++i)
            if (rig.parents[i] != InvalidBone)
                payload.track(clip.track(i), begin, end);
        for (const auto &curve : clip.curves)
            payload.channel(curve.keys, curve.interpolation, curve.tangents, begin, end);
        if (!payload.write(output))
            return false;
        directory.word(static_cast<std::uint32_t>(payload.data.size()));
        directory.word(sanm::checksum(payload.data));
    }
    directory.word(sanm::checksum(directory.data));
    return directory.write(output);
} catch (const std::ios_base::failure &) {
    return false;
}

bool AnimationStream::open(std::istream &input, const Skeleton &rig) try {
    std::uint32_t signature;
    if (!rig.valid() || !sanm::rig_signature(rig, signature))
        return false;

    input.clear();
    input.seekg(0, std::ios::end);
    const std::streamoff length = input.tellg();
    if (length < 16)
        return false;
    input.seekg(0);
    sanm::Reader prefix, metadata;
    if (!prefix.read(input, 16) || prefix.word() != sanm::magic || prefix.word() != sanm::version)
        return false;
    const auto bytes = prefix.word();
    if (bytes > length - 16 || !metadata.read(input, bytes) ||
        sanm::checksum(metadata.data) != prefix.word() || metadata.word() != rig.bone_count() ||
        metadata.word() != signature)
        return false;
    const auto duration = metadata.scalar();
    const auto seconds = metadata.scalar();
    const auto count = sanm::page_count(duration, seconds);
    if (!count)
        return false;
    const std::streamoff directorySize = static_cast<std::streamoff>(count * 8 + 4);
    const auto end = length - directorySize;
    if (end < 16 + static_cast<std::streamoff>(bytes))
        return false;
    input.seekg(end);
    sanm::Reader directory, footer;
    if (!directory.read(input, count * 8) || !footer.read(input, 4) ||
        sanm::checksum(directory.data) != footer.word())
        return false;

    auto next = std::make_shared<detail::AnimationIndex>();
    next->skeleton = &rig;
    next->seconds = seconds;
    next->pages.reserve(count);
    std::uint64_t offset = 16 + bytes;
    for (std::size_t n = 0; n < count; ++n) {
        const auto size = directory.word();
        if (size < 4 || size > sanm::maxBytes || size > static_cast<std::uint64_t>(end) - offset)
            return false;
        next->pages.push_back({offset, size, directory.word()});
        offset += size;
    }
    if (offset != static_cast<std::uint64_t>(end))
        return false;
    auto &timeline = next->timeline;
    timeline.resize_tracks(rig.bone_count());
    timeline.set_duration(duration);
    timeline.set_name(metadata.string());
    const auto events = metadata.word();
    if (!metadata.fits(events, 12))
        return false;
    timeline.events.resize(events);
    for (auto &event : timeline.events)
        event = {metadata.scalar(), metadata.word(), metadata.scalar()};
    const auto curves = metadata.word();
    if (curves > sanm::maxCurves || !metadata.fits(curves, 4))
        return false;
    timeline.curves.resize(curves);
    for (auto &curve : timeline.curves)
        curve.name = metadata.string();
    for (std::size_t i = 0; i < rig.bone_count(); ++i)
        if (rig.parents[i] == InvalidBone && !metadata.track(timeline.track(i)))
            return false;
    if (!metadata.done() || !timeline.valid_for(rig))
        return false;
    index_ = std::move(next);
    return true;
} catch (const std::ios_base::failure &) {
    return false;
}

const AnimationClip *AnimationStream::timeline() const noexcept {
    return index_ ? &index_->timeline : nullptr;
}

std::size_t AnimationStream::page_count() const noexcept {
    return index_ ? index_->pages.size() : 0;
}

std::size_t AnimationStream::page_index(float time) const noexcept {
    return index_ ? index_->locate(time) : 0;
}

bool AnimationStream::load(std::istream &input, float time, AnimationPage &page) const try {
    if (!index_)
        return false;
    const auto number = index_->locate(time);
    if (number >= page_count())
        return false;
    if (page.index_ == index_ && page.number_ == number)
        return true;

    const auto &record = index_->pages[number];
    input.clear();
    input.seekg(static_cast<std::streamoff>(record.offset));
    sanm::Reader reader;
    if (!reader.read(input, record.size) || sanm::checksum(reader.data) != record.checksum ||
        reader.word() != number)
        return false;

    const auto &rig = *index_->skeleton;
    AnimationClip samples(rig.bone_count());
    samples.set_duration(index_->timeline.duration());
    for (std::size_t i = 0; i < rig.bone_count(); ++i)
        if (rig.parents[i] != InvalidBone && !reader.track(samples.track(i)))
            return false;
    samples.curves.resize(index_->timeline.curves.size());
    for (auto &curve : samples.curves)
        if (!reader.channel(curve.keys, curve.interpolation, curve.tangents))
            return false;
    if (!reader.done() || !samples.valid_for(rig))
        return false;
    page.index_ = index_;
    page.number_ = number;
    page.samples_ = std::move(samples);
    return true;
} catch (const std::ios_base::failure &) {
    return false;
}

bool AnimationStream::read_take(std::istream &input, AnimationClip &out) const {
    AnimationPage page;
    if (page_count() != 1 || !load(input, 0, page))
        return false;
    AnimationClip clip = *timeline();
    for (size_t i = 0; i < clip.track_count(); ++i) {
        auto &t = page.samples_.track(i);
        if (!t.positions.empty() || !t.rotations.empty() || !t.scales.empty())
            clip.track(i) = std::move(t);
    }
    for (size_t i = 0; i < clip.curves.size(); ++i) {
        auto &curve = page.samples_.curves[i];
        curve.name = clip.curves[i].name;
        clip.curves[i] = std::move(curve);
    }
    out = std::move(clip);
    return true;
}

bool AnimationPage::covers(float time) const noexcept {
    return index_ && index_->locate(time) == number_;
}

bool AnimationPage::evaluate(Animator &player, const AnimationPage *outgoing) const noexcept {
    if (!covers(player.time()) || player.skeleton_ != index_->skeleton ||
        player.clip_ != &index_->timeline)
        return false;
    if (player.transitioning() && player.outgoing_) {
        if (!outgoing || !outgoing->covers(player.outgoing_time()) ||
            player.skeleton_ != outgoing->index_->skeleton ||
            player.outgoing_ != &outgoing->index_->timeline)
            return false;
        return player.evaluate_tracks(&samples_, &outgoing->samples_);
    }
    return player.evaluate_tracks(&samples_, nullptr);
}

float AnimationPage::sample_curve(std::size_t curve, float time, float fallback) const noexcept {
    return covers(time) ? samples_.sample_curve(curve, time, fallback) : fallback;
}

} // namespace shinkou::animation
