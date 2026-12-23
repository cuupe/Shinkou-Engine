#include "shinkou/animation/AnimationStream.h"

#include "AnimationBinary.h"
#include <algorithm>
#include <cmath>

namespace shinkou::animation {
namespace detail {

struct AnimationIndex {
    struct Page {
        std::uint64_t offset;
        std::uint32_t size, checksum;
    };
    const Skeleton *skeleton{};
    std::shared_ptr<const Skeleton> owned;
    std::unique_ptr<AvatarProfile> profile;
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

// SANM v1 and v2: 16-byte prefix, metadata, time-ordered pages, then a directory of
// (byte size, checksum) pairs and its checksum. All fields are little-endian.
// v2 inserts the full rig and profile immediately after the metadata signature.
// The directory at EOF lets the baker emit one bounded page at a time without seeking.
constexpr std::uint32_t magic = 0x4d4e4153, version = 1;
constexpr std::size_t maxPages = 65536, maxCurves = 65536;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

std::size_t page_count(float duration, float seconds) noexcept {
    if (!math::IsFinite(duration) || duration < 0 || !math::IsFinite(seconds) || seconds <= 0)
        return 0;
    const double count = std::ceil(double(duration) / seconds);
    return count > maxPages ? 0 : (std::max)(std::size_t{1}, static_cast<std::size_t>(count));
}

} // namespace animation_stream
} // namespace detail

namespace sanm = detail::animation_stream;

static bool write_stream(std::ostream &output, const Skeleton &rig, const AnimationClip &clip,
                         float pageSeconds, const AvatarProfile *profile) try {
    const auto count = sanm::page_count(clip.duration(), pageSeconds);
    std::uint32_t signature;
    if (!count || !clip.valid_for(rig) || clip.curves.size() > sanm::maxCurves ||
        clip.events.size() > sanm::maxBytes / 12 || !sanm::rig_signature(rig, signature))
        return false;

    sanm::Writer metadata;
    metadata.word(static_cast<std::uint32_t>(rig.bone_count()));
    metadata.word(signature);
    if (profile && (!profile->valid_for(rig) || !sanm::encode_rig(metadata, rig) ||
                    !sanm::encode_profile(metadata, *profile)))
        return false;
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
    prefix.word(profile ? 2 : sanm::version);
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

bool bake_animation(std::ostream &out, const Skeleton &s, const AnimationClip &clip,
                    float seconds) {
    return write_stream(out, s, clip, seconds, nullptr);
}
bool write_animation(std::ostream &out, const Skeleton &s, const AnimationClip &clip,
                     const AvatarProfile &profile, float seconds) {
    return write_stream(out, s, clip, seconds, &profile);
}
bool AnimationStream::open(std::istream &input, const Skeleton &rig) {
    return open_impl(input, &rig);
}
bool AnimationStream::open(std::istream &input) {
    return open_impl(input, nullptr);
}
const Skeleton *AnimationStream::skeleton() const noexcept {
    return index_ ? index_->skeleton : nullptr;
}
const AvatarProfile *AnimationStream::profile() const noexcept {
    return index_ ? index_->profile.get() : nullptr;
}
bool AnimationStream::open_impl(std::istream &input, const Skeleton *external) try {
    input.clear();
    input.seekg(0, std::ios::end);
    const std::streamoff length = input.tellg();
    if (length < 16)
        return false;
    input.seekg(0);
    sanm::Reader prefix, metadata;
    if (!prefix.read(input, 16) || prefix.word() != sanm::magic)
        return false;
    auto version = prefix.word();
    if (version != 2 && (version != sanm::version || !external))
        return false;
    const auto bytes = prefix.word();
    if (bytes > length - 16 || !metadata.read(input, bytes) ||
        sanm::checksum(metadata.data) != prefix.word())
        return false;
    const auto bones = metadata.word(), signature = metadata.word();
    auto next = std::make_shared<detail::AnimationIndex>();
    auto matches = [&](const Skeleton &s) {
        std::uint32_t value;
        return s.bone_count() == bones && s.valid() && sanm::rig_signature(s, value) &&
               value == signature;
    };
    if (external && !matches(*external))
        return false;
    if (version == 2) {
        auto owned = std::make_shared<Skeleton>();
        next->profile = std::make_unique<AvatarProfile>();
        if (!sanm::decode_rig(metadata, *owned) || !matches(*owned) ||
            !sanm::decode_profile(metadata, *owned, *next->profile))
            return false;
        if (!external)
            next->owned = std::move(owned);
    }
    const auto &rig = external ? *external : *next->owned;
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
    if (!index_ || index_->pages.back().offset + index_->pages.back().size > (256u << 20))
        return false;
    AnimationClip clip = *timeline();
    for (std::size_t n = 0; n < page_count(); ++n) {
        AnimationPage page;
        // Page ownership is [begin,end), including duration on the final page.
        const double begin = n * double(index_->seconds), end = (n + 1) * double(index_->seconds);
        float t = float(begin);
        if (t < begin)
            t = std::nextafter(t, std::numeric_limits<float>::infinity());
        if (!load(input, t, page) || page.number_ != n)
            return false;
        auto merge = [&](auto &keys, auto &mode, auto &tangents, auto &src, auto kind,
                         auto &derivatives) {
            if (n && mode != kind)
                return false;
            mode = kind;
            if (page_count() == 1) {
                keys = std::move(src);
                tangents = std::move(derivatives);
                return true;
            }
            for (std::size_t j = 0; j < src.size(); ++j) {
                if (src[j].time < begin || (src[j].time >= end && n + 1 < page_count()))
                    continue;
                keys.push_back(src[j]);
                if (!derivatives.empty())
                    tangents.push_back(derivatives[j]);
            }
            return true;
        };
        for (size_t i = 0; i < clip.track_count(); ++i) {
            if (index_->skeleton->parents[i] == InvalidBone)
                continue;
            auto &d = clip.track(i), &src = page.samples_.track(i);
            if (!merge(d.positions, d.positionInterpolation, d.positionTangents, src.positions,
                       src.positionInterpolation, src.positionTangents) ||
                !merge(d.rotations, d.rotationInterpolation, d.rotationTangents, src.rotations,
                       src.rotationInterpolation, src.rotationTangents) ||
                !merge(d.scales, d.scaleInterpolation, d.scaleTangents, src.scales,
                       src.scaleInterpolation, src.scaleTangents))
                return false;
        }
        for (size_t i = 0; i < clip.curves.size(); ++i) {
            auto &d = clip.curves[i], &src = page.samples_.curves[i];
            if (!merge(d.keys, d.interpolation, d.tangents, src.keys, src.interpolation,
                       src.tangents))
                return false;
        }
    }
    if (!clip.valid_for(*index_->skeleton))
        return false;
    out = std::move(clip);
    return true;
}
bool read_animation(std::istream &input, AnimationAsset &out) {
    AnimationStream reader;
    AnimationClip clip;
    if (!reader.open(input) || !reader.read_take(input, clip))
        return false;
    out = {*reader.skeleton(), *reader.profile(), std::move(clip)};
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
