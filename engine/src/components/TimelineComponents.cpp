#include "shinkou/components/TimelineComponents.h"
#include "shinkou/World.h"
#include "shinkou/animation/AnimationAsset.h"
#include <cmath>
#include <limits>
#include <unordered_map>

namespace shinkou::components {
namespace {
using animation::Interpolation;
enum Channel : std::uint8_t { Position = 1, Rotation = 2, Scale = 4 };

std::size_t channel_size(std::size_t count, Interpolation mode) noexcept {
    return 2 + count * (mode == Interpolation::CubicSpline ? 4 : 2);
}

bool same(math::Vec3 a, math::Vec3 b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}
bool same(math::Quat a, math::Quat b) noexcept {
    // Unit quaternions q and -q encode the same orientation. Allow rounding
    // from TransformComponent's second normalization of a sampled rotation.
    if (math::Dot(a, b) < 0)
        b = -b;
    constexpr float tolerance = 4 * std::numeric_limits<float>::epsilon();
    return math::LengthSquared(a - b) <= tolerance * tolerance;
}

// Quaternion tangents are derivatives, including zero, not rotations.
template <class T> auto tangent_value(T v) {
    if constexpr (std::is_same_v<T, math::Quat>)
        return math::Vec4{v.x, v.y, v.z, v.w};
    else
        return v;
}

template <class Key, class T>
void append_channel(PropertyArray &out, const std::vector<Key> &keys, Interpolation mode,
                    const std::vector<animation::Tangents<T>> &tangents) {
    out.values.emplace_back(EnumValue{static_cast<std::int64_t>(mode)});
    out.values.emplace_back(std::uint64_t{keys.size()});
    for (std::size_t i = 0; i < keys.size(); ++i) {
        out.values.emplace_back(double(keys[i].time));
        out.values.emplace_back(keys[i].value);
        if (mode == Interpolation::CubicSpline) {
            out.values.emplace_back(tangent_value(tangents[i].in));
            out.values.emplace_back(tangent_value(tangents[i].out));
        }
    }
}

struct Reader {
    const std::vector<PropertyElement> &data;
    std::size_t offset{};

    template <class T> bool read(T &v) {
        if (offset == data.size())
            return false;
        const auto &item = data[offset++];
        if constexpr (std::is_same_v<T, float>) {
            const auto *n = std::get_if<double>(&item);
            if (!n || std::abs(*n) > (std::numeric_limits<float>::max)())
                return false;
            v = static_cast<float>(*n);
        } else {
            const auto *p = std::get_if<T>(&item);
            if (!p)
                return false;
            v = *p;
        }
        return true;
    }

    template <class T> bool tangent(T &v) {
        if constexpr (std::is_same_v<T, math::Quat>) {
            math::Vec4 derivative;
            if (!read(derivative))
                return false;
            v = {derivative.x, derivative.y, derivative.z, derivative.w};
            return true;
        } else
            return read(v);
    }

    // Bound every allocation by the actual remaining input, including malformed counts.
    bool count(std::size_t &size, std::size_t stride) {
        std::uint64_t n{};
        if (!read(n) || n > (data.size() - offset) / stride)
            return false;
        size = static_cast<std::size_t>(n);
        return true;
    }

    template <class Key, class T>
    bool channel(std::vector<Key> &keys, Interpolation &mode,
                 std::vector<animation::Tangents<T>> &tangents) {
        EnumValue choice;
        if (!read(choice) || choice.value < 0 ||
            choice.value > static_cast<std::int64_t>(Interpolation::CubicSpline))
            return false;
        mode = static_cast<Interpolation>(choice.value);
        const bool cubic = mode == Interpolation::CubicSpline;
        std::size_t n{};
        if (!count(n, cubic ? 4 : 2))
            return false;
        keys.resize(n);
        if (cubic)
            tangents.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (!read(keys[i].time) || !read(keys[i].value))
                return false;
            if (cubic && (!tangent(tangents[i].in) || !tangent(tangents[i].out)))
                return false;
        }
        return true;
    }
};
} // namespace

std::shared_ptr<const TimelineResource> TimelineResource::publish(animation::AnimationClip clip) {
    const auto count = clip.track_count();
    if (!(clip.duration() > 0) || count > animation::InvalidBone ||
        (!count && clip.events.empty() && clip.curves.empty()))
        return {};
    std::shared_ptr<TimelineResource> plan(new TimelineResource);
    plan->channels_.reserve(count);
    // Duration, clip name, three counts and the event table.
    std::size_t size = 5 + clip.events.size() * 3;
    for (std::size_t i = 0; i < count; ++i) {
        const auto &t = clip.track(i);
        const auto mask = (t.positions.empty() ? 0 : Position) |
                          (t.rotations.empty() ? 0 : Rotation) | (t.scales.empty() ? 0 : Scale);
        if (!mask)
            return {};
        plan->channels_.push_back(static_cast<std::uint8_t>(mask));
        size += 1 + channel_size(t.positions.size(), t.positionInterpolation) +
                channel_size(t.rotations.size(), t.rotationInterpolation) +
                channel_size(t.scales.size(), t.scaleInterpolation);
    }
    for (const auto &curve : clip.curves) {
        if (curve.keys.empty())
            return {};
        size += 1 + channel_size(curve.keys.size(), curve.interpolation);
    }
    if (size > MaxPropertyArraySize)
        return {};
    plan->encodedSize_ = size;

    // Independent roots let us retain the native optimized sampler, cursors
    // and event traversal. An event-only sequence needs one private placeholder
    // for the native asset's non-empty skeleton contract.
    if (!count)
        clip.resize_tracks(1);
    animation::AnimationAsset asset;
    asset.skeleton.parents.assign(clip.track_count(), animation::InvalidBone);
    asset.skeleton.inverseBindMatrices.assign(clip.track_count(), math::Mat4::Identity());
    asset.clip = std::move(clip);
    plan->animation_ = animation::AnimationResource::publish(std::move(asset));
    if (!plan->animation_)
        return {};
    return plan;
}

Seconds TimelineResource::duration() const noexcept {
    return animation_->asset().clip.duration();
}
animation::AnimationClip TimelineResource::copy_clip() const {
    auto clip = animation_->asset().clip;
    clip.resize_tracks(track_count());
    return clip;
}

bool TimelinePlayerComponent::bind(std::shared_ptr<const TimelineResource> resource,
                                   const std::vector<ObjectRef> &targets) {
    if (!resource || (!targets.empty() && targets.size() != resource->track_count()))
        return false;
    std::unordered_map<ObjectId, std::uint8_t> written;
    std::vector<Slot> slots(resource->track_count());
    auto *owner = try_game_object();
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto id = targets[i].id;
        if (!id)
            continue;
        auto *object = owner ? owner->world().find_object(id) : nullptr;
        if (!object || object->destroy_requested())
            return false;
        if (targets.size() > 1) {
            auto &mask = written[id];
            if (mask & resource->channels_[i])
                return false;
            mask |= resource->channels_[i];
        }
        slots[i] = {targets[i], object};
    }
    if (!player_.bind_resource(resource->animation_))
        return false;
    resource_ = std::move(resource);
    slots_ = std::move(slots);
    revision_ = owner ? owner->world().composition_revision() : 0;
    return true;
}

void TimelinePlayerComponent::unbind() noexcept {
    player_.release();
    resource_.reset();
    slots_.clear();
}

bool TimelinePlayerComponent::set_target(std::size_t track, const GameObject &object) noexcept {
    if (track >= slots_.size() || !try_game_object() || object.destroy_requested() ||
        &game_object().world() != &object.world())
        return false;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (i != track && slots_[i].target.id == object.id() &&
            (resource_->channels_[i] & resource_->channels_[track]))
            return false;
    }
    slots_[track].target = {object.id()};
    revision_ = 0;
    return true;
}

bool TimelinePlayerComponent::clear_target(std::size_t track) noexcept {
    if (track >= slots_.size())
        return false;
    slots_[track] = {};
    return true;
}

ObjectRef TimelinePlayerComponent::target(std::size_t track) const noexcept {
    if (track >= slots_.size() || !try_game_object() || !slots_[track].target.id)
        return {};
    auto ref = slots_[track].target;
    const auto *object = game_object().world().find_object(ref.id);
    return object && !object->destroy_requested() ? ref : ObjectRef{};
}

void TimelinePlayerComponent::apply() noexcept {
    if (slots_.empty() || !is_active_and_enabled())
        return;
    auto &world = game_object().world();
    if (revision_ != world.composition_revision()) {
        for (auto &slot : slots_)
            slot.cached = slot.target.id ? world.find_object(slot.target.id) : nullptr;
        revision_ = world.composition_revision();
    }
    const auto &poses = player_.pose().local;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        auto *object = slots_[i].cached;
        if (!object || !object->active_in_hierarchy() || object->destroy_requested())
            continue;
        auto *transform = object->transform_component();
        if (!transform)
            continue;
        auto pose = transform->local;
        const auto &sample = poses[i];
        const auto mask = resource_->channels_[i];
        const bool p = (mask & Position) && !same(sample.position, pose.position);
        const bool r = (mask & Rotation) && !same(sample.rotation, pose.rotation);
        const bool s = (mask & Scale) && !same(sample.scale, pose.scale);
        if (!p && !r && !s)
            continue;
        if (p && !r && !s)
            transform->set_position(sample.position);
        else if (s && !p && !r)
            transform->set_scale(sample.scale);
        else {
            if (p)
                pose.position = sample.position;
            if (r)
                pose.rotation = sample.rotation;
            if (s)
                pose.scale = sample.scale;
            transform->set_local_transform(pose);
        }
    }
}

void TimelinePlayerComponent::play() noexcept {
    playing_ = true;
}
void TimelinePlayerComponent::pause() noexcept {
    playing_ = false;
    player_.advance(0);
}
void TimelinePlayerComponent::stop() noexcept {
    playing_ = false;
    player_.stop();
    apply();
}
bool TimelinePlayerComponent::restart() noexcept {
    if (!resource_ || !std::isfinite(speed))
        return false;
    play();
    return seek(speed < 0 ? duration() : 0);
}
bool TimelinePlayerComponent::seek(Seconds time) noexcept {
    if (!resource_ || !std::isfinite(time))
        return false;
    player_.seek(time);
    apply();
    return true;
}
float TimelinePlayerComponent::sample_curve(std::size_t index, float fallback) const noexcept {
    return player_.clip() ? player_.clip()->sample_curve(index, time(), fallback) : fallback;
}

void TimelinePlayerComponent::on_disable() {
    player_.advance(0);
}
void TimelinePlayerComponent::on_update(Seconds dt) {
    if (!resource_)
        return;
    if (!playing_ || !std::isfinite(speed) || mode > animation::PlaybackMode::PingPong) {
        player_.advance(0);
        return;
    }
    player_.set_speed(speed);
    player_.set_playback_mode(mode);
    player_.play();
    player_.update(dt);
    playing_ = player_.playing();
    apply();
}

// A single property commits the timeline and slot bindings atomically.
// Each channel is [interpolation, count, (time, value [, in, out])...].
PropertyValue TimelinePlayerComponent::encode() const {
    PropertyArray out;
    if (!resource_)
        return out;
    out.values.reserve(resource_->encodedSize_);
    const auto &clip = resource_->animation_->asset().clip;
    out.values.emplace_back(double(clip.duration()));
    out.values.emplace_back(std::string(clip.name()));
    out.values.emplace_back(std::uint64_t{slots_.size()});
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        out.values.emplace_back(target(i));
        const auto &track = clip.track(i);
        append_channel(out, track.positions, track.positionInterpolation, track.positionTangents);
        append_channel(out, track.rotations, track.rotationInterpolation, track.rotationTangents);
        append_channel(out, track.scales, track.scaleInterpolation, track.scaleTangents);
    }
    out.values.emplace_back(std::uint64_t{clip.events.size()});
    for (const auto &event : clip.events) {
        out.values.emplace_back(double(event.time));
        out.values.emplace_back(std::uint64_t{event.id});
        out.values.emplace_back(double(event.payload));
    }
    out.values.emplace_back(std::uint64_t{clip.curves.size()});
    for (const auto &curve : clip.curves) {
        out.values.emplace_back(curve.name);
        append_channel(out, curve.keys, curve.interpolation, curve.tangents);
    }
    return out;
}

bool TimelinePlayerComponent::decode(const PropertyValue &value) {
    const auto *array = std::get_if<PropertyArray>(&value);
    if (!array || !valid_property_value(value))
        return false;
    if (array->values.empty()) {
        unbind();
        return true;
    }
    Reader in{array->values};
    std::string name;
    float span{};
    std::size_t tracks{}, events{}, curves{};
    if (!in.read(span) || !in.read(name) || !in.count(tracks, 7))
        return false;
    animation::AnimationClip clip(tracks);
    clip.set_duration(span);
    clip.set_name(std::move(name));
    std::vector<ObjectRef> refs(tracks);
    for (std::size_t i = 0; i < tracks; ++i) {
        auto &track = clip.track(i);
        if (!in.read(refs[i]) ||
            !in.channel(track.positions, track.positionInterpolation, track.positionTangents) ||
            !in.channel(track.rotations, track.rotationInterpolation, track.rotationTangents) ||
            !in.channel(track.scales, track.scaleInterpolation, track.scaleTangents))
            return false;
    }
    if (!in.count(events, 3))
        return false;
    clip.events.resize(events);
    for (auto &event : clip.events) {
        std::uint64_t id{};
        if (!in.read(event.time) || !in.read(id) || id > UINT32_MAX || !in.read(event.payload))
            return false;
        event.id = static_cast<std::uint32_t>(id);
    }
    if (!in.count(curves, 3))
        return false;
    clip.curves.resize(curves);
    for (auto &curve : clip.curves) {
        if (!in.read(curve.name) || !in.channel(curve.keys, curve.interpolation, curve.tangents))
            return false;
    }
    return in.offset == in.data.size() && bind(TimelineResource::publish(std::move(clip)), refs);
}

void TimelinePlayerComponent::define_properties(PropertyBuilder &properties) {
    properties.add("playing", &playing_);
    properties.add("speed", &speed);
    properties.add_enum("mode", &mode, {{0, "Once"}, {1, "Loop"}, {2, "PingPong"}});
    properties.add_custom("timeline", PropertyType::Array, [this] { return encode(); },
                          [this](const PropertyValue &v) { return decode(v); });
    properties.add_read_only("time", PropertyType::Number, [this] { return make_property_value(time()); });
    properties.add_read_only("duration", PropertyType::Number,
                             [this] { return make_property_value(duration()); });
}

void register_timeline_components(World &world) {
    world.register_component_type<TimelinePlayerComponent>("TimelinePlayer");
}
} // namespace shinkou::components
