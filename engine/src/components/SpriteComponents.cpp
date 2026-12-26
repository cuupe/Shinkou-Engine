#include "shinkou/components/SpriteComponents.h"
#include "ParticleMotion2D.h"
#include <algorithm>
#include <charconv>

namespace shinkou::components {
namespace {
constexpr std::size_t maxTiles = 1u << 24;

void style_fields(PropertyBuilder &b, SpriteStyle &s, std::string &asset) {
    const auto save = PropertyFlags::Serialized;
    b.add("materialAsset", &asset);
    b.add("tint", &s.tint);
    b.add("opacity", &s.opacity, save, 0, 1, .01);
    b.add("columns", &s.columns, save, 1, 65536, 1);
    b.add("rows", &s.rows, save, 1, 65536, 1);
    b.add("flipX", &s.flipX);
    b.add("flipY", &s.flipY);
    b.add("layer", &s.layer, save, INT32_MIN, INT32_MAX, 1);
    b.add("order", &s.order, save, INT32_MIN, INT32_MAX, 1);
    b.add("mask", &s.mask, save, 0, UINT32_MAX, 1);
}
void sprite_fields(PropertyBuilder &b, Sprite &sprite, std::string &asset) {
    style_fields(b, sprite.style, asset);
    b.add("frame", &sprite.frame, PropertyFlags::Serialized, 0, UINT32_MAX, 1);
    b.add("size", &sprite.size);
    b.add("pivot", &sprite.pivot);
}

// Keep the grid atomic in the existing string property codec. The first two
// numbers are the dimensions, followed by (run length, frame) pairs.
bool read_grid(TilemapComponent &map, const PropertyValue &value) {
    const auto *text = std::get_if<std::string>(&value);
    if (!text)
        return false;
    auto *p = text->data();
    const auto *end = p + text->size();
    const auto read = [&](std::uint32_t &out) {
        while (p != end && *p == ' ')
            ++p;
        const auto result = std::from_chars(p, end, out);
        p = result.ptr;
        return result.ec == std::errc{} && (p == end || *p == ' ');
    };
    std::uint32_t w, h;
    if (!read(w) || !read(h) || std::uint64_t(w) * h > maxTiles)
        return false;
    const auto size = std::size_t(w) * h;
    std::vector<std::uint32_t> tiles;
    while (p != end) {
        std::uint32_t count, frame;
        if (!read(count) || !read(frame) || !count || count > size - tiles.size())
            return false;
        tiles.insert(tiles.end(), count, frame);
    }
    return map.set_tiles(w, h, std::move(tiles));
}
} // namespace

void SpriteRendererComponent::define_properties(PropertyBuilder &b) {
    sprite_fields(b, sprite, materialAsset);
}

void Camera2DComponent::define_properties(PropertyBuilder &b) {
    b.add("height", &height, PropertyFlags::Serialized, .0001, 1e9, .01);
    b.add("mask", &mask, PropertyFlags::Serialized, 0, UINT32_MAX, 1);
    b.add("priority", &priority, PropertyFlags::Serialized, INT32_MIN, INT32_MAX, 1);
    b.add("pixelSnap", &pixelSnap);
}

bool TilemapComponent::set_tiles(std::uint32_t w, std::uint32_t h,
                                 std::vector<std::uint32_t> tiles) {
    if ((!w != !h) || tiles.size() > maxTiles || tiles.size() != std::uint64_t(w) * h)
        return false;
    width_ = w;
    height_ = h;
    tiles_ = std::move(tiles);
    return true;
}
bool TilemapComponent::set_tile(std::uint32_t x, std::uint32_t y, std::uint32_t frame) noexcept {
    if (x >= width_ || y >= height_)
        return false;
    tiles_[std::size_t(y) * width_ + x] = frame;
    return true;
}
std::uint32_t TilemapComponent::tile(std::uint32_t x, std::uint32_t y) const noexcept {
    return x < width_ && y < height_ ? tiles_[std::size_t(y) * width_ + x] : empty;
}
void TilemapComponent::define_properties(PropertyBuilder &b) {
    style_fields(b, style, materialAsset);
    b.add("cellSize", &cellSize);
    b.add_custom("tiles", PropertyType::String, [this] {
        auto text = std::to_string(width_) + " " + std::to_string(height_);
        for (std::size_t i = 0; i < tiles_.size();) {
            auto end = i + 1;
            while (end < tiles_.size() && tiles_[end] == tiles_[i])
                ++end;
            text += " " + std::to_string(end - i) + " " + std::to_string(tiles_[i]);
            i = end;
        }
        return PropertyValue{std::move(text)};
    }, [this](const auto &value) { return read_grid(*this, value); },
    PropertyFlags::Serialized | PropertyFlags::Hidden);
}

namespace {
using Emitter = ParticleEmitter2DComponent;

template<class T, class Check>
bool replace_curve(std::vector<T> &curve, std::vector<T> keys, Check valid) {
    if (keys.size() > Emitter::maxCurveKeys) return false;
    float previous = -1;
    for (const auto &k : keys) {
        if (!(k.x >= 0 && k.x <= 1 && k.x > previous && valid(k))) return false;
        previous = k.x;
    }
    curve = std::move(keys);
    return true;
}

template<class T>
T sample(const std::vector<T> &curve, float t) noexcept {
    if (t <= curve.front().x) return curve.front();
    if (t >= curve.back().x) return curve.back();
    const auto it = std::upper_bound(curve.begin(), curve.end(), t,
                                    [](float u, const T &key) { return u < key.x; });
    const auto &a = *(it - 1);
    return a + (*it - a) * ((t - a.x) / (it->x - a.x));
}

template<class T>
void curve_field(PropertyBuilder &b, const char *name, Emitter &emitter,
                 const std::vector<T> &curve, bool (Emitter::*setter)(std::vector<T>)) {
    b.add_custom(name, PropertyType::Array, [&curve] {
        PropertyArray result;
        result.values.reserve(curve.size());
        for (const auto &key : curve) result.values.emplace_back(key);
        return PropertyValue{std::move(result)};
    }, [&emitter, setter](const PropertyValue &value) {
        const auto *array = std::get_if<PropertyArray>(&value);
        if (!array || array->values.size() > Emitter::maxCurveKeys) return false;
        std::vector<T> keys;
        keys.reserve(array->values.size());
        for (const auto &element : array->values) {
            const auto *key = std::get_if<T>(&element);
            if (!key) return false;
            keys.push_back(*key);
        }
        return (emitter.*setter)(std::move(keys));
    });
}

void reserve_particles(std::vector<Emitter::Particle> &particles, std::size_t required,
                       std::size_t limit) {
    if (particles.capacity() < required)
        particles.reserve(std::min(limit, std::max({required, particles.capacity() * 2,
                                                    std::size_t(16)})));
}

std::uint32_t atlas_frame(const Emitter &e, const Emitter::Particle &p, float t) noexcept {
    const auto &style = e.sprite.style;
    const auto atlas = std::min(std::uint64_t(style.columns) * style.rows,
                                std::uint64_t(UINT32_MAX) + 1);
    const auto first = e.sprite.frame;
    if (first >= atlas) return first; // SpriteBatch rejects out-of-atlas frames.
    const auto count = std::min<std::uint64_t>(atlas - first, e.frameCount);
    if (count <= 1) return first;
    const auto offset = p.frameOffset % count;
    const auto steps = e.framesPerSecond > 0 && std::isfinite(e.framesPerSecond)
                           ? std::floor(double(p.age) * e.framesPerSecond) : 0.;
    std::uint64_t index;
    if (e.frameMode == Emitter::Frames::Lifetime) {
        index = (std::min(count - 1, std::uint64_t(t * double(count))) + offset) % count;
    } else if (e.frameMode == Emitter::Frames::Once) {
        index = std::uint64_t(std::min(double(count - 1), steps + offset));
    } else {
        const auto period = e.frameMode == Emitter::Frames::PingPong ? (count - 1) * 2 : count;
        index = (std::uint64_t(std::fmod(steps, double(period))) + offset) % period;
        if (index >= count) index = period - index;
    }
    return first + std::uint32_t(index);
}
} // namespace

bool ParticleEmitter2DComponent::set_scale_curve(std::vector<math::Vec2> keys) {
    return replace_curve(scaleCurve_, std::move(keys), [](const auto &k) {
        return k.y >= 0 && k.y <= 1.e4f;
    });
}
bool ParticleEmitter2DComponent::set_opacity_curve(std::vector<math::Vec2> keys) {
    return replace_curve(opacityCurve_, std::move(keys), [](const auto &k) {
        return k.y >= 0 && k.y <= 1;
    });
}
bool ParticleEmitter2DComponent::set_color_curve(std::vector<math::Vec4> keys) {
    return replace_curve(colorCurve_, std::move(keys), [](const auto &k) {
        const auto channel = [](float v) { return v >= 0 && v <= 1.e4f; };
        return channel(k.y) && channel(k.z) && channel(k.w);
    });
}

ParticleEmitter2DComponent::Appearance
ParticleEmitter2DComponent::appearance(const Particle &p, std::uint32_t inheritedFrame) const noexcept {
    Appearance a{};
    const auto life = lifetime * p.lifetimeScale;
    if (!(life > 0 && std::isfinite(life) && p.age >= 0 && std::isfinite(p.age))) return a;
    const float t = std::min(p.age / life, 1.f);
    const float scale = scaleCurve_.empty() ? 1.f + (endScale - 1.f) * t : sample(scaleCurve_, t).y;
    const float fade = opacityCurve_.empty() ? 1.f + (endOpacity - 1.f) * t : sample(opacityCurve_, t).y;
    a.size = sprite.size * (scale * p.sizeScale);
    a.opacity = sprite.style.opacity * fade;
    a.tint = sprite.style.tint;
    if (!colorCurve_.empty()) {
        const auto color = sample(colorCurve_, t);
        a.tint = a.tint * math::Vec3{color.y, color.z, color.w};
    }
    a.rotation = p.rotation + p.spin * p.age;
    if (alignToVelocity && (p.velocity.x != 0 || p.velocity.y != 0))
        a.rotation += std::atan2(p.velocity.y, p.velocity.x);
    a.frame = frameCount ? atlas_frame(*this, p, t) : inheritedFrame;
    return a;
}

void ParticleEmitter2DComponent::define_properties(PropertyBuilder &b) {
    sprite_fields(b, sprite, materialAsset);
    const auto save = PropertyFlags::Serialized;
    b.add("velocity", &velocity);
    b.add("gravity", &gravity);
    b.add("spread", &spread, save, 0, 1e6, .01);
    b.add("rate", &rate, save, 0, 1e6, 1);
    b.add("lifetime", &lifetime, save, .0001, 86400, .01);
    b.add("endScale", &endScale, save, 0, 1e4, .01);
    b.add("endOpacity", &endOpacity, save, 0, 1, .01);
    b.add("capacity", &capacity, save, 0, maxParticles, 1);
    b.add("seed", &seed, save, 0, UINT32_MAX, 1);
    b.add("emitting", &emitting);
    b.add_enum("emission", &emission, {{0, "Continuous"}, {1, "Burst"}, {2, "Combined"}});
    b.add("startDelay", &startDelay, save, 0, 86400, .01);
    b.add("duration", &duration, save, 0, 86400, .01);
    b.add("burstCount", &burstCount, save, 0, maxParticles, 1);
    b.add("loop", &loop);
    b.add("paused", &paused);
    b.add_enum("shape", &shape, {{0, "Point"}, {1, "Box"}, {2, "Disk"}, {3, "Ring"}, {4, "Line"}});
    b.add("origin", &origin);
    b.add("shapeSize", &shapeSize);
    b.add("radius", &radius, save, 0, 1e6, .01);
    b.add("coneDegrees", &coneDegrees, save, 0, 360, 1);
    b.add("radialSpeed", &radialSpeed, save, -1e6, 1e6, .01);
    b.add("speedVariation", &speedVariation, save, 0, 1, .01);
    b.add("lifetimeVariation", &lifetimeVariation, save, 0, 1, .01);
    b.add("sizeVariation", &sizeVariation, save, 0, 1, .01);
    b.add("rotationDegrees", &rotationDegrees, save, -360, 360, 1);
    b.add("rotationSpread", &rotationSpread, save, 0, 360, 1);
    b.add("spinDegrees", &spinDegrees, save, -1e6, 1e6, 1);
    b.add("spinSpread", &spinSpread, save, 0, 1e6, 1);
    b.add("alignToVelocity", &alignToVelocity);
    b.add("wind", &wind);
    b.add("drag", &drag, save, 0, 1e6, .01);
    b.add("forceCenter", &forceCenter);
    b.add("radialForce", &radialForce, save, -1e6, 1e6, .01);
    b.add("tangentialForce", &tangentialForce, save, -1e6, 1e6, .01);
    b.add("forceRadius", &forceRadius, save, 0, 1e6, .01);
    b.add_enum("collision", &collision, {{0, "None"}, {1, "Bounce"}, {2, "Clamp"}, {3, "Kill"}});
    b.add("boundsMin", &boundsMin);
    b.add("boundsMax", &boundsMax);
    b.add("collisionRadius", &collisionRadius, save, 0, 1e6, .01);
    b.add("restitution", &restitution, save, 0, 1, .01);
    b.add("friction", &friction, save, 0, 1, .01);
    b.add_enum("frameMode", &frameMode, {{0, "Lifetime"}, {1, "Once"}, {2, "Loop"}, {3, "PingPong"}});
    b.add("frameCount", &frameCount, save, 0, UINT32_MAX, 1);
    b.add("framesPerSecond", &framesPerSecond, save, 0, 1e6, 1);
    b.add("randomStartFrame", &randomStartFrame);
    curve_field(b, "scaleCurve", *this, scaleCurve_, &Emitter::set_scale_curve);
    curve_field(b, "opacityCurve", *this, opacityCurve_, &Emitter::set_opacity_curve);
    curve_field(b, "colorCurve", *this, colorCurve_, &Emitter::set_color_curve);
    b.add_read_only("liveCount", PropertyType::UnsignedInteger, [this] {
        return PropertyValue{std::uint64_t(particles_.size())};
    });
}

void ParticleEmitter2DComponent::reset() noexcept {
    particles_.clear();
    sequence_ = 0;
    fraction_ = phase_ = delayElapsed_ = 0;
    started_ = false;
}
void ParticleEmitter2DComponent::restart() noexcept {
    reset();
    emitting = true;
    paused = false;
}
void ParticleEmitter2DComponent::stop(bool clear) noexcept {
    emitting = paused = false;
    if (clear) reset();
}
void ParticleEmitter2DComponent::apply_impulse(math::Vec2 delta) noexcept {
    if (!particle_detail::valid(delta)) return;
    for (auto &p : particles_) {
        const auto next = p.velocity + delta;
        if (particle_detail::valid(next)) p.velocity = next;
    }
}

void ParticleEmitter2DComponent::burst(std::uint32_t count) {
    const auto limit = std::min(capacity, maxParticles);
    const particle_detail::Spawner spawn{*this, sequence_};
    if (limit <= particles_.size() || !count || !spawn.ready()) return;
    count = std::min(count, limit - static_cast<std::uint32_t>(particles_.size()));
    reserve_particles(particles_, particles_.size() + count, limit);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto p = spawn.next();
        if (particle_detail::valid(p.position) && particle_detail::valid(p.velocity) &&
            std::isfinite(lifetime * p.lifetimeScale) && lifetime * p.lifetimeScale > 0)
            particles_.push_back(p);
    }
}

void ParticleEmitter2DComponent::on_update(Seconds dt) {
    simulate(dt);
}

void ParticleEmitter2DComponent::simulate(Seconds dt) {
    if (paused || dt < 0 || !std::isfinite(dt)) return;
    const particle_detail::Motion motion(*this);
    if (!motion.ready()) {
        reset();
        return;
    }
    const auto limit = std::min(capacity, maxParticles);
    if (particles_.size() > limit) particles_.resize(limit);
    // Stable compaction preserves alpha ordering, including after collisions.
    const particle_detail::Step step(dt, drag);
    const auto compact = [&](auto freeFlight) {
        std::size_t alive = 0;
        for (std::size_t i = 0; i < particles_.size(); ++i) {
            if (!motion.advance<decltype(freeFlight)::value>(particles_[i], step)) continue;
            if (i != alive) particles_[alive] = particles_[i];
            ++alive;
        }
        particles_.resize(alive);
    };
    if (!motion.field && !motion.walls && drag == 0) compact(std::true_type{});
    else compact(std::false_type{});
    if (!emitting || !(dt > 0) || !std::isfinite(startDelay) || !std::isfinite(duration)) return;

    const double wait = std::max(0., double(startDelay) - delayElapsed_);
    delayElapsed_ += std::min(wait, double(dt));
    if (wait > dt) return;
    const double elapsed = double(dt) - wait;
    const bool repeat = loop && duration > 0;
    const double active = !repeat && duration > 0
        ? std::min(elapsed, std::max(0., double(duration) - phase_)) : elapsed;
    // Particles age for the rest of a long frame after emission has stopped.
    const double tail = elapsed - active;
    double cycles = 0;
    if (repeat) {
        phase_ = std::fmod(phase_, double(duration));
        cycles = std::floor(active / duration);
        phase_ += std::fmod(active, double(duration));
        if (phase_ >= duration) {
            ++cycles;
            phase_ -= duration;
        }
    } else {
        phase_ += active;
    }
    if ((!repeat && duration > 0 && phase_ >= duration) ||
        (emission == Emission::Burst && duration <= 0))
        emitting = false;

    const double groups = cycles + (started_ ? 0 : 1);
    started_ = true;
    const auto room = limit - std::uint32_t(particles_.size());
    std::uint32_t continuous = 0, bursts = 0;
    if (emission != Emission::Burst && rate > 0 && std::isfinite(rate)) {
        const double total = fraction_ + active * rate;
        const auto whole = std::floor(total);
        fraction_ = total - whole;
        continuous = std::uint32_t(std::min(whole, double(room)));
    }
    if (emission != Emission::Continuous && burstCount)
        bursts = std::uint32_t(std::min(groups * burstCount, double(room)));
    const particle_detail::Spawner spawn{*this, sequence_};
    if ((!continuous && !bursts) || !spawn.ready()) return;

    // Select only the newest events that fit. Merge the two clocks backwards
    // for selection, then emit oldest first. Work never scales with missed loops.
    const auto rateAge = [&](unsigned i) { return tail + (i + fraction_) / rate; };
    const auto burstAge = [&](unsigned i) {
        return tail + (repeat ? phase_ + double(i / burstCount) * duration : active);
    };
    if (continuous + bursts > room) {
        unsigned a = 0, b = 0;
        while (a + b < room) {
            if (b == bursts || (a < continuous && rateAge(a) <= burstAge(b))) ++a;
            else ++b;
        }
        continuous = a;
        bursts = b;
    }
    reserve_particles(particles_, particles_.size() + continuous + bursts, limit);
    while (continuous || bursts) {
        const bool takeBurst = bursts && (!continuous || burstAge(bursts - 1) >= rateAge(continuous - 1));
        const float age = float(takeBurst ? burstAge(--bursts) : rateAge(--continuous));
        auto p = spawn.next();
        if (motion.advance(p, particle_detail::Step(age, drag)))
            particles_.push_back(p);
    }
}

void register_sprite_components(World &world) {
    world.register_component_type<SpriteRendererComponent>("SpriteRenderer");
    world.register_component_type<Camera2DComponent>("Camera2D");
    world.register_component_type<TilemapComponent>("Tilemap");
    world.register_component_type<ParticleEmitter2DComponent>("ParticleEmitter2D");
}
} // namespace shinkou::components
