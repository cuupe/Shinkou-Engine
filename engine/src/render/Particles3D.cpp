#include "shinkou/render/Particles3D.h"
#include "shinkou/render/RenderScene.h"
#include "shinkou/render/Renderer.h"
#include "Particles3DShaders.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>

namespace shinkou::render {
namespace {
using namespace math;
constexpr unsigned maxParticles = 1u << 20;
constexpr unsigned maxKeys = 8;

struct alignas(16) Frame {
    Mat4 vp, inverseVP;
    Vec4 right, up, forward, prevOrigin, origin, prevBlade, blade, rebase;
    Vec4 velocity, positionSpread, velocitySpread;
    Vec4 accelerationDrag, fieldRadius, axisAttraction, noiseSpin, plane, collision, time;
    std::uint32_t counts[4], settings[4];
    Vec4 appearance, viewport, keys[maxKeys], colors[maxKeys];
};
static_assert(sizeof(Frame) == 736 && sizeof(ParticleState3D) == 48);
static_assert(offsetof(ParticleState3D, velocity) == 16 && offsetof(ParticleState3D, blade) == 32);

Vec4 pack(Vec3 v, float w = 0) {
    return {v.x, v.y, v.z, w};
}
Vec3 xyz(Vec4 v) {
    return {v.x, v.y, v.z};
}
bool valid(Vec3 v) {
    return IsFinite(v.x) && IsFinite(v.y) && IsFinite(v.z);
}

bool valid_rate(float rate) {
    return IsFinite(rate) && rate >= 0 && rate <= 1e7f && (!rate || IsFinite(1.f / rate));
}
bool validate(const ParticleEmitter3D &e) {
    if (unsigned(e.shape) > unsigned(ParticleShape3D::Ribbon) ||
        unsigned(e.simulation) > unsigned(ParticleSimulation3D::Compute) || !e.capacity ||
        e.capacity > maxParticles || !valid_rate(e.rate) || !IsFinite(e.lifetime) ||
        e.lifetime <= 0 || e.curve.size() < 2 || e.curve.size() > maxKeys ||
        e.curve.front().time != 0 || e.curve.back().time != 1)
        return false;
    float previous = -1;
    for (const auto &k : e.curve) {
        if (!IsFinite(k.time) || !(k.time > previous) || !IsFinite(k.size) || k.size < 0 ||
            !IsFinite(k.emission) || k.emission < 0 || !valid(xyz(k.color)) || k.color.x < 0 ||
            k.color.y < 0 || k.color.z < 0 || !IsFinite(k.color.w) || k.color.w < 0 ||
            k.color.w > 1)
            return false;
        previous = k.time;
    }
    for (auto v : {e.position, e.velocity, e.positionSpread, e.velocitySpread, e.blade,
                   e.acceleration, e.fieldCenter, e.vortexAxis, e.planeNormal})
        if (!valid(v))
            return false;
    for (float x : {e.spin, e.attraction, e.vortex, e.planeOffset})
        if (!IsFinite(x))
            return false;
    for (float x :
         {e.drag, e.fieldRadius, e.turbulence, e.frequency, e.collisionRadius, e.restitution,
          e.friction, e.softDistance, e.depthSoftness, e.lightRadius, e.lightIntensity})
        if (!IsFinite(x) || x < 0)
            return false;
    return e.restitution <= 1 && e.friction <= 1 &&
           (!e.collidePlane || LengthSquared(Normalize(e.planeNormal)) > 0) &&
           (!e.vortex || LengthSquared(Normalize(e.vortexAxis)) > 0);
}

ShaderDesc program(BackendApi api, ShaderStage stage) {
    const bool cs = stage == ShaderStage::Compute, vs = stage == ShaderStage::Vertex;
    ShaderDesc desc;
    desc.name = cs ? "Particles3DSimulate" : vs ? "Particles3DVertex" : "Particles3DFragment";
    desc.profile = cs ? "cs_5_0" : vs ? "vs_5_0" : "ps_5_0";
    desc.stage = stage;
    if (api == BackendApi::Vulkan) {
        std::ifstream file(std::string(SHINKOU_BUILTIN_SHADER_OUTPUT_DIR) + "/" + desc.name +
                               ".spv",
                           std::ios::binary);
        desc.bytecode.assign(std::istreambuf_iterator<char>(file), {});
        desc.sourceKind = ShaderSourceKind::SpirV;
    } else {
        desc.source = cs   ? detail::particlesCompute
                      : vs ? detail::particlesVertex
                           : detail::particlesFragment;
    }
    return desc;
}

std::vector<std::uint8_t> bytes(const void *p, std::size_t size) {
    const auto *b = static_cast<const std::uint8_t *>(p);
    return {b, b + size};
}
ResourceHandle uniform(RenderGraph &graph, const Frame &f) {
    BufferDesc desc;
    desc.size = sizeof(f);
    desc.stride = 16;
    desc.uniformBuffer = true;
    desc.initialData = bytes(&f, sizeof(f));
    return graph.create_buffer(std::move(desc));
}
const TextureDesc *target(const RenderGraph &graph, ResourceHandle handle) {
    const auto *node = graph.find_resource(handle);
    auto *d = node ? std::get_if<TextureDesc>(&node->description) : nullptr;
    return d && d->width && d->height && d->sampleCount == 1 && d->layers == 1 &&
                   d->dimension == TextureDimension::Texture2D
               ? d
               : nullptr;
}
bool geometry_valid(Renderer &r, const MeshDraw &m) {
    const auto *v = r.resource_description(m.vertexBuffer);
    const auto *i = r.resource_description(m.indexBuffer);
    auto *vb = v ? std::get_if<BufferDesc>(v) : nullptr;
    auto *ib = i ? std::get_if<BufferDesc>(i) : nullptr;
    return vb && vb->vertexBuffer && vb->stride == 32 && ib && ib->indexBuffer &&
           (ib->stride == 2 || ib->stride == 4) && m.indexCount && !(m.indexCount % 3) &&
           std::uint64_t(m.firstIndex) + m.indexCount <= ib->size / ib->stride &&
           m.vertexBindings.empty() && !m.firstInstance && m.instanceCount == 1;
}

float random_signed(std::uint32_t &key) {
    key = key * 1664525u + 1013904223u;
    const auto x = (key ^ (key >> 16)) * 2246822519u;
    return float((x ^ (x >> 13)) >> 8) * (2.f / 16777216.f) - 1.f;
}
Vec3 random_vector(std::uint32_t &key) {
    return {random_signed(key), random_signed(key), random_signed(key)};
}

void collide(ParticleState3D &p, Vec3 n, float distance, Vec4 collision) {
    const auto overlap = collision.x - distance;
    if (overlap <= 0)
        return;
    p.position += n * overlap;
    const float approach = Dot(p.velocity, n);
    if (approach < 0)
        p.velocity = (p.velocity - n * approach) * (1 - collision.z) - n * (approach * collision.y);
}

void depth_collision(ParticleState3D &p, Vec3 old, const Frame &f, ParticleDepth3D depth, float h) {
    const auto clip = TransformVector4(f.vp, pack(p.position, 1));
    if (!(clip.w > 0))
        return;
    const float u = clip.x / clip.w * .5f + .5f, v = clip.y / clip.w * -.5f + .5f;
    if (!(u >= 0 && v >= 0 && u < 1 && v < 1))
        return;
    const auto x = std::min(unsigned(u * depth.width), depth.width - 1);
    const auto y = std::min(unsigned(v * depth.height), depth.height - 1);
    const auto reconstruct = [&](unsigned i, unsigned j, Vec3 &result) {
        const auto d = depth.values[std::size_t(j) * depth.width + i];
        if (!(d >= 0 && d < 1))
            return false;
        const auto h = TransformVector4(
            f.inverseVP, {(2 * i + 1.f) / depth.width - 1, 1 - (2 * j + 1.f) / depth.height, d, 1});
        if (h.w == 0)
            return false;
        result = xyz(h) * (1.f / h.w);
        return valid(result);
    };
    Vec3 center, a, b;
    if (!reconstruct(x, y, center))
        return;
    auto n = -xyz(f.forward);
    if (x + 1 < depth.width && y + 1 < depth.height && reconstruct(x + 1, y, a) &&
        reconstruct(x, y + 1, b)) {
        const auto c = Cross(a - center, b - center);
        const auto len = Length(c);
        const auto facing = Dot(c, n);
        if (len > 0 && std::abs(facing) > .05f * len)
            n = c * ((facing < 0 ? -1.f : 1.f) / len);
    }
    if (Dot(old - center, n) < -f.collision.x)
        return;
    const auto gap = Dot(p.position - center, n);
    if (f.collision.w > 0) {
        const auto fade = Clamp01(1 - (gap - f.collision.x) / f.collision.w);
        p.velocity -= n * std::min(Dot(p.velocity, n), 0.f) * (fade * fade * Clamp01(h * 30));
    }
    collide(p, n, gap, f.collision);
}

void integrate(ParticleState3D &p, float dt, const Frame &f, ParticleDepth3D depth) {
    const auto steps = std::clamp(unsigned(std::ceil(dt * 60)), 1u, 16u);
    const float h = dt / steps;
    for (unsigned i = 0; i < steps && h > 0; ++i) {
        Vec3 a = xyz(f.accelerationDrag);
        if (f.axisAttraction.w || f.noiseSpin.x) {
            const auto toField = xyz(f.fieldRadius) - p.position;
            const auto r = std::sqrt(LengthSquared(toField));
            if (r > 0 && r < f.fieldRadius.w) {
                const auto direction = toField * (1.f / r);
                a += (direction * f.axisAttraction.w +
                      Cross(direction, xyz(f.axisAttraction)) * f.noiseSpin.x) *
                     (1 - r / f.fieldRadius.w);
            }
        }
        if (f.noiseSpin.y > 0) {
            const auto t = f.time.z - dt + i * h;
            const auto q = p.position * f.noiseSpin.z;
            a += Vec3{std::sin(q.y + t), std::sin(q.z + 2 * t), std::sin(q.x + 3 * t)} *
                 f.noiseSpin.y;
        }
        p.velocity = (p.velocity + a * h) * (1.f / (1 + h * f.accelerationDrag.w));
        const auto prev = p.position;
        p.position += p.velocity * h;
        const auto normal = xyz(f.plane);
        if (LengthSquared(normal))
            collide(p, normal, Dot(p.position, normal) - f.plane.w, f.collision);
        if (f.collision.w >= 0)
            depth_collision(p, prev, f, depth, h);
    }
    p.age += dt;
    p.rotation += dt * f.noiseSpin.w;
}

void advance_cpu(std::vector<ParticleState3D> &next, const std::vector<ParticleState3D> &prev,
                 const Frame &f, ParticleDepth3D depth) {
    next.resize(f.counts[0]);
    for (unsigned i = 0; i < next.size(); ++i) {
        auto &p = next[i];
        float dt = f.time.x;
        if (i < f.counts[1]) {
            p = prev[i + f.counts[2]];
            p.position += xyz(f.rebase);
        } else {
            const auto local = i - f.counts[1];
            auto key = f.settings[0] + local;
            float t = 1;
            if (local >= f.counts[3]) {
                dt = std::clamp(f.time.w - (local - f.counts[3]) * f.appearance.x, 0.f, dt);
                t = f.time.x > 0 ? 1 - dt / f.time.x : 1;
            }
            p = {};
            p.position = Lerp(xyz(f.prevOrigin), xyz(f.origin), t) +
                         random_vector(key) * xyz(f.positionSpread);
            p.velocity = xyz(f.velocity) + random_vector(key) * xyz(f.velocitySpread);
            p.blade = Lerp(xyz(f.prevBlade), xyz(f.blade), t);
        }
        integrate(p, dt, f, depth);
    }
}

// Emission is chronological and lifetime is fixed per system. The CPU only
// schedules whole runs, never walks GPU particles or downloads a live counter.
struct Run {
    double first, step;
    unsigned count;
    void drop(unsigned n) {
        first += double(n) * step;
        count -= n;
    }
};
struct Timeline {
    std::vector<Run> runs;
    double time{}, fraction{};
    unsigned alive{}, serial{};
    Vec3 position{}, blade{};
    std::array<double, 3> worldOrigin{};
    bool valid{};
};

void schedule(Timeline &next, const Timeline &last, const ParticleEmitter3D &e, unsigned burst,
              float dt, Frame &f) {
    next.time = last.time + dt;
    const auto total = last.fraction + double(e.rate) * dt;
    const auto automatic = unsigned(total);
    next.fraction = total - automatic;
    const double interval = e.rate > 0 ? 1. / e.rate : 0;
    next.serial = last.serial + burst + automatic;
    const auto cutoff = next.time - e.lifetime;
    next.runs.clear();
    next.alive = 0;
    const auto append = [&](Run run) {
        if (!run.count || run.first + (run.count - 1) * run.step <= cutoff)
            return;
        if (run.first <= cutoff) {
            const auto dead = unsigned((cutoff - run.first) / run.step) + 1;
            run.drop(std::min(dead, run.count));
            if (!run.count)
                return;
        }
        next.runs.push_back(run);
        next.alive += run.count;
    };
    for (auto run : last.runs)
        append(run);
    append({last.time, 0, burst});
    append({last.time + (1. - last.fraction) * interval, interval, automatic});
    // Capacity pressure evicts the oldest entries, including old bursts.
    auto trim = next.alive > e.capacity ? next.alive - e.capacity : 0u;
    next.alive -= trim;
    std::size_t first = 0;
    while (trim) {
        auto &run = next.runs[first];
        auto n = std::min(trim, run.count);
        run.drop(n);
        if (!run.count)
            ++first;
        trim -= n;
    }
    next.runs.erase(next.runs.begin(), next.runs.begin() + first);
    const auto rateCount = std::min(automatic, next.alive);
    const auto burstCount = std::min(burst, next.alive - rateCount);
    const auto retained = next.alive - rateCount - burstCount;
    f.counts[0] = next.alive;
    f.counts[1] = retained;
    f.counts[2] = last.alive - retained;
    f.counts[3] = burstCount;
    f.settings[0] = e.seed + next.serial - rateCount - burstCount;
    f.time = {dt, e.lifetime, float(std::fmod(next.time, double(TwoPi))),
              rateCount ? float((rateCount - 1 + next.fraction) * interval) : 0.f};
    f.appearance.x = float(interval);
}

bool camera(Frame &f, const RenderView &view, unsigned width, unsigned height) {
    f.vp = view.viewProjection;
    Mat4 inverse;
    if (!Inverse(view.viewMatrix, inverse) || !Inverse(f.vp, f.inverseVP))
        return false;
    f.right = pack(Normalize(Vec3{inverse(0, 0), inverse(1, 0), inverse(2, 0)}));
    f.up = pack(Normalize(Vec3{inverse(0, 1), inverse(1, 1), inverse(2, 1)}));
    f.forward = pack(Normalize(Vec3{inverse(0, 2), inverse(1, 2), inverse(2, 2)}));
    if (!LengthSquared(xyz(f.right)) || !LengthSquared(xyz(f.up)) || !LengthSquared(xyz(f.forward)))
        return false;
    f.viewport = {float(width), float(height), 1.f / width, 1.f / height};
    return true;
}

bool depth_target(const TextureDesc *t) {
    return t && (t->format == "d24s8" || t->format == "d32f" || t->format == "r32f");
}

} // namespace

struct ParticleSystem3D::Impl {
    Renderer *owner{};
    ParticleEmitter3D emitter;
    ParticleSimulation3D mode{ParticleSimulation3D::Cpu};
    std::string error;
    std::uint64_t device{}, generation{};
    ResourceHandle shader{}, compute{}, vertex{}, fragment{}, states[2]{}, sampler{}, white{};
    ResourceHandle pipelines[3]{};
    MeshDraw quad;
    Timeline history[2];
    std::vector<ParticleState3D> particles[2];
    unsigned current{}, burst{};
    RenderGraph *pending{};
    ResourceHandle output{};
    Frame frame{};

    bool fail(std::string message) {
        error = std::move(message);
        return false;
    }
    bool writable() {
        error.clear();
        if (!owner)
            return fail("initialize particles before use");
        if (pending)
            return fail("complete or discard the pending particle frame first");
        return true;
    }
    void clear() {
        burst = current = 0;
        for (auto &v : particles)
            v.clear();
        for (auto &h : history)
            h = {};
    }
    ResourceHandle pipeline(Renderer &r, const std::string &format) {
        auto &handle = pipelines[format == "rgba16f" ? 0 : format == "rgba8" ? 1 : 2];
        if (handle)
            return handle;
        PipelineDesc desc;
        desc.name = "particles3d_" + format;
        desc.vertexShader = vertex.id;
        desc.fragmentShader = fragment.id;
        desc.vertexInput = desc.vertexTextureCoordinates = true;
        desc.vertexLayout.bindings = {{0, 32}};
        desc.vertexLayout.attributes = {{"POSITION", 0, 0, 0, VertexFormat::Float3, 0},
                                        {"TEXCOORD", 0, 1, 0, VertexFormat::Float2, 12}};
        desc.depthTest = desc.depthWrite = false;
        desc.cullMode = "none";
        desc.depthFormat = "none";
        desc.colorFormat = format;
        BlendAttachmentState blend;
        blend.enabled = true;
        blend.srcColor = BlendFactor::One;
        blend.dstColor = BlendFactor::OneMinusSrcAlpha;
        blend.writeMask = 7;
        desc.blendAttachments = {blend};
        handle = r.acquire_pipeline(desc);
        return handle;
    }
    bool record_compute(Renderer &r, RenderGraph &graph, ResourceHandle depth) {
        const auto input = states[current];
        output = states[1 - current];
        const auto constants = uniform(graph, frame);
        for (auto h : {input, output, compute})
            graph.import_resource(h, *r.resource_description(h));
        auto material = graph.create_material(
            {"particles3d_simulate",
             compute,
             {{"PreviousParticles", input, DescriptorType::StructuredBuffer, 0},
              {"NextParticles", output, DescriptorType::StorageBuffer, 1},
              {"SceneDepth", depth, DescriptorType::Texture, 2},
              {"ParticleFrame", constants, DescriptorType::UniformBuffer, 3}}});
        if (!material)
            return fail("cannot create particle compute material");
        auto pass = graph.add_pass("particles3d_simulate",
                                   {{material, ResourceUsage::ShaderRead},
                                    {compute, ResourceUsage::ShaderRead},
                                    {input, ResourceUsage::ShaderRead},
                                    {output, ResourceUsage::StorageWrite},
                                    {depth, ResourceUsage::ShaderRead},
                                    {constants, ResourceUsage::UniformBuffer}},
                                   {}, RenderQueue::Compute, true, false);
        const auto groups = (frame.counts[0] + 63) / 64;
        graph.set_command_recorder(pass, [material, groups](auto &list, const auto &) {
            list.bind_material(material);
            list.dispatch({groups, 1, 1});
        });
        return true;
    }
};

ParticleSystem3D::ParticleSystem3D() : impl_(std::make_unique<Impl>()) {
}
ParticleSystem3D::~ParticleSystem3D() = default;
ParticleSimulation3D ParticleSystem3D::simulation() const noexcept {
    return impl_->mode;
}
const std::string &ParticleSystem3D::last_error() const noexcept {
    return impl_->error;
}
std::uint32_t ParticleSystem3D::alive() const noexcept {
    return impl_->history[impl_->current].alive;
}
const std::vector<ParticleState3D> &ParticleSystem3D::cpu_particles() const noexcept {
    return impl_->particles[impl_->current];
}

bool ParticleSystem3D::initialize(Renderer &r, const ParticleEmitter3D &e) {
    auto &s = *impl_;
    if (s.pending || (s.owner && s.owner != &r))
        return s.fail("release the previous particle system before rebinding");
    if (!validate(e))
        return s.fail(
            "invalid particle capacity, rate, lifetime, key, field or collision parameters");
    if (e.shape == ParticleShape3D::Mesh && !geometry_valid(r, e.mesh))
        return s.fail("mesh particles require indexed PbrMeshVertex triangles");
    if (e.texture) {
        auto *desc = r.resource_description(e.texture);
        auto *tex = desc ? std::get_if<TextureDesc>(desc) : nullptr;
        if (!tex || tex->layers != 1 || tex->sampleCount != 1 || tex->depthStencil ||
            tex->dimension != TextureDimension::Texture2D)
            return s.fail("particle sprite requires a single-sample 2D texture");
    }
    const auto caps = r.capabilities();
    if (!caps.deviceReady ||
        (!caps.supportsCompute && e.simulation == ParticleSimulation3D::Compute))
        return s.fail("requested particle device or compute support unavailable");
    release(r);
    auto &p = *impl_;
    p.owner = &r;
    p.emitter = e;
    p.device = r.device_generation();
    p.mode = caps.supportsCompute && e.simulation != ParticleSimulation3D::Cpu
                 ? ParticleSimulation3D::Compute
                 : ParticleSimulation3D::Cpu;
    const auto fail = [&] {
        auto error = r.last_error();
        release(r);
        return impl_->fail(error.empty() ? "particle resource initialization failed" : error);
    };
    if (p.mode == ParticleSimulation3D::Compute) {
        p.shader = r.acquire_shader(program(caps.api, ShaderStage::Compute));
        if (!p.shader)
            return fail();
        PipelineDesc cs;
        cs.name = "particles3d_simulate";
        cs.computeShader = p.shader.id;
        cs.depthTest = cs.depthWrite = false;
        cs.depthFormat = "none";
        p.compute = r.acquire_pipeline(cs);
        if (!p.compute)
            return fail();
        BufferDesc desc;
        desc.stride = sizeof(ParticleState3D);
        desc.size = desc.stride * e.capacity;
        desc.structuredBuffer = desc.storageBuffer = true;
        desc.retainCpuCopy = false;
        for (auto &h : p.states)
            if (!(h = r.create_buffer(desc)))
                return fail();
    }
    p.vertex = r.acquire_shader(program(caps.api, ShaderStage::Vertex));
    if (!p.vertex)
        return fail();
    p.fragment = r.acquire_shader(program(caps.api, ShaderStage::Fragment));
    if (!p.fragment)
        return fail();
    SamplerDesc sampler;
    sampler.addressU = sampler.addressV = sampler.addressW = "clamp";
    p.sampler = r.create_sampler(sampler);
    if (!p.sampler)
        return fail();
    if (!e.texture) {
        TextureDesc white;
        white.initialData = {255, 255, 255, 255};
        p.white = r.create_texture(white);
        if (!p.white)
            return fail();
    }
    const float vertices[4][8]{
        {-.5f, -.5f, 0, 0, 1}, {-.5f, .5f, 0, 0, 0}, {.5f, .5f, 0, 1, 0}, {.5f, -.5f, 0, 1, 1}};
    const std::uint16_t indices[]{0, 1, 2, 0, 2, 3};
    p.quad.vertexBuffer = r.create_buffer(
        {sizeof(vertices), sizeof(vertices[0]), true, false, bytes(vertices, sizeof(vertices))});
    if (!p.quad.vertexBuffer)
        return fail();
    p.quad.indexBuffer = r.create_buffer(
        {sizeof(indices), sizeof(indices[0]), false, true, bytes(indices, sizeof(indices))});
    if (!p.quad.indexBuffer)
        return fail();
    p.quad.indexCount = 6;
    return true;
}

bool ParticleSystem3D::set_pose(Vec3 position, Vec3 blade) {
    auto &s = *impl_;
    if (!s.writable())
        return false;
    if (!valid(position) || !valid(blade))
        return s.fail("nonfinite particle pose");
    s.emitter.position = position;
    s.emitter.blade = blade;
    return true;
}
bool ParticleSystem3D::set_rate(float rate) {
    auto &s = *impl_;
    if (!s.writable())
        return false;
    if (!valid_rate(rate))
        return s.fail("invalid particle emission rate");
    s.emitter.rate = rate;
    return true;
}
bool ParticleSystem3D::emit(std::uint32_t count) {
    auto &s = *impl_;
    if (!s.writable())
        return false;
    s.burst += std::min(count, s.emitter.capacity - s.burst);
    return true;
}
bool ParticleSystem3D::reset() {
    if (!impl_->writable())
        return false;
    impl_->clear();
    return true;
}

bool ParticleSystem3D::simulate(Renderer &r, RenderGraph &graph, const RenderView &view,
                                ResourceHandle depth, float dt, ParticleDepth3D host) {
    auto &s = *impl_;
    if (!s.writable())
        return false;
    if (s.owner != &r || !IsFinite(dt) || dt < 0 || dt > 1)
        return s.fail("particle step requires its owning renderer and 0 to 1 second");
    const auto &e = s.emitter;
    const auto *tex = target(graph, depth);
    const bool gpu = s.mode == ParticleSimulation3D::Compute;
    if (gpu && !depth_target(tex))
        return s.fail("compute particles require sampleable single-sample D24S8, D32F or R32F");
    if (!gpu && e.collideDepth &&
        (!host.width || !host.height || !host.values.data() ||
         host.values.size() / host.width < host.height))
        return s.fail("CPU depth collision requires a normalized CPU depth image");
    if (s.device != r.device_generation()) {
        if (gpu)
            s.clear();
        s.device = r.device_generation();
    }
    const auto &prev = s.history[s.current];
    auto &next = s.history[1 - s.current];
    auto &f = s.frame;
    f = {};
    if (!camera(f, view, tex ? tex->width : 1, tex ? tex->height : 1))
        return s.fail("singular particle camera");
    Vec3 rebase{};
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(view.worldOrigin[i]))
            return s.fail("invalid particle origin");
        if (prev.valid)
            rebase[i] = float(prev.worldOrigin[i] - view.worldOrigin[i]);
    }
    if (!valid(rebase))
        return s.fail("particle origin displacement overflow");
    schedule(next, prev, e, s.burst, dt, f);
    next.worldOrigin = view.worldOrigin;
    next.valid = true;
    next.position = e.position;
    next.blade = e.blade;
    f.origin = pack(e.position);
    f.blade = pack(e.blade);
    f.prevOrigin = prev.valid ? pack(prev.position + rebase) : f.origin;
    f.prevBlade = prev.valid ? pack(prev.blade) : f.blade;
    f.rebase = pack(rebase);
    f.velocity = pack(e.velocity);
    f.positionSpread = pack(e.positionSpread);
    f.velocitySpread = pack(e.velocitySpread);
    f.accelerationDrag = pack(e.acceleration, e.drag);
    f.fieldRadius = pack(e.fieldCenter, e.fieldRadius);
    f.axisAttraction = pack(Normalize(e.vortexAxis), e.attraction);
    f.noiseSpin = {e.vortex, e.turbulence, e.frequency, e.spin};
    if (e.collidePlane)
        f.plane = pack(Normalize(e.planeNormal), e.planeOffset);
    f.collision = {e.collisionRadius, e.restitution, e.friction,
                   e.collideDepth ? e.depthSoftness : -1.f};
    f.appearance.y = e.softDistance;
    f.appearance.z = e.lightRadius;
    f.appearance.w = e.lightIntensity;
    f.settings[1] = unsigned(e.shape);
    f.settings[2] = unsigned(e.curve.size());
    f.settings[3] = e.additive;
    for (std::size_t i = 0; i < e.curve.size(); ++i) {
        const auto &k = e.curve[i];
        f.keys[i] = {k.time, k.size, k.emission, 0};
        f.colors[i] = k.color;
    }
    s.output = {};
    if (gpu) {
        if (next.alive && !s.record_compute(r, graph, depth))
            return false;
    } else {
        auto &dst = s.particles[1 - s.current];
        advance_cpu(dst, s.particles[s.current], f, host);
    }
    s.pending = &graph;
    s.generation = graph.generation();
    return true;
}

bool ParticleSystem3D::build(Renderer &r, RenderGraph &graph, const RenderView &view,
                             ResourceHandle color, ResourceHandle depth) {
    auto &s = *impl_;
    s.error.clear();
    if (s.owner != &r || s.pending != &graph || s.generation != graph.generation() ||
        s.device != r.device_generation())
        return s.fail("simulate the particle frame in this graph before drawing");
    const auto &next = s.history[1 - s.current];
    if (next.worldOrigin != view.worldOrigin)
        return s.fail("particle simulation and drawing require a common render origin");
    const auto &e = s.emitter;
    const auto count = next.alive;
    const unsigned spans = e.shape == ParticleShape3D::Ribbon ? (count ? count - 1 : 0) : count;
    const auto lights =
        e.lightRadius > 0 && e.lightIntensity > 0 ? std::min(count, e.maxLights) : 0;
    if (!spans && !lights)
        return true;
    const auto *image = target(graph, color);
    const auto *z = target(graph, depth);
    if (!image || !image->renderTarget || !depth_target(z) || !color || color.id == depth.id ||
        image->width != z->width || image->height != z->height ||
        (image->format != "rgba8" && image->format != "rgba16f" && image->format != "bgra8"))
        return s.fail("particle color and depth require matching single-sample 2D targets");
    Frame f = s.frame;
    if (!camera(f, view, image->width, image->height))
        return s.fail("singular particle view");
    const auto pipeline = s.pipeline(r, image->format);
    if (!pipeline)
        return s.fail(r.last_error());
    const auto texture = e.texture ? e.texture : s.white;
    if (!r.resource_description(texture) ||
        (e.shape == ParticleShape3D::Mesh && !geometry_valid(r, e.mesh)))
        return s.fail("borrowed particle texture or mesh no longer available");
    if (!s.output) {
        const auto &cpu = s.particles[1 - s.current];
        BufferDesc desc;
        desc.stride = sizeof(ParticleState3D);
        desc.size = desc.stride * count;
        desc.structuredBuffer = true;
        desc.retainCpuCopy = false;
        desc.initialData = bytes(cpu.data(), desc.size);
        s.output = graph.create_buffer(std::move(desc));
    }
    const auto record = [&](MeshDraw mesh, unsigned instances, bool lighting) {
        if (!instances)
            return true;
        mesh.instanceCount = instances;
        if (lighting) {
            f.settings[1] = 3;
            f.counts[2] = count - lights;
        }
        for (auto h : {pipeline, s.sampler, texture, mesh.vertexBuffer, mesh.indexBuffer})
            if (!graph.contains_resource(h))
                graph.import_resource(h, *r.resource_description(h));
        const auto constants = uniform(graph, f);
        const auto material =
            graph.create_material({"particles3d",
                                   pipeline,
                                   {{"Particles", s.output, DescriptorType::StructuredBuffer, 0},
                                    {"SceneDepth", depth, DescriptorType::Texture, 2},
                                    {"ParticleFrame", constants, DescriptorType::UniformBuffer, 3},
                                    {"Sprite", texture, DescriptorType::Texture, 4},
                                    {"SpriteSampler", s.sampler, DescriptorType::Sampler, 5}}});
        if (!material)
            return s.fail("cannot create particle draw material");
        const auto pass = graph.add_pass(lighting ? "particles3d_lights" : "particles3d_draw",
                                         {{color, ResourceUsage::ColorAttachment},
                                          {depth, ResourceUsage::ShaderRead},
                                          {pipeline, ResourceUsage::ShaderRead},
                                          {material, ResourceUsage::ShaderRead},
                                          {mesh.vertexBuffer, ResourceUsage::VertexBuffer},
                                          {mesh.indexBuffer, ResourceUsage::IndexBuffer},
                                          {texture, ResourceUsage::ShaderRead},
                                          {s.sampler, ResourceUsage::ShaderRead},
                                          {s.output, ResourceUsage::ShaderRead},
                                          {constants, ResourceUsage::UniformBuffer}},
                                         {}, RenderQueue::Graphics, true, false);
        graph.set_command_recorder(pass, [material, mesh](auto &list, const auto &) {
            list.bind_material(material);
            list.draw_mesh(mesh);
        });
        return true;
    };
    return record(e.shape == ParticleShape3D::Mesh ? e.mesh : s.quad, spans, false) &&
           record(s.quad, lights, true);
}

void ParticleSystem3D::complete(bool submitted) noexcept {
    auto &s = *impl_;
    if (!s.pending)
        return;
    if (submitted) {
        s.current = 1 - s.current;
        s.burst = 0;
    }
    s.pending = nullptr;
    s.output = {};
}
void ParticleSystem3D::release(Renderer &r) {
    auto &s = *impl_;
    if (!s.owner)
        return;
    if (s.owner != &r) {
        s.fail("release particles on their owning renderer");
        return;
    }
    complete(false);
    for (auto p : s.pipelines)
        if (p)
            r.release_resource(p);
    for (auto h : {s.compute, s.shader, s.vertex, s.fragment, s.quad.vertexBuffer,
                   s.quad.indexBuffer, s.white, s.sampler, s.states[0], s.states[1]})
        if (h)
            r.release_resource(h);
    s = Impl{};
}
} // namespace shinkou::render
