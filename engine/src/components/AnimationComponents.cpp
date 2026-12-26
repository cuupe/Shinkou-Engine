#include "shinkou/components/AnimationComponents.h"
#include "shinkou/World.h"
#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/components/IkComponents.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace shinkou::components {
namespace {
using animation::PlaybackMode;
constexpr auto maxFrame = (std::numeric_limits<std::uint32_t>::max)();

void playback_properties(PropertyBuilder &properties, bool &playing, float &speed,
                         PlaybackMode &mode) {
    properties.add("playing", &playing);
    properties.add("speed", &speed, PropertyFlags::Serialized, -1000, 1000, .1);
    properties.add_enum("mode", &mode, {{0, "Once"}, {1, "Loop"}, {2, "PingPong"}});
}

bool valid_transform(const math::Transform &t) noexcept {
    const auto finite = [](math::Vec3 v) {
        return math::IsFinite(v.x) && math::IsFinite(v.y) && math::IsFinite(v.z);
    };
    const float length2 = math::LengthSquared(t.rotation);
    return finite(t.position) && finite(t.scale) && math::IsFinite(length2) &&
           length2 > math::Epsilon * math::Epsilon;
}

void write_transform(GameObject &target, const math::Transform &next) noexcept {
    auto *transform = target.transform_component();
    if (!transform)
        return;
    const auto same = [](math::Vec3 a, math::Vec3 b) {
        return a.x == b.x && a.y == b.y && a.z == b.z;
    };
    const auto &old = transform->local;
    if (same(old.position, next.position) && same(old.scale, next.scale)) {
        // Re-normalizing a unit quaternion in TransformComponent can change it by a few ulps.
        const auto q = math::Dot(old.rotation, next.rotation) < 0 ? -next.rotation : next.rotation;
        constexpr float tolerance = 4 * std::numeric_limits<float>::epsilon();
        if (math::LengthSquared(old.rotation - q) <= tolerance * tolerance)
            return;
    }
    transform->set_local_transform(next);
}

// 'period' includes the return leg for ping-pong. Reduce the delta before adding
// it so a very large whole number of loops cannot erase the fractional phase.
void advance(double &phase, double delta, double period, PlaybackMode mode, bool &playing) noexcept {
    if (mode == PlaybackMode::Once) {
        phase = std::clamp(phase + delta, 0.0, period);
        if ((delta > 0 && phase == period) || (delta < 0 && phase == 0))
            playing = false;
        return;
    }
    if (std::abs(delta) >= period)
        delta = std::fmod(delta, period);
    phase += delta;
    if (phase < 0)
        phase += period;
    if (phase >= period)
        phase = std::fmod(phase, period); // period may have shrunk since the previous tick
}

double sprite_period(std::uint32_t count, PlaybackMode mode) noexcept {
    return mode == PlaybackMode::PingPong && count > 1 ? 2.0 * (count - 1) : count;
}
} // namespace

bool AnimatorComponent::bind(std::shared_ptr<const animation::AnimationResource> resource) {
    if (!resource)
        return false;
    if (player())
        sockets_.clear();
    reset_ik();
    profile_ = &resource->asset().profile;
    if (!std::holds_alternative<animation::Animator>(driver_))
        driver_.emplace<animation::Animator>();
    std::get<animation::Animator>(driver_).bind_resource(std::move(resource));
    prepare_ik();
    frame_ = 0;
    return true;
}

bool AnimatorComponent::bind(animation::AnimationController controller) {
    if (!controller.animator().clip() || !controller.animator().skeleton())
        return false;
    if (player())
        sockets_.clear();
    reset_ik();
    driver_ = std::move(controller);
    prepare_ik();
    frame_ = 0;
    return true;
}

void AnimatorComponent::unbind() noexcept {
    reset_ik();
    driver_.emplace<animation::Animator>();
    sockets_.clear();
    frame_ = 0;
}

const animation::Animator *AnimatorComponent::player() const noexcept {
    if (const auto *driver = std::get_if<animation::AnimationController>(&driver_))
        return &driver->animator();
    const auto &actor = std::get<animation::Animator>(driver_);
    return actor.skeleton() ? &actor : nullptr;
}

animation::AnimationController *AnimatorComponent::controller() noexcept {
    return std::get_if<animation::AnimationController>(&driver_);
}

bool AnimatorComponent::set_root_motion(animation::BoneIndex root, bool removeFromPose) noexcept {
    const auto ok = std::visit([&](auto &driver) { return driver.set_root_motion(root, removeFromPose); },
                               driver_);
    if (ok)
        ikApplied_ = false; // The driver just evaluated an unmodified pose.
    return ok;
}

bool AnimatorComponent::bind_bone(animation::BoneIndex bone, GameObject &child) {
    const auto *actor = player();
    if (!actor || !try_game_object() || child.parent() != try_game_object() ||
        child.destroy_requested() || !child.transform_component() ||
        bone >= actor->pose().model.size())
        return false;
    for (auto &socket : sockets_)
        if (socket.target == child.id()) {
            socket.bone = bone;
            return true;
        }
    sockets_.push_back({child.id(), bone});
    return true;
}

bool AnimatorComponent::unbind_bone(const GameObject &child) noexcept {
    if (!try_game_object() || &game_object().world() != &child.world())
        return false;
    const auto it = std::find_if(sockets_.begin(), sockets_.end(),
                                 [&](const Socket &socket) { return socket.target == child.id(); });
    if (it == sockets_.end())
        return false;
    sockets_.erase(it);
    return true;
}

bool AnimatorComponent::seek(Seconds time) noexcept {
    auto *actor = std::get_if<animation::Animator>(&driver_);
    if (!actor || !actor->clip() || !math::IsFinite(time))
        return false;
    actor->seek(time);
    ikApplied_ = false;
    if (is_active_and_enabled()) {
        solve_ik(true);
        publish_sockets(actor->pose());
    }
    return true;
}

void AnimatorComponent::clear_step() noexcept {
    if (auto *driver = controller())
        driver->clear_step();
    else
        std::get<animation::Animator>(driver_).advance(0);
}

void AnimatorComponent::on_disable() {
    clear_step();
    if (!ikSource_.model.empty())
        if (auto *feet = game_object().get_component<FootIKComponent>())
            feet->reset();
}

void AnimatorComponent::on_update(Seconds dt) {
    const auto *actor = player();
    if (!actor)
        return;
    const double delta = static_cast<double>(dt) * speed;
    if (!playing || !std::isfinite(delta) ||
        std::abs(delta) > (std::numeric_limits<float>::max)()) {
        clear_step();
        return;
    }
    bool sample = interval == 1 || (interval && frame_ % interval == phase % interval);
    ++frame_;
    const auto step = static_cast<float>(delta);
    if (ikApplied_)
        swap_ik_pose();
    if (auto *driver = controller()) {
        // A finished state may still have outgoing transitions.
        if (sample)
            driver->update(step);
        else
            driver->advance(step);
    } else {
        auto &clip = std::get<animation::Animator>(driver_);
        clip.set_playback_mode(mode);
        clip.play();
        if (sample)
            clip.update(step);
        else
            clip.advance(step);
        if (!clip.playing()) {
            playing = false;
            // A once-only clip can finish on a skipped tick. Publish its final pose.
            if (interval && !sample) {
                clip.evaluate();
                sample = true;
            }
        }
    }

    auto &owner = game_object();
    if (applyRootMotion && owner.transform_component()) {
        const auto &motion = actor->root_motion();
        const auto &t = motion.translation;
        const auto &r = motion.rotation;
        if (t.x || t.y || t.z || r.x || r.y || r.z) {
            auto local = owner.transform_component()->local;
            local.position += math::Rotate(local.rotation, local.scale * t);
            local.rotation = local.rotation * r;
            owner.transform_component()->set_local_transform(local);
        }
    }
    if (sample) {
        ikApplied_ = false;
        solve_ik(false);
        publish_sockets(actor->pose());
    } else if (ikApplied_) {
        // Keep the last solved display pose until the next scheduled sample.
        swap_ik_pose();
    }
}

void AnimatorComponent::publish_sockets(const animation::Pose &pose) noexcept {
    if (sockets_.empty())
        return;
    auto &owner = game_object();
    const auto &models = pose.model;
    const auto expired = [&](const Socket &socket) {
        auto *child = owner.world().find_object(socket.target);
        if (!child || child->destroy_requested() || child->parent() != &owner ||
            socket.bone >= models.size())
            return true;
        math::Transform local;
        if (child->active_in_hierarchy() && math::Decompose(models[socket.bone], local))
            write_transform(*child, local);
        return false;
    };
    sockets_.erase(std::remove_if(sockets_.begin(), sockets_.end(), expired), sockets_.end());
}

void AnimatorComponent::define_properties(PropertyBuilder &properties) {
    properties.add_asset("asset", &asset);
    playback_properties(properties, playing, speed, mode);
    properties.add("interval", &interval, PropertyFlags::Serialized, 0, maxFrame, 1);
    properties.add("phase", &phase, PropertyFlags::Serialized, 0, maxFrame, 1);
    properties.add("applyRootMotion", &applyRootMotion);
    properties.add_custom("sockets", PropertyType::Array, [this] {
        PropertyArray data;
        data.values.reserve(sockets_.size() * 2);
        for (const auto &socket : sockets_) {
            auto *child = game_object().world().find_object(socket.target);
            if (child && !child->destroy_requested() && child->parent() == try_game_object()) {
                data.values.emplace_back(ObjectRef{socket.target});
                data.values.emplace_back(std::uint64_t{socket.bone});
            }
        }
        return PropertyValue{std::move(data)};
    }, [this](const PropertyValue &value) {
        const auto *data = std::get_if<PropertyArray>(&value);
        if (!data || data->values.size() % 2 || data->values.size() > MaxPropertyArraySize)
            return false;
        std::vector<Socket> next;
        next.reserve(data->values.size() / 2);
        std::unordered_set<ObjectId> seen;
        const auto *actor = player();
        for (std::size_t i = 0; i < data->values.size(); i += 2) {
            const auto *ref = std::get_if<ObjectRef>(&data->values[i]);
            const auto *bone = std::get_if<std::uint64_t>(&data->values[i + 1]);
            if (!ref || !try_game_object() || !bone || *bone >= animation::InvalidBone ||
                (actor && *bone >= actor->pose().model.size()) || !seen.insert(ref->id).second)
                return false;
            auto *child = game_object().world().find_object(ref->id);
            if (!child || child->destroy_requested() || child->parent() != try_game_object() ||
                !child->transform_component())
                return false;
            next.push_back({ref->id, static_cast<animation::BoneIndex>(*bone)});
        }
        sockets_ = std::move(next);
        return true;
    });
}

bool TransformAnimationComponent::set_keys(std::vector<TransformKey> keys) {
    float previous = 0;
    for (const auto &key : keys) {
        if (!(key.time > previous && key.time < 1) || !valid_transform(key.value))
            return false;
        previous = key.time;
    }
    keys_ = std::move(keys);
    return true;
}

void TransformAnimationComponent::sample() noexcept {
    if (!try_game_object() || !valid_transform(from) || !valid_transform(to))
        return;
    const auto t = static_cast<float>(phase_ / duration);
    const auto time = t > 1 ? 2 - t : t;
    const auto next = std::upper_bound(
        keys_.begin(), keys_.end(), time,
        [](float value, const TransformKey &key) { return value < key.time; });
    const auto &a = next == keys_.begin() ? from : (next - 1)->value;
    const auto &b = next == keys_.end() ? to : next->value;
    const float begin = next == keys_.begin() ? 0 : (next - 1)->time;
    const float end = next == keys_.end() ? 1 : next->time;
    write_transform(game_object(), math::Blend(a, b, (time - begin) / (end - begin)));
}

bool TransformAnimationComponent::seek(Seconds time) noexcept {
    if (!math::IsFinite(time) || !math::IsFinite(duration) || duration <= 0)
        return false;
    phase_ = std::clamp(time, 0.f, duration);
    sample();
    return true;
}

void TransformAnimationComponent::on_update(Seconds dt) {
    if (!playing || !math::IsFinite(speed) || !math::IsFinite(duration) || duration <= 0)
        return;
    const double period = mode == PlaybackMode::PingPong ? 2.0 * duration : duration;
    advance(phase_, static_cast<double>(dt) * speed, period, mode, playing);
    sample();
}

void TransformAnimationComponent::define_properties(PropertyBuilder &properties) {
    auto endpoint = [&](const char *name, math::Transform &field) {
        properties.add_custom(
            name, PropertyType::Transform, [&field] { return PropertyValue{field}; },
            [&field](const PropertyValue &value) {
                const auto *transform = std::get_if<math::Transform>(&value);
                if (!transform || !valid_transform(*transform))
                    return false;
                field = *transform;
                return true;
            });
    };
    endpoint("from", from);
    endpoint("to", to);
    properties.add_custom("keys", PropertyType::Array, [this] {
        PropertyArray data;
        data.values.reserve(keys_.size() * 2);
        for (const auto &key : keys_) {
            data.values.emplace_back(static_cast<double>(key.time));
            data.values.emplace_back(key.value);
        }
        return PropertyValue{std::move(data)};
    }, [this](const PropertyValue &value) {
        const auto *data = std::get_if<PropertyArray>(&value);
        if (!data || data->values.size() % 2 || data->values.size() > MaxPropertyArraySize)
            return false;
        std::vector<TransformKey> next;
        next.reserve(data->values.size() / 2);
        for (std::size_t i = 0; i < data->values.size(); i += 2) {
            const auto *time = std::get_if<double>(&data->values[i]);
            const auto *pose = std::get_if<math::Transform>(&data->values[i + 1]);
            if (!time || !(*time > 0 && *time < 1) || !pose)
                return false;
            next.push_back({static_cast<float>(*time), *pose});
        }
        return set_keys(std::move(next));
    });
    properties.add("duration", &duration, PropertyFlags::Serialized, .000001, 86400, .01);
    playback_properties(properties, playing, speed, mode);
}

bool SpriteAnimationComponent::seek(Seconds time) noexcept {
    if (!math::IsFinite(time) || !math::IsFinite(framesPerSecond) || framesPerSecond <= 0 ||
        !frameCount)
        return false;
    const double period = sprite_period(frameCount, mode);
    phase_ = std::clamp(static_cast<double>(time) * framesPerSecond, 0.0, period);
    return true;
}

std::uint32_t SpriteAnimationComponent::frame() const noexcept {
    if (frameCount <= 1)
        return firstFrame;
    const double period = sprite_period(frameCount, mode);
    double offset = std::floor(std::min(phase_, period));
    if (mode == PlaybackMode::PingPong && offset >= frameCount)
        offset = period - offset;
    const auto limit = std::min(frameCount - 1, maxFrame - firstFrame);
    return firstFrame + static_cast<std::uint32_t>(std::min(offset, static_cast<double>(limit)));
}

void SpriteAnimationComponent::on_update(Seconds dt) {
    if (!playing || !math::IsFinite(speed) || !math::IsFinite(framesPerSecond) ||
        framesPerSecond <= 0 || !frameCount)
        return;
    advance(phase_, static_cast<double>(dt) * speed * framesPerSecond,
            sprite_period(frameCount, mode), mode, playing);
}

void SpriteAnimationComponent::define_properties(PropertyBuilder &properties) {
    properties.add("firstFrame", &firstFrame, PropertyFlags::Serialized, 0, maxFrame, 1);
    properties.add("frameCount", &frameCount, PropertyFlags::Serialized, 1, maxFrame, 1);
    properties.add("framesPerSecond", &framesPerSecond, PropertyFlags::Serialized, .000001, 1e6, 1);
    playback_properties(properties, playing, speed, mode);
    properties.add_read_only("frame", PropertyType::UnsignedInteger,
                             [this] { return make_property_value(frame()); });
}

void register_animation_components(World &world) {
    world.register_component_type<AnimatorComponent>("Animator");
    world.register_component_type<TransformAnimationComponent>("TransformAnimation");
    world.register_component_type<SpriteAnimationComponent>("SpriteAnimation");
}
} // namespace shinkou::components
