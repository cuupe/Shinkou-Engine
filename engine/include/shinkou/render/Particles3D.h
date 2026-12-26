#pragma once

#include "shinkou/render/RenderTypes.h"
#include <memory>
#include <string>
#include <vector>

namespace shinkou::render {
class Renderer;
class RenderGraph;
struct RenderView;

enum class ParticleSimulation3D { Automatic, Cpu, Compute };
enum class ParticleShape3D { Billboard, Mesh, Ribbon };

// Piecewise linear over normalized age. Emission is in scene-linear HDR units.
struct ParticleKey3D {
    float time{};
    float size{1}, emission{1};
    math::Vec4 color{1, 1, 1, 1};
};

struct ParticleEmitter3D {
    ParticleSimulation3D simulation{ParticleSimulation3D::Automatic};
    ParticleShape3D shape{ParticleShape3D::Billboard};
    std::uint32_t capacity{16384}, seed{1};
    float rate{100}, lifetime{2};
    math::Vec3 position{}, velocity{0, 1, 0}, positionSpread{}, velocitySpread{};
    // A ribbon connects consecutive blade segments [position, position + blade].
    math::Vec3 blade{0, 1, 0};
    float spin{}; // radians/second around billboard normal or local mesh Y
    std::vector<ParticleKey3D> curve{{0, .1f, 1, {1, 1, 1, 1}}, {1, .05f, 1, {1, 1, 1, 0}}};
    math::Vec3 acceleration{}, fieldCenter{}, vortexAxis{0, 1, 0};
    float drag{}, attraction{}, vortex{}, fieldRadius{1};
    float turbulence{}, frequency{1};
    bool collidePlane{}, collideDepth{};
    math::Vec3 planeNormal{0, 1, 0};
    float planeOffset{}; // dot(normal, position) >= offset + radius
    float collisionRadius{.02f}, restitution{.35f}, friction{.1f};
    float depthSoftness{.03f}; // damping band in front of the depth contact
    float softDistance{.05f};  // world distance to fade against opaque depth
    bool additive{true};
    // Depth-reconstructed surface lighting. A zero radius or budget disables it.
    float lightRadius{}, lightIntensity{1};
    std::uint32_t maxLights{64};
    ResourceHandle texture{}; // optional linear RGBA sprite, borrowed
    MeshDraw mesh{};          // borrowed PbrMeshVertex geometry when shape == Mesh
};

struct ParticleState3D {
    math::Vec3 position{};
    float age{};
    math::Vec3 velocity{};
    float rotation{};
    math::Vec3 blade{};
    float reserved{};
};

// Optional CPU image for CPU depth collision. Rows run top to bottom, z in [0,1].
struct ParticleDepth3D {
    math::ConstArrayView<float> values{};
    unsigned width{}, height{};
};

// One simulation per owner. Record after opaque depth and before tone mapping.
// Commit or discard every successful simulate(), including graphs abandoned by the caller.
class ParticleSystem3D {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    ParticleSystem3D();
    ~ParticleSystem3D();
    ParticleSystem3D(const ParticleSystem3D &) = delete;
    ParticleSystem3D &operator=(const ParticleSystem3D &) = delete;
    bool initialize(Renderer &, const ParticleEmitter3D &);
    bool set_pose(math::Vec3 position, math::Vec3 blade = {0, 1, 0});
    bool set_rate(float particlesPerSecond);
    bool emit(std::uint32_t count);
    bool reset();
    bool simulate(Renderer &, RenderGraph &, const RenderView &, ResourceHandle depth,
                  float dtSeconds, ParticleDepth3D cpuDepth = {});
    bool build(Renderer &, RenderGraph &, const RenderView &, ResourceHandle color,
               ResourceHandle depth);
    void complete(bool submitted) noexcept;
    void release(Renderer &);
    ParticleSimulation3D simulation() const noexcept;
    std::uint32_t alive() const noexcept;
    // Committed CPU states only. Compute simulation performs no readback.
    const std::vector<ParticleState3D> &cpu_particles() const noexcept;
    const std::string &last_error() const noexcept;
};
} // namespace shinkou::render
