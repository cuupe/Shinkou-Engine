#include "shinkou/render/Particles3D.h"
#include "shinkou/render/RenderScene.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>

using namespace shinkou;
using namespace shinkou::render;
namespace {
void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}
template <class T> std::vector<std::uint8_t> bytes(const T &v) {
    const auto *p = reinterpret_cast<const std::uint8_t *>(&v);
    return {p, p + sizeof(v)};
}
bool near(float a, float b) {
    return std::abs(a - b) < 1e-4f;
}

void reference(Renderer &r) {
    ParticleSystem3D sys;
    ParticleEmitter3D e;
    e.simulation = ParticleSimulation3D::Compute;
    require(!sys.initialize(r, e), "unsupported compute was accepted");
    e.simulation = ParticleSimulation3D::Cpu;
    e.curve[1].time = 0;
    require(!sys.initialize(r, e), "duplicate lifetime keys");
    e.curve[1].time = 1;
    e.rate = 4;
    e.capacity = 3;
    e.lifetime = 1;
    RenderView view;
    auto step = [&](float dt, bool accept = true, ParticleDepth3D host = {}) {
        r.begin_graph();
        require(sys.simulate(r, r.graph(), view, {}, dt, host), sys.last_error());
        require(!sys.emit(1), "mutation allowed while pending");
        sys.complete(accept);
    };
    require(sys.initialize(r, e), sys.last_error());
    step(.5f, false);
    require(sys.alive() == 0, "discarded simulation aged");
    step(.5f);
    require(sys.alive() == 2 && near(sys.cpu_particles()[0].position.y, .25f) &&
                near(sys.cpu_particles()[1].age, 0),
            "continuous births lost their subframe offsets");
    step(.5f);
    require(sys.alive() == 3 && near(sys.cpu_particles()[0].age, .5f), "oldest-first overflow");
    require(sys.set_rate(0) && sys.emit(1), sys.last_error());
    step(.125f, false);
    step(.125f);
    require(sys.alive() == 3 && near(sys.cpu_particles()[0].age, .375f) &&
                near(sys.cpu_particles()[2].age, .125f),
            "burst was lost on rollback");
    view.worldOrigin[0] = 123456789.25;
    require(sys.reset() && sys.emit(1), sys.last_error());
    step(0);
    view.worldOrigin[0] += .125;
    step(0);
    require(near(sys.cpu_particles()[0].position.x, -.125f), "render origin shift lost precision");
    step(1);
    require(sys.alive() == 0, "lifetime expiry");
    e = {};
    e.rate = 0;
    e.velocity = {0, -2, 0};
    e.position = {0, .1f, 0};
    e.collidePlane = true;
    e.restitution = .5f;
    require(sys.initialize(r, e) && sys.emit(1), sys.last_error());
    step(.125f);
    const auto p = sys.cpu_particles()[0];
    require(p.position.y >= e.collisionRadius && near(p.velocity.y, 1), "plane bounce");
    e.collidePlane = false;
    e.collideDepth = true;
    e.depthSoftness = 0;
    e.velocity = {0, 0, 1};
    e.position = {0, 0, .45f};
    float z[]{.5f, .5f, .5f, .5f};
    require(sys.initialize(r, e) && sys.emit(1), sys.last_error());
    require(!sys.simulate(r, r.graph(), view, {}, .1f), "silent CPU depth readback");
    step(.1f, true, {{z, 4}, 2, 2});
    require(sys.cpu_particles()[0].position.z < .48f &&
                near(sys.cpu_particles()[0].velocity.z, -.5f),
            "depth collision");
    e.depthSoftness = .03f;
    require(sys.initialize(r, e) && sys.emit(1), sys.last_error());
    step(.1f, true, {{z, 4}, 2, 2});
    require(sys.cpu_particles()[0].velocity.z > -.5f && sys.cpu_particles()[0].velocity.z < 0,
            "depth softness did not damp incoming motion");
    e.collideDepth = false;
    e.capacity = 20000;
    e.positionSpread = {.5f, .5f, .1f};
    e.velocitySpread = {.1f, .1f, .1f};
    e.attraction = 1;
    e.vortex = 2;
    e.turbulence = .5f;
    require(sys.initialize(r, e) && sys.emit(e.capacity), sys.last_error());
    step(1.f / 60);
    const auto last = sys.cpu_particles().back();
    require(sys.reset() && sys.emit(e.capacity), sys.last_error());
    step(1.f / 60);
    require(sys.alive() == 20000 && !std::memcmp(&last, &sys.cpu_particles().back(), sizeof(last)),
            "20k CPU particles or deterministic reset");
    sys.release(r);
}

constexpr unsigned side = 64;
struct Fixture {
    Renderer &r;
    RenderView view;
    ResourceHandle color, depth, wall;
    std::vector<float> samples;
    explicit Fixture(Renderer &renderer) : r(renderer), samples(side * side, .6f) {
        TextureDesc t;
        t.width = t.height = side;
        t.renderTarget = true;
        color = r.create_texture(t);
        t.renderTarget = false;
        t.format = "d24s8";
        depth = r.create_depth_stencil(t);
        t.format = "r32f";
        t.initialData.resize(samples.size() * sizeof(float));
        std::memcpy(t.initialData.data(), samples.data(), t.initialData.size());
        wall = r.create_texture(t);
        require(color && depth && wall, r.last_error());
    }
    ~Fixture() {
        for (auto h : {color, depth, wall})
            r.destroy_resource(h);
    }
    void draw(ParticleSystem3D &sys, float dt, bool useWall = false) {
        r.begin_graph();
        auto &g = r.graph();
        const auto z = useWall ? wall : depth;
        for (const auto h : {color, z})
            g.import_resource(h, *r.resource_description(h));
        std::vector<ResourceAccess> targets{{color, ResourceUsage::ColorAttachment}};
        if (!useWall)
            targets.push_back({depth, ResourceUsage::DepthStencil});
        g.add_pass("particles_clear", std::move(targets), [](auto &, const auto &) {});
        const auto before = r.stats();
        require(sys.simulate(r, g, view, z, dt, {{samples.data(), samples.size()}, side, side}),
                sys.last_error());
        require(sys.build(r, g, view, color, z), sys.last_error());
        std::string error;
        const bool ok = r.execute_graph(g, &error);
        sys.complete(ok);
        require(ok, error);
        if (sys.simulation() == ParticleSimulation3D::Compute && sys.alive())
            require(r.stats().dispatchCalls == before.dispatchCalls + 1,
                    "missing particle dispatch");
    }
    std::vector<std::uint8_t> image() {
        TextureReadback data;
        require(r.read_texture({color}, data), r.last_error());
        require(data.data.size() >= side * side * 4, "incomplete particle readback");
        return data.data;
    }
    unsigned red(unsigned x = 32, unsigned y = 32) {
        return image()[4 * (y * side + x)];
    }
};

ParticleEmitter3D emitter(ParticleSimulation3D mode) {
    ParticleEmitter3D e;
    e.simulation = mode;
    e.position = {0, 0, .4f};
    e.velocity = {};
    e.rate = 0;
    e.lifetime = 1;
    e.curve = {{0, .5f, 1, {1, 0, 0, 1}}, {.5f, .5f, .5f, {1, 0, 0, 1}}, {1, .1f, 0, {1, 0, 0, 0}}};
    return e;
}

void verify(Fixture &f, ParticleSimulation3D mode) {
    ParticleSystem3D sys;
    auto &r = f.r;
    const bool read = r.capabilities().supportsTextureReadback;
    auto e = emitter(mode);
    const auto start = [&](unsigned count = 1) {
        require(sys.initialize(r, e), sys.last_error());
        require(sys.emit(count), sys.last_error());
    };
    start();
    f.draw(sys, 0);
    if (read)
        require(f.red() > 240 && f.red(2, 2) < 45, "billboard shape");
    r.begin_graph();
    r.graph().import_resource(f.depth, *r.resource_description(f.depth));
    require(sys.simulate(r, r.graph(), f.view, f.depth, .2f), sys.last_error());
    sys.complete(false);
    require(sys.alive() == 1, "discarded graph changed particle history");
    f.draw(sys, .5f);
    if (read)
        require(f.red() > 110 && f.red() < 177, "lifetime key interpolation");
    f.draw(sys, .5f);
    require(!sys.alive(), "particle not retired");
    if (read)
        require(f.red() < 45, "stale particles");
    e.position.z = .575f;
    start();
    f.draw(sys, 0, true);
    if (read)
        require(f.red() > 110 && f.red() < 177, "soft depth intersection");
    e.position.z = .7f;
    start();
    f.draw(sys, 0, true);
    if (read)
        require(f.red() < 45, "occluded particles visible");
    e.position.z = .55f;
    e.velocity.z = 1;
    e.collideDepth = true;
    e.restitution = 1;
    start();
    f.draw(sys, .1f, true);
    if (read)
        require(f.red() > 190, "particle passed through depth layer");
    e = emitter(mode);
    e.curve.front().size = .04f;
    e.lightRadius = .55f;
    start();
    f.draw(sys, 0, true);
    if (read)
        require(f.red(38, 32) > 90 && f.red(2, 2) < 45, "depth-reconstructed particle light");
    e = emitter(mode);
    e.shape = ParticleShape3D::Ribbon;
    e.position = {-.5f, -.4f, .4f};
    e.blade = {0, 1.6f, 0};
    start();
    f.draw(sys, 0);
    if (read)
        require(f.red() < 45, "single sample produced a trail");
    require(sys.set_pose({.5f, -.4f, .4f}, e.blade) && sys.emit(1), sys.last_error());
    f.draw(sys, .05f);
    if (read)
        require(f.red() > 205 && f.red(4, 32) < 45, "ribbon did not connect blade positions");
    e = emitter(mode);
    e.shape = ParticleShape3D::Mesh;
    const float vertices[3][8]{{-1, -1, 0}, {0, 1, 0}, {1, -1, 0}};
    const std::uint16_t indices[]{0, 1, 2};
    e.mesh.vertexBuffer =
        r.create_buffer({sizeof(vertices), sizeof(vertices[0]), true, false, bytes(vertices)});
    e.mesh.indexBuffer = r.create_buffer({sizeof(indices), 2, false, true, bytes(indices)});
    e.mesh.indexCount = 3;
    start();
    f.draw(sys, 0);
    if (read)
        require(f.red() > 240 && f.red(19, 19) < 45, "borrowed mesh geometry not rendered");
    sys.release(r);
    for (auto h : {e.mesh.vertexBuffer, e.mesh.indexBuffer}) {
        require(r.resource_description(h) != nullptr, "borrowed mesh destroyed");
        r.destroy_resource(h);
    }
}

std::vector<std::uint8_t> stress(Fixture &f, ParticleSimulation3D mode, bool bench) {
    auto e = emitter(mode);
    e.rate = 0;
    e.lifetime = 5;
    e.positionSpread = {.7f, .7f, 0};
    e.velocitySpread = {.1f, .1f, 0};
    e.attraction = .2f;
    e.vortex = .4f;
    e.turbulence = .2f;
    for (auto &k : e.curve) {
        k.size = .036f;
        k.emission = .12f;
    }
    ParticleSystem3D sys;
    require(sys.initialize(f.r, e) && sys.emit(e.capacity), sys.last_error());
    f.draw(sys, 0);
    const int frames = bench ? 60 : 2;
    f.r.wait_idle();
    auto before = f.r.stats();
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < frames; ++i)
        f.draw(sys, 1.f / 60);
    f.r.wait_idle();
    const auto seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    require(sys.alive() == e.capacity &&
                f.r.stats().drawCalls - before.drawCalls == unsigned(frames),
            "16384 particles should issue one draw per frame");
    if (bench)
        std::cout << (mode == ParticleSimulation3D::Cpu ? "CPU" : "compute") << " 16384 x "
                  << frames << " submitted frames in " << seconds << "s, " << frames / seconds
                  << " fps\n";
    auto result =
        f.r.capabilities().supportsTextureReadback ? f.image() : std::vector<std::uint8_t>{};
    sys.release(f.r);
    return result;
}
} // namespace

int main(int argc, char **argv) {
    try {
        const std::string name = argc > 1 ? argv[1] : "null";
        const auto api = name == "dx11"     ? BackendApi::DirectX11
                         : name == "dx12"   ? BackendApi::DirectX12
                         : name == "vulkan" ? BackendApi::Vulkan
                                            : BackendApi::Null;
        Renderer r(api, {nullptr, side, side, false, true});
        if (!r.initialize() || !r.capabilities().deviceReady)
            return 77;
        if (api == BackendApi::Null)
            reference(r);
        Fixture f(r);
        const bool bench = argc > 2 && std::string(argv[2]) == "--bench";
        verify(f, ParticleSimulation3D::Cpu);
        auto cpu = stress(f, ParticleSimulation3D::Cpu, bench);
        if (r.capabilities().supportsCompute) {
            verify(f, ParticleSimulation3D::Compute);
            auto gpu = stress(f, ParticleSimulation3D::Compute, bench);
            require(gpu.size() == cpu.size(), "CPU/GPU image size mismatch");
            unsigned error = 0, lit = 0;
            for (std::size_t i = 0; i < gpu.size(); i += 4) {
                error += unsigned(std::abs(int(gpu[i]) - int(cpu[i])));
                lit += gpu[i] > 65;
            }
            if (!gpu.empty())
                require(lit > 400 && error < side * side * 3, "particle CPU/GPU image mismatch");
        }
        std::cout << "Verified 3D particles on " << name << "\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
