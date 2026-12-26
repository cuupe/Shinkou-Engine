#pragma once

#include "shinkou/World.h"
#include "shinkou/render/RenderTypes.h"

namespace shinkou::render {
class Renderer;
}

namespace shinkou::components {

// One material per atlas, not per sprite. The material owns the choice of
// shader, texture and sampler. GPU handles are rebound after loading a scene.
struct SpriteStyle {
    render::ResourceHandle material{};
    math::Vec3 tint{1, 1, 1};
    float opacity{1};
    std::uint32_t columns{1}, rows{1}, mask{1};
    std::int32_t layer{}, order{};
    bool flipX{}, flipY{};
};

struct Sprite {
    SpriteStyle style{};
    math::Vec2 size{1, 1}, pivot{.5f, .5f}; // normalized from lower left
    std::uint32_t frame{};
};

class SpriteRendererComponent final : public Component {
  public:
    std::string materialAsset;
    Sprite sprite;
    std::string_view type_name() const noexcept override { return "SpriteRenderer"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class Camera2DComponent final : public Component {
  public:
    float height{10};
    std::uint32_t mask{~0u};
    std::int32_t priority{};
    bool pixelSnap{};
    std::string_view type_name() const noexcept override { return "Camera2D"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class TilemapComponent final : public Component {
    std::uint32_t width_{}, height_{};
    std::vector<std::uint32_t> tiles_;

  public:
    static constexpr std::uint32_t empty = ~0u;
    SpriteStyle style;
    math::Vec2 cellSize{1, 1};
    std::string materialAsset;
    std::string_view type_name() const noexcept override { return "Tilemap"; }
    // Dense rows, lower-left origin. A failed replacement keeps the old map.
    bool set_tiles(std::uint32_t width, std::uint32_t height, std::vector<std::uint32_t> tiles);
    bool set_tile(std::uint32_t x, std::uint32_t y, std::uint32_t frame) noexcept;
    std::uint32_t tile(std::uint32_t x, std::uint32_t y) const noexcept;
    std::uint32_t width() const noexcept { return width_; }
    std::uint32_t height() const noexcept { return height_; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class ParticleEmitter2DComponent final : public Component {
  public:
    enum class Emission { Continuous, Burst, Combined };
    enum class Shape { Point, Box, Disk, Ring, Line };
    enum class Collision { None, Bounce, Clamp, Kill };
    enum class Frames { Lifetime, Once, Loop, PingPong };
    static constexpr std::uint32_t maxParticles = 1u << 20;
    static constexpr std::size_t maxCurveKeys = 64;

    struct Particle {
        math::Vec2 position{}, velocity{};
        float age{};
        float lifetimeScale{1}, sizeScale{1};
        float rotation{}, spin{}; // initial radians and radians/second
        std::uint32_t frameOffset{};
    };
    struct Appearance {
        math::Vec2 size;
        math::Vec3 tint;
        float opacity{}, rotation{};
        std::uint32_t frame{};
    };
    Sprite sprite;
    std::string materialAsset;
    math::Vec2 velocity{0, 1}, gravity{};
    float spread{1}, rate{10}, lifetime{1}, endScale{}, endOpacity{};
    std::uint32_t capacity{256}, seed{1};
    bool emitting{true};

    // Zero duration keeps continuous emission open. A burst fires once on
    // entry and at each loop boundary, never once per update.
    Emission emission{Emission::Continuous};
    float startDelay{}, duration{};
    std::uint32_t burstCount{1};
    bool loop{}, paused{};
    Shape shape{Shape::Point};
    math::Vec2 origin{}, shapeSize{1, 1}; // full box size, or oriented line vector
    float radius{1}, coneDegrees{}, radialSpeed{};
    float speedVariation{}, lifetimeVariation{}, sizeVariation{};
    float rotationDegrees{}, rotationSpread{}, spinDegrees{}, spinSpread{};
    bool alignToVelocity{};
    math::Vec2 wind{}, forceCenter{};
    float drag{}, radialForce{}, tangentialForce{}, forceRadius{};
    Collision collision{Collision::None};
    math::Vec2 boundsMin{-1, -1}, boundsMax{1, 1};
    float collisionRadius{}, restitution{.5f}, friction{};
    // A zero frame count inherits the ordinary sprite or SpriteAnimation.
    Frames frameMode{Frames::Lifetime};
    std::uint32_t frameCount{};
    float framesPerSecond{12};
    bool randomStartFrame{};

    // Normalized time in x. Remaining components hold a multiplier or RGB.
    // Invalid edits leave the old curve intact. Empty restores legacy fades.
    bool set_scale_curve(std::vector<math::Vec2> keys);
    bool set_opacity_curve(std::vector<math::Vec2> keys);
    bool set_color_curve(std::vector<math::Vec4> keys);
    const auto &scale_curve() const noexcept { return scaleCurve_; }
    const auto &opacity_curve() const noexcept { return opacityCurve_; }
    const auto &color_curve() const noexcept { return colorCurve_; }
    Appearance appearance(const Particle &, std::uint32_t inheritedFrame) const noexcept;

    // Particles are local to the emitter. Dropping excess spawns bounds work
    // after a hitch and avoids a catch-up burst on the next frame.
    void burst(std::uint32_t count);
    void simulate(Seconds dt);
    void apply_impulse(math::Vec2 deltaVelocity) noexcept;
    void pause() noexcept { paused = true; }
    void resume() noexcept { paused = false; }
    void stop(bool clear = false) noexcept;
    void restart() noexcept;
    void reset() noexcept;
    bool finished() const noexcept { return !emitting && particles_.empty(); }
    const std::vector<Particle> &particles() const noexcept { return particles_; }
    std::string_view type_name() const noexcept override { return "ParticleEmitter2D"; }

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds dt) override;

  private:
    std::vector<math::Vec2> scaleCurve_, opacityCurve_;
    std::vector<math::Vec4> colorCurve_;
    std::vector<Particle> particles_;
    std::uint32_t sequence_{};
    double fraction_{}, delayElapsed_{}, phase_{};
    bool started_{};
};

struct SpriteVertex {
    math::Vec2 position, uv;
    math::Vec4 color;
};

struct SpriteRun {
    render::ResourceHandle material;
    std::uint32_t firstIndex{}, indexCount{};
};

// Reuse one batch per view. Extract reads the last refreshed XY world matrices.
// Native ECS can supply Sprite + ecs::LocalToWorld directly.
class SpriteBatch {
    struct Source {
        const SpriteStyle *style;
        const math::Mat4 *matrix;
        const Sprite *sprite;
        const TilemapComponent *map;
        const ParticleEmitter2DComponent *emitter;
        std::uint64_t id;
        std::uint32_t frame;
    };
    std::vector<Source> sources_;
    std::vector<SpriteVertex> vertices_;
    std::vector<std::uint32_t> indices_;
    std::vector<SpriteRun> runs_;
    std::uint32_t width_{}, height_{};

  public:
    // A null camera selects the highest priority active Camera2D. With no
    // camera the view is centered at zero and one world unit equals one pixel.
    bool extract(const World &, std::uint32_t width, std::uint32_t height,
                 const Camera2DComponent *camera = nullptr);
    const std::vector<SpriteVertex> &vertices() const noexcept { return vertices_; }
    const std::vector<std::uint32_t> &indices() const noexcept { return indices_; }
    const std::vector<SpriteRun> &runs() const noexcept { return runs_; }
    // Adds a graph pass with an immutable snapshot. Target can be graph-local
    // or persistent. Invalid handles are rejected before recording any draws.
    bool submit(render::Renderer &, render::ResourceHandle target, bool clear = false) const;
    // Default textured shader pair. Applications may use their own shader
    // handles with pipeline() as long as they consume the SpriteVertex layout.
    static render::ShaderDesc vertex_shader();
    static render::ShaderDesc fragment_shader();
    static render::MaterialDesc atlas(render::ResourceHandle pipeline,
                                      render::ResourceHandle texture,
                                      render::ResourceHandle sampler);
    static render::PipelineDesc pipeline(render::ResourceHandle vertex,
                                         render::ResourceHandle fragment);
};

void register_sprite_components(World &);
} // namespace shinkou::components
