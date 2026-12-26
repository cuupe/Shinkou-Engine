#include "shinkou/core/Hash.h"
#include "shinkou/platform/FrameThread.h"
#include "shinkou/render/BuiltinShaders.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/StaticMeshPage.h"
#include "shinkou/render/StandardRenderPipeline.h"
#include "shinkou/render/Particles3D.h"
#include "TraversalWorld.h"
#include <fstream>
#include <map>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

using namespace shinkou::render;
namespace {
using Clock = std::chrono::steady_clock;
constexpr unsigned width = 640, height = 360, pageSide = 32;
constexpr unsigned atlasSize = 1024, cascades = 2;
constexpr float nearRange = 12, wideRange = 74;
const TextureDesc color{width, height, 1, 1, "rgba16f", true};
const TextureDesc depth{width, height, 1, 1, "d24s8"};
const TextureDesc atlas{atlasSize, atlasSize, 1, 1, "d24s8"};

double ms(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

void report(const char *label, std::vector<double> &samples) {
    std::sort(samples.begin(), samples.end());
    std::cout << ' ' << label << "_p50_ms=" << samples[(samples.size() - 1) / 2]
              << ' ' << label << "_p95_ms=" << samples[(samples.size() * 95 + 99) / 100 - 1];
}

template <class T> std::vector<std::uint8_t> bytes(const T &data) {
    std::vector<std::uint8_t> result(sizeof(data));
    std::memcpy(result.data(), &data, sizeof(data));
    return result;
}

// Allocate instance IDs before page owners so independent worlds have an exact
// one-to-one correspondence. Both representations use the same page-major order.
std::size_t populate(shinkou::World &world, bool paged, unsigned side, MeshRendererComponent mesh,
                     const std::vector<ResourceHandle> &pageMaterials = {}, bool route = false) {
    auto &ecs = world.ecs();
    const auto count = side * side;
    ecs.reserve(count + 1 + (paged ? count / (pageSide * pageSide) : 0));
    std::vector<shinkou::Entity> ids(count);
    auto &archetype = paged ? ecs.store().empty_archetype()
                            : ecs.store().archetype<TransformComponent, MeshRendererComponent>();
    ecs.create_batch(archetype, ids.data(), count);
    std::size_t index = 0, pageBytes = 0;
    for (unsigned row = 0; row < side; row += pageSide) {
        for (unsigned col = 0; col < side; col += pageSide) {
            std::vector<StaticMeshInstance> instances;
            if (paged)
                instances.reserve(pageSide * pageSide);
            for (unsigned z = 0; z < pageSide; ++z) {
                if (!pageMaterials.empty())
                    mesh.material = pageMaterials[(row + z + col / pageSide) % pageMaterials.size()];
                for (unsigned x = 0; x < pageSide; ++x) {
                    const auto id = ids[index++];
                    // Reference grid or deterministic rocky banks along a clear avenue.
                    shinkou::math::Vec3 local{float(x) + .5f, float(z % 8) - 3.5f,
                                               1.5f * float(z) + .75f};
                    if (route) {
                        const unsigned h=unsigned(index)*2654435761u;
                        float lateral=float(col+x)-512.f;
                        if (std::abs(lateral)<9) lateral+=lateral<0 ? -9.f : 9.f;
                        local.x=lateral+512.f-float(col)+.8f*float(h%97)/97;
                        local.z+=float((h>>16)%79)/79-.5f;
                        local.y=-1.87f+.16f*float((h>>24)%4);
                    }
                    if (paged) {
                        instances.push_back({id, mesh, shinkou::math::Translation(local)});
                    } else {
                        ecs.get<TransformComponent>(id).local.position =
                            local + shinkou::math::Vec3{float(col), 0, 1.5f * float(row)};
                        ecs.get<MeshRendererComponent>(id) = mesh;
                    }
                }
            }
            if (paged) {
                StaticMeshPageComponent component;
                component.detail = StaticMeshPage::build(std::move(instances));
                component.origin = {double(col), 0, 1.5 * row};
                pageBytes += component.detail->memory_bytes();
                ecs.emplace<StaticMeshPageComponent>(ecs.create(), std::move(component));
            }
        }
    }
    const auto sun = ecs.create();
    LightComponent light;
    light.castsShadow = true;
    TransformComponent pose;
    pose.local.rotation = shinkou::math::FromAxisAngle({0, 1, 0}, .4f);
    ecs.emplace<TransformComponent>(sun, pose);
    ecs.emplace<LightComponent>(sun, light);
    return pageBytes;
}

RenderView camera(unsigned frame, unsigned side, bool wide) {
    CameraComponent projection;
    projection.orthographic = !wide;
    projection.orthographicSize = 9;
    projection.verticalFieldOfView = 64.f * shinkou::math::Pi / 180.f;
    projection.nearPlane = .25f;
    projection.farPlane = wide ? wideRange : nearRange;
    // Keep the moving camera inside even the 128 x 128 GPU scene. The wide
    // perspective sweep covers roughly four thousand grid positions per frame.
    const unsigned margin = wide ? 48 : 12;
    const unsigned rows = wide ? 64 : 20;
    shinkou::math::Transform pose;
    pose.position = {float(margin) + .125f + float((frame * 7) % (side - 2 * margin)) +
                         .0625f * float(frame % 5),
                     0, 1.5f * float(6 + (frame * 5) % (side - rows))};
    return make_render_view(projection, pose, float(width) / height);
}

std::uint64_t pixels(Renderer &renderer, ResourceHandle target) {
    TextureReadback image;
    if (!renderer.read_texture({target}, image) || image.width != width || image.height != height)
        throw std::runtime_error("static world readback failed: " + renderer.last_error());
    auto hash = shinkou::core::fnv1aOffset;
    unsigned lit = 0;
    for (unsigned y = 0; y < height; ++y) {
        const auto *row = image.data.data() + y * image.rowPitch;
        hash = shinkou::core::hash_bytes(row, width * 8, hash);
        for (unsigned x = 0; x < width; ++x) {
            std::uint16_t red;
            std::memcpy(&red, row + x * 8, sizeof(red));
            lit += red >= 0x3c00 && red < 0x7c00;
        }
    }
    if (lit < 1024)
        throw std::runtime_error("empty static world image");
    return hash;
}

// The readback API accepts color textures only. Copy depth texels exactly,
// without filtering, in a separate graph outside the measured frames.
std::uint64_t depth_pixels(Renderer &renderer, ResourceHandle shadow) {
    const auto api = renderer.capabilities().api;
    ShaderDesc fragment;
    fragment.name = "benchmark_atlas_readback";
    fragment.stage = ShaderStage::Fragment;
    fragment.profile = "ps_5_0";
    if (api == BackendApi::Vulkan)
        fragment.source = "[[vk::binding(0,0)]] ";
    fragment.source += R"(Texture2D<float> Source : register(t0);
        float main(float4 position : SV_Position) : SV_Target {
            return Source.Load(int3(int2(position.xy), 0));
        })";
    const auto vs = renderer.acquire_shader(builtin_fullscreen_vertex_shader(api));
    const auto ps = renderer.acquire_shader(fragment);
    if (!vs || !ps)
        throw std::runtime_error("atlas probe shader: " + renderer.last_error());
    PipelineDesc desc;
    desc.name = fragment.name;
    desc.vertexShader = vs.id;
    desc.fragmentShader = ps.id;
    desc.vertexInput = desc.depthTest = desc.depthWrite = false;
    desc.depthFormat = "none";
    desc.colorFormat = "r32f";
    desc.cullMode = "none";
    const auto pipeline = renderer.acquire_pipeline(desc);
    const TextureDesc output{atlasSize, atlasSize, 1, 1, "r32f", true};
    const auto target = renderer.create_texture(output);
    if (!pipeline || !target)
        throw std::runtime_error("atlas probe target: " + renderer.last_error());
    renderer.begin_graph();
    auto &graph = renderer.graph();
    for (auto h : {shadow, pipeline, target})
        graph.import_resource(h, *renderer.resource_description(h));
    const auto material = graph.create_material(
        {"atlas_probe", pipeline, {{"Source", shadow, DescriptorType::Texture, 0}}});
    graph.add_pass("read_shadow_depth",
                   {{shadow, ResourceUsage::ShaderRead}, {target, ResourceUsage::ColorAttachment},
                    {material, ResourceUsage::ShaderRead}, {pipeline, ResourceUsage::ShaderRead}},
                   [material](auto &backend, const auto &) {
                       backend.bind_material(material);
                       backend.draw_sprite({});
                   });
    TextureReadback image;
    std::string error;
    if (!renderer.execute_graph(graph, &error) || !renderer.read_texture({target}, image) ||
        image.width != atlasSize || image.height != atlasSize)
        throw std::runtime_error("atlas readback: " + error + renderer.last_error());
    auto hash = shinkou::core::fnv1aOffset;
    bool covered = false;
    for (unsigned y = 0; y < atlasSize; ++y) {
        const auto *row = image.data.data() + y * image.rowPitch;
        hash = shinkou::core::hash_bytes(row, atlasSize * sizeof(float), hash);
        for (unsigned x = 0; x < atlasSize && !covered; ++x) {
            float depthValue;
            std::memcpy(&depthValue, row + x * sizeof(float), sizeof(float));
            covered = depthValue > 0 && depthValue < 1;
        }
    }
    renderer.destroy_resource(target);
    for (auto handle : {pipeline, ps, vs})
        renderer.release_resource(handle);
    if (!covered)
        throw std::runtime_error("empty shadow depth atlas");
    return hash;
}

std::size_t shadow_instances(const RenderGraph &graph, unsigned tile) {
    std::size_t count = 0;
    for (const auto &access : graph.passes().at(tile).accesses) {
        if (access.resource.kind != ResourceKind::Material)
            continue;
        const auto &material = std::get<MaterialDesc>(graph.find_resource(access.resource)->description);
        for (const auto &binding : material.bindings) {
            if (binding.name != "pbrInstances" || binding.type != DescriptorType::StructuredBuffer ||
                binding.slot != 15)
                continue;
            const auto &models = std::get<BufferDesc>(graph.find_resource(binding.resource)->description);
            if (!models.structuredBuffer || models.stride != sizeof(shinkou::math::Mat4) ||
                models.size % models.stride)
                throw std::runtime_error("invalid shadow instance stream");
            count += models.size / models.stride;
        }
    }
    return count;
}

struct Frame {
    std::vector<shinkou::EntityId> visible;
    std::array<std::uint64_t, cascades> casters{};
};

struct Result {
    std::vector<Frame> frames;
    std::uint64_t first{}, last{}, firstDepth{}, lastDepth{};
};

struct Scenario {
    unsigned side, frames;
    bool gpu, wide, instances;
};

Result run(Renderer &renderer, PbrMaterialLibrary &library, MeshRendererComponent mesh,
           const Scenario &scenario, bool paged) {
    const auto [side, frames, gpu, wide, instances] = scenario;
    const RasterExtraction raster{{atlasSize, cascades, wide ? wideRange : nearRange}, width, height};
    shinkou::World world;
    const auto start = Clock::now();
    const auto pageBytes = populate(world, paged, side, mesh);
    const double setup = ms(start, Clock::now());
    const auto target = renderer.create_texture(color);
    const auto z = renderer.create_depth_stencil(depth);
    const auto shadow = renderer.create_depth_stencil(atlas);
    if (!target || !z || !shadow)
        throw std::runtime_error(renderer.last_error());
    ForwardRenderer forward;
    RenderScene scene;
    Result result;
    result.frames.resize(frames);
    std::vector<double> extract, submit, total;
    std::uint64_t visibleCount = 0, forwardDraws = 0, shadowDraws = 0, casters = 0;
    std::uint64_t rejected = 0, leafTests = 0, candidates = 0;
    std::size_t minVisible = side * side, maxVisible = 0;
    auto visibilityHash = shinkou::core::fnv1aOffset;
    const auto draw = [&] {
        renderer.begin_graph();
        auto &graph = renderer.graph();
        forward.build_shadows(renderer, scene, raster.shadows, library.shadow_pipeline(), shadow,
                              atlas, &graph, &library);
        forward.build(renderer, scene, target, color, z, depth);
        std::string error;
        if (!renderer.execute_graph(graph, &error))
            throw std::runtime_error(error);
    };
    // Warm shaders and worker threads independently for both paths. Pixel
    // readbacks and visible-set comparisons stay outside timed intervals.
    for (unsigned i = 0; i < 3; ++i) {
        const auto view = camera(0, side, wide);
        scene.extract_raster(world, renderer, raster, &view);
        draw();
    }
    renderer.wait_idle();
    if (gpu)
        result.first = pixels(renderer, target);
    if (gpu && instances)
        result.firstDepth = depth_pixels(renderer, shadow);
    const auto measured = Clock::now();
    for (unsigned i = 0; i < frames; ++i) {
        const auto view = camera(i, side, wide);
        const auto a = Clock::now();
        scene.extract_raster(world, renderer, raster, &view);
        const auto b = Clock::now();
        draw();
        const auto c = Clock::now();
        extract.push_back(ms(a, b));
        submit.push_back(ms(b, c));
        total.push_back(ms(a, c));
        auto &sample = result.frames[i];
        sample.visible.reserve(scene.meshes().size());
        for (const auto &item : scene.meshes())
            sample.visible.push_back(item.entity.id);
        std::sort(sample.visible.begin(), sample.visible.end());
        if (sample.visible.empty() || std::adjacent_find(sample.visible.begin(), sample.visible.end()) !=
                                         sample.visible.end())
            throw std::runtime_error("missing or duplicate visible objects");
        visibilityHash = shinkou::core::hash_bytes(sample.visible.data(),
            sample.visible.size() * sizeof(shinkou::EntityId), visibilityHash);
        const auto &timings = renderer.graph().pass_timings();
        const auto expected = paged && instances ? std::size_t{1} : sample.visible.size();
        if (timings.size() != cascades + 1 || timings.back().drawCalls != expected)
            throw std::runtime_error("unexpected forward draw count at frame " + std::to_string(i));
        forwardDraws += timings.back().drawCalls;
        for (unsigned j = 0; j < cascades; ++j) {
            const auto calls = timings[j].drawCalls;
            sample.casters[j] = paged && instances ? shadow_instances(renderer.graph(), j) : calls;
            const auto expectedCalls = paged && instances ? (sample.casters[j] + 65535) / 65536
                                                           : sample.casters[j];
            if (!sample.casters[j] || calls != expectedCalls)
                throw std::runtime_error("unexpected draw count in shadow tile " + std::to_string(j));
            shadowDraws += calls;
            casters += sample.casters[j];
        }
        const auto &stats = scene.stats();
        minVisible = std::min(minVisible, sample.visible.size());
        maxVisible = std::max(maxVisible, sample.visible.size());
        visibleCount += sample.visible.size();
        rejected += stats.rejectedPages;
        leafTests += stats.staticLeafTests;
        candidates += stats.staticCandidates;
    }
    renderer.wait_idle();
    const double drained = ms(measured, Clock::now()) / frames;
    if (gpu)
        result.last = pixels(renderer, target);
    if (gpu && instances)
        result.lastDepth = depth_pixels(renderer, shadow);
    if (result.frames.front().visible == result.frames.back().visible)
        throw std::runtime_error("camera did not change the visible set");
    if (wide && (minVisible < 3000 || maxVisible > 6000))
        throw std::runtime_error("unexpected wide view coverage");
    if (paged && (!scene.stats().staticPages || !pageBytes))
        throw std::runtime_error("missing static page data");
    std::cout << (paged ? "paged" : "ecs") << " objects=" << side * side
              << " size=" << width << 'x' << height << " frames=" << frames
              << " setup_ms=" << setup << " ecs_chunk_bytes="
              << world.ecs().store().chunk_count() * shinkou::ecs::kChunkSize
              << " page_bytes=" << pageBytes << " pages=" << scene.stats().staticPages
              << " rejected_mean=" << double(rejected) / frames
              << " leaf_tests_mean=" << double(leafTests) / frames
              << " candidates_mean=" << double(candidates) / frames
              << " visible_min=" << minVisible << " visible_max=" << maxVisible
              << " visible_mean=" << double(visibleCount) / frames
              << " shadow_draws_mean=" << double(shadowDraws) / frames
              << " shadow_casters_mean=" << double(casters) / frames
              << " visible_hash=" << std::hex << visibilityHash << std::dec;
    if (instances)
        std::cout << " forward_draws=" << double(forwardDraws) / frames;
    if (gpu)
        std::cout << " rgba16f_first=" << std::hex << result.first << " rgba16f_last="
                  << result.last << std::dec;
    if (gpu && instances)
        std::cout << " atlas_first=" << std::hex << result.firstDepth << " atlas_last="
                  << result.lastDepth << std::dec;
    report("extract", extract);
    report("build_submit", submit);
    report("total", total);
    std::cout << " drained_mean_ms=" << drained << std::endl;
    forward.release(renderer);
    for (auto handle : {target, z, shadow})
        renderer.destroy_resource(handle);
    return result;
}

// A single standard graph. All ray-visible placements remain resident, including
// pages outside the view, and the camera moves continuously through the grid.
int combined(BackendApi api, const std::string &device, unsigned side, unsigned frames,
             const std::string &dump, bool dense, const std::string &timings, bool framePolicy, const std::string &models) {
    using namespace shinkou;
    constexpr unsigned w = 2560, h = 1440;
    if (api == BackendApi::Null) throw std::runtime_error("--ultra requires --gpu");
    RenderBackendConfig options{nullptr,w,h,false,false};
    options.enableRayTracing = true;
    options.framesInFlight = 3;
    Renderer renderer(api, options);
    if (!renderer.initialize() || !renderer.capabilities().deviceReady)
        throw std::runtime_error("GPU initialization failed " + renderer.last_error());
    TextureDesc colorTarget{w,h,1,1,"rgba8",true};
    const auto target = renderer.create_texture(colorTarget);
    TextureDesc lut;
    lut.width = 16*16;
    lut.height = 16;
    lut.initialData.resize(16*16*16*4);
    for (unsigned y=0; y<16; ++y)
        for (unsigned x=0; x<256; ++x) {
            auto *p = lut.initialData.data() + (y*256+x)*4;
            p[0] = (x%16)*17; p[1] = y*17; p[2] = (x/16)*16; p[3] = 255;
        }
    const auto grading = renderer.create_texture(lut);
    if (!target || !grading) throw std::runtime_error(renderer.last_error());
    auto settings=quality_preset(QualityPreset::Ultra);
    settings.width=w; settings.height=h;
    settings.presentationFormat="rgba8";
    settings.anisotropy=16;
    settings.antiAliasing.mode=AntiAliasing::MSAA;
    settings.antiAliasing.samples=4;
    settings.antiAliasing.allowFallback=false;
    settings.smaaAfterMsaa=true;
    settings.sky.enabled=true;
    const float range=dense ? 224.f : wideRange;
    settings.shadows={4096,4,range};
    settings.exposureParameters.metering=ExposureMetering::Histogram;
    settings.motionBlur=settings.tileMotionBlur=true;
    settings.halfResolutionFog=false;
    auto &film=settings.film;
    film.layeredDof=true;
    film.focusDistance=18; film.focusHalfRange=2; film.aperture=1.2f;
    film.maxBlurPixels=10; film.samples=32;
    film.vignette=.16f; film.chromaticAberrationPixels=1;
    film.gradingLut=grading; film.gradingStrength=.6f;
    auto &rt=settings.rayLighting;
    rt.reflections=rt.globalIllumination=rt.denoise=rt.realtimeHardware=true;
    rt.policy=RayPolicy::RequireHardware;
    rt.maxDimension=w; rt.samples=2;
    ParticleSystem3D particles;
    StandardRenderPipeline pipeline;
    if (!pipeline.initialize(renderer,settings)) throw std::runtime_error(pipeline.last_error());
    if (pipeline.anti_aliasing().active!=AntiAliasing::MSAA ||
        pipeline.anti_aliasing().samples!=4 || pipeline.render_width()!=w || pipeline.render_height()!=h)
        throw std::runtime_error("native 1440p 4x MSAA was not preserved");
    const PbrMeshVertex vertices[]{{{-.3f,-.3f,0},{0,1},{0,0,-1}},
                                   {{0,.3f,0},{.5f,0},{0,0,-1}},
                                   {{.3f,-.3f,0},{1,1},{0,0,-1}}};
    const std::uint32_t indices[]{0,1,2};
    // Same placement count with closed geometry, different normals per vertex
    // and eight alternating materials. The first face also provides the two glass layers.
    const PbrMeshVertex solid[]{{{-.34f,-.26f,-.22f},{0,1},{-.7f,-.4f,-.59f}},
                                {{0,.4f,-.16f},{.5f,0},{0,.92f,-.39f}},
                                {{.34f,-.26f,-.22f},{1,1},{.7f,-.4f,-.59f}},
                                {{0,-.14f,.36f},{.5f,.5f},{0,-.3f,.95f}}};
    const std::uint32_t faces[]{0,1,2, 0,3,1, 1,3,2, 0,2,3};
    const auto vb=renderer.create_buffer({dense ? sizeof(solid) : sizeof(vertices),sizeof(vertices[0]),
                                          true,false,dense ? bytes(solid) : bytes(vertices)});
    const auto ib=renderer.create_buffer({dense ? sizeof(faces) : sizeof(indices),4,false,true,
                                          dense ? bytes(faces) : bytes(indices)});
    PbrMaterialDesc paint;
    paint.doubleSided=paint.instanced=true;
    paint.baseColorFactor={.68f,.37f,.15f,1};
    paint.roughness=.29f; paint.metallic=.42f;
    paint.clearCoat=.25f; paint.anisotropy=.3f; paint.subsurface=.08f; paint.sheen=.1f;
    const auto surface=pipeline.create_material(renderer,paint);
    if (!surface || !vb || !ib) throw std::runtime_error(pipeline.last_error()+renderer.last_error());
    std::vector<ResourceHandle> palette;
    if (dense) {
        palette.push_back(surface);
        for (unsigned i=1; i<8; ++i) {
            paint.baseColorFactor={.12f+.1f*i,.28f+.08f*(i%3),.75f-.075f*i,1};
            paint.roughness=.18f+.04f*i;
            paint.metallic=.27f+.07f*i;
            const auto handle=pipeline.create_material(renderer,paint);
            if (!handle) throw std::runtime_error(pipeline.last_error());
            palette.push_back(handle);
        }
    }
    MeshRendererComponent mesh{vb,ib,surface,dense ? 12u : 3u};
    mesh.boundsRadius=.5f;
    World world;
    const auto setup=Clock::now();
    const auto pageBytes=populate(world,true,side,mesh,palette,!models.empty());
    std::unique_ptr<bench::TraversalWorld> route;
    if (!models.empty())
        route=std::make_unique<bench::TraversalWorld>(world,renderer,pipeline,paint,surface,models);
    const auto expectedObjects=side*side+(route ? route->objects : 0);
    const auto expectedTriangles=side*side*(mesh.indexCount/3)+(route ? route->triangles : 0);
    std::cout << "backend=" << device << " grid=" << side*side << " page_bytes=" << pageBytes+(route ? route->pageBytes : 0)
              << " far=" << range << " materials=" << (dense ? palette.size() : 1)+(route ? route->districts : 0)
              << " setup_ms=" << ms(setup,Clock::now()) << std::endl;
    auto &ecs=world.ecs();
    for (unsigned i=0;i<255;++i) {
        LightComponent lamp;
        lamp.type=i==1 || i==2 ? LightType::Spot : LightType::Point;
        lamp.range=i<3 ? 15.f : 6.f;
        lamp.castsShadow=i<3;
        lamp.intensity=i<3 ? 8.f : 2.f;
        lamp.color={.3f+.3f*(i%3),.4f+.2f*((i/3)%3),1.f};
        TransformComponent pose;
        pose.local.position=i<3 ? math::Vec3{48.f+4*i,1,18.f+4*i}
                                : math::Vec3{18.f+4*(i%16),float(i%7)-3.f,12.f+5*(i/16)};
        const auto id=ecs.create();
        if (route) route->rig.emplace_back(id,pose.local.position-math::Vec3{48,0,5});
        ecs.emplace<LightComponent>(id,lamp);
        ecs.emplace<TransformComponent>(id,pose);
    }
    for (bool glass : {false,true}) {
        PbrMaterialDesc layer;
        layer.blend=glass ? SurfaceBlend::Alpha : SurfaceBlend::WeightedOIT;
        layer.doubleSided=true; layer.castsShadow=false;
        layer.baseColorFactor={.3f,.6f,.9f,.35f};
        layer.transmission=glass ? .8f : 0;
        const auto handle=pipeline.create_material(renderer,layer);
        if (!handle) throw std::runtime_error(pipeline.last_error());
        TransformComponent pose;
        pose.local.position={glass ? 50.f : 51.f,0,glass ? 24.f : 25.f};
        pose.local.scale={10,10,10};
        const auto id=ecs.create();
        if (route) route->rig.emplace_back(id,pose.local.position-math::Vec3{48,0,9});
        ecs.emplace<TransformComponent>(id,pose);
        ecs.emplace<MeshRendererComponent>(id,MeshRendererComponent{vb,ib,handle,3});
    }
    ParticleEmitter3D sparks;
    sparks.simulation=ParticleSimulation3D::Compute;
    sparks.capacity=16384; sparks.rate=0; sparks.lifetime=10;
    sparks.position={51,0,31}; sparks.positionSpread={12,4,11};
    sparks.velocity={0,.25f,0}; sparks.turbulence=.08f;
    if (route) { sparks.position={512,1,31}; sparks.velocity.z=route->speed; }
    sparks.collideDepth=true; sparks.lightRadius=.5f;
    sparks.curve={{0,.025f,2,{1,.32f,.07f,1}}, {1,.02f,1,{.3f,.5f,1,.8f}}};
    if (!particles.initialize(renderer,sparks) || !particles.emit(sparks.capacity) ||
        !pipeline.set_particles({&particles})) throw std::runtime_error(particles.last_error());

    struct Timing { double cpu{},gpu{}; std::uint64_t draws{}; unsigned frames{}; };
    std::map<std::string, Timing> passes;
    std::vector<double> build,submit,total,gpu,extract,raySubmit,shadows,opaque,motion,history;
    struct CpuSample {
        int start{-1}, end{-1};
        double rayPass{}, passes{}, update{}, create{}, retire{}, begin{}, finish{}, record{};
        std::size_t streamBytes{};
    };
    std::vector<CpuSample> cpu(frames);
    std::uint64_t lastGpu=0,visible=0,draws=0;
    // Match the active game loop during continuous offscreen rendering.
    // Leave the machine policy and explicit host thread settings alone.
    platform::FrameThreadScope frameThread;
    frameThread.set_active(framePolicy);
    std::cout << "frame_thread_requested=" << framePolicy << '\n';
    constexpr unsigned warmup=6;
    std::array<double,warmup> startup{};
    const auto startupStart=Clock::now();
    Clock::time_point start;
    for (unsigned i=0; i<warmup+frames; ++i) {
        if (i==warmup) {
            renderer.wait_idle();
            start=Clock::now();
        }
        const auto tick=Clock::now();
#ifdef _WIN32
        if (i >= warmup) cpu[i-warmup].start = int(GetCurrentProcessorNumber());
#endif
        auto view=camera(0,side,true);
        view.projection.farPlane=range;
        auto transform=view.transform;
        // Extend the reference path at the same speed. Continuing in a
        // straight line would leave the glass and OIT layers behind.
        // Time, particles and temporal histories advance across turns.
        const auto phase = i % 130u;
        const auto step = std::min(phase, 130u - phase);
        transform.position.x+=.075f*step;
        transform.position.z+=.043f*step;
        renderer.begin_graph();
        if (route) route->advance(world,transform,i,i>=warmup);
        const auto advanced=Clock::now();
        view=make_render_view(view.projection,transform,float(w)/h);
        view.fog={.016f,float(i)/60};
        if (!pipeline.build_world(renderer,world,target,1.f/60,&view))
            throw std::runtime_error(pipeline.last_error()+" "+renderer.last_error());
        const auto built=Clock::now();
        std::string error;
        const bool ok=renderer.execute_graph(renderer.graph(),&error);
        pipeline.complete_frame(ok);
        if (!ok) throw std::runtime_error(error);
        const auto end=Clock::now();
        const auto &scene=pipeline.world_scene();
        if (scene.stats().rayMeshes!=expectedObjects || scene.lights().size()!=256 ||
            !scene.stats().visibleMeshes || particles.alive()!=sparks.capacity)
            throw std::runtime_error("incomplete open world, lights or particle set");
        if (route && (scene.stats().rayPagesReused + scene.stats().rayPagesRebuilt != 1088 ||
                      (i && scene.stats().rayPagesRebuilt)))
            throw std::runtime_error("unexpected static page rebuild during traversal");
        if (!i) {
            std::cout << "first_submit_ms=" << ms(tick,end)
                      << " first_build_ms=" << ms(tick,built)
                      << " ray_objects=" << scene.stats().rayMeshes
                      << " lights=" << scene.lights().size() << " particles=" << particles.alive()
                      << " passes=" << renderer.graph().pass_timings().size() << std::endl;
            renderer.wait_idle();
            const auto &first=pipeline.ray_lighting_stats();
            std::cout << "first_drained_ms=" << ms(tick,Clock::now())
                      << " initial_probe_rays=" << first.indirect << std::endl;
            if (first.indirect != 73728 || first.reusedIrradiance)
                throw std::runtime_error("cold frame did not trace indirect light");
        }
        if (i<warmup) {
            startup[i]=ms(tick,end);
            continue;
        }
        auto &thread = cpu[i-warmup];
#ifdef _WIN32
        thread.end = int(GetCurrentProcessorNumber());
#endif
        const auto &diag=renderer.graph().diagnostics();
        thread.create=diag.transientCreateNanoseconds*1.e-6;
        thread.retire=diag.transientRetireNanoseconds*1.e-6;
        thread.begin=diag.frameBeginNanoseconds*1.e-6;
        thread.finish=diag.frameEndNanoseconds*1.e-6;
        thread.record=diag.recorderNanoseconds*1.e-6;
        thread.update=ms(tick,advanced);
        thread.streamBytes=route ? route->stream.stats().uploadedThisFrame : 0;
        const auto &breakdown=pipeline.build_times();
        extract.push_back(breakdown.extractionMs);
        raySubmit.push_back(breakdown.raySubmitMs);
        shadows.push_back(breakdown.shadowsMs);
        opaque.push_back(breakdown.opaqueMs);
        motion.push_back(breakdown.motionMs);
        history.push_back(breakdown.historyMs);
        build.push_back(ms(tick,built));
        submit.push_back(ms(built,end));
        total.push_back(ms(tick,end));
        visible+=scene.stats().visibleMeshes;
        const auto sample=renderer.gpu_time_sample();
        if (sample.nanoseconds && sample.frame!=lastGpu) {
            gpu.push_back(sample.nanoseconds*1.e-6);
            lastGpu=sample.frame;
        }
        for (const auto &pass : renderer.graph().pass_timings()) {
            auto &t=passes[pass.name];
            thread.passes += pass.cpuNanoseconds * 1.e-6;
            if (pass.name == "ray_lighting") thread.rayPass += pass.cpuNanoseconds * 1.e-6;
            ++t.frames;
            t.cpu+=pass.cpuNanoseconds*1.e-6;
            t.gpu+=pass.gpuNanoseconds*1.e-6;
            t.draws+=pass.drawCalls;
            draws+=pass.drawCalls;
        }
    }
    renderer.wait_idle();
    const double mean=ms(start,Clock::now())/frames;
    const auto &stats=pipeline.ray_lighting_stats();
    std::cout << "startup_drained_ms=" << ms(startupStart,start) << " startup_ms=";
    for (double t : startup) std::cout << t << ',';
    std::cout << '\n';
    if (route) {
        route->stream.wait();
        const auto &s=route->stream.stats();
        std::cout << "traversal_mps=" << route->speed << " moving=" << route->moving.size()
                  << " districts=" << route->districts << " imported_triangles=" << route->importedTriangles
                  << " read=" << route->measuredReads << " uploaded=" << route->measuredBytes
                  << " published=" << route->measuredPublishes << " resident=" << s.residentBytes
                  << " failures=" << s.failures << " dynamic_triangles=" << stats.dynamicTriangles
                  << " reused_static=" << stats.reusedStaticBlas << std::endl;
    }
    std::cout << "native=" << pipeline.render_width() << 'x' << pipeline.render_height()
              << " msaa=" << pipeline.anti_aliasing().samples << " spp=" << rt.samples
              << " hardware=" << (stats.execution==RayExecution::VulkanRayQuery?"VulkanRayQuery":
                                  stats.execution==RayExecution::DXR11?"DXR":"none")
              << " triangles=" << stats.triangles << " primary=" << stats.primary
              << " hits=" << stats.hits << " reflected=" << stats.reflections
              << " indirect=" << stats.indirect << " probes_reused=" << stats.reusedIrradiance
              << " visibility=" << stats.visibility
              << " gpu_transfer=" << stats.gpuTransfer << " reused=" << stats.reusedGeometry
              << " filtered=" << stats.filtered << " pages=" << pipeline.world_scene().stats().rayPagesReused
              << std::endl;
    for (const char *name : {"scene_depth_prepass","msaa_depth_prepass","msaa_resolve",
             "sky_draw","motion_vectors_draw","shadow_cascade_0","shadow_cascade_1",
             "shadow_cascade_2","shadow_cascade_3","shadow_point_4","shadow_point_5",
             "shadow_point_6","shadow_point_7","shadow_point_8","shadow_point_9",
             "shadow_spot_10","shadow_spot_11","sorted_transparency","oit_accumulate",
             "oit_resolve","particles3d_draw","particles3d_lights","particles3d_simulate",
             "ssao","ray_lighting","bloom","exposure/histogram_build","film",
             "depth_of_field/gather","motion_blur/tile_max","motion_blur","tone_map",
             "present/smaa_edges","present/smaa_weights","present"}) {
        const auto it=passes.find(name);
        if (it==passes.end() || it->second.frames!=frames)
            throw std::runtime_error(std::string("incomplete pass coverage: ")+name);
    }
    if (stats.triangles!=expectedTriangles || stats.primary!=w*h || !stats.filtered ||
        !stats.hits || stats.reflections != stats.hits * rt.samples || !stats.gpuTransfer ||
        (dense && side == 1024 && !stats.visibility) ||
        (!stats.indirect && !stats.reusedIrradiance) || pipeline.render_width()!=w ||
        pipeline.render_height()!=h || pipeline.anti_aliasing().samples!=4 ||
        stats.execution!=(api==BackendApi::Vulkan?RayExecution::VulkanRayQuery:RayExecution::DXR11))
        throw std::runtime_error("ray lighting coverage changed "+stats.diagnostic);
    if (route && (stats.dynamicTriangles!=route->dynamicTriangles || !stats.reusedStaticBlas ||
                  stats.indirect!=73728 || stats.reusedIrradiance ||
                  (frames>=60 && (!route->measuredBytes || !route->measuredReads || !route->measuredPublishes))))
        throw std::runtime_error("incomplete dynamic geometry, probe refresh or texture streaming");
    // Write after the queue drain and before report() sorts each column.
    if (!timings.empty()) {
        std::ofstream rows(timings);
        rows << "frame,frame_ms,build_ms,submit_ms,extract_ms,shadow_ms,opaque_ms,motion_ms,history_ms,ray_submit_ms,ray_pass_ms,passes_ms,cpu_start,cpu_end,update_ms,stream_bytes,create_ms,retire_ms,begin_ms,end_ms,recorder_ms\n";
        for (unsigned i = 0; i < frames; ++i)
            rows << i + 1 << ',' << total[i] << ',' << build[i] << ',' << submit[i] << ','
                 << extract[i] << ',' << shadows[i] << ',' << opaque[i] << ',' << motion[i] << ','
                 << history[i] << ',' << raySubmit[i] << ',' << cpu[i].rayPass << ','
                 << cpu[i].passes << ',' << cpu[i].start << ',' << cpu[i].end << ','
                 << cpu[i].update << ',' << cpu[i].streamBytes << ',' << cpu[i].create << ','
                 << cpu[i].retire << ',' << cpu[i].begin << ',' << cpu[i].finish << ','
                 << cpu[i].record << '\n';
        rows.close();
        if (!rows) throw std::runtime_error("cannot write frame timings");
    }
    std::cout << "frames=" << frames << " visible=" << double(visible)/frames
              << " draws=" << double(draws)/frames << " drained_mean_ms=" << mean
              << " fps=" << 1000/mean;
    report("build",build); report("submit",submit); report("frame",total);
    if (!gpu.empty()) report("graph_gpu",gpu);
    std::cout << " frame_p99_ms=" << total[(frames*99+99)/100-1] << " max_ms=" << total.back()
              << " over_60hz=" << std::count_if(total.begin(),total.end(),[](double t){return t>1000./60;})
              << "\nstages";
    report("extract",extract); report("ray_submit",raySubmit); report("shadow",shadows);
    report("opaque",opaque); report("motion",motion); report("history",history);
    std::cout << '\n';
    for (const auto &[name,t] : passes)
        std::cout << "pass=" << name << " cpu_ms=" << t.cpu/frames << " gpu_ms=" << t.gpu/frames
                  << " draws=" << double(t.draws)/frames << '\n';
    TextureReadback image;
    if (!renderer.read_texture({target},image) || image.width!=w || image.height!=h)
        throw std::runtime_error("capture failed "+renderer.last_error());
    auto hash=core::fnv1aOffset;
    std::ofstream out;
    if (!dump.empty()) out.open(dump,std::ios::binary);
    std::size_t varied=0;
    for (unsigned y=0;y<h;++y) {
        const auto *row=image.data.data()+image.rowPitch*y;
        hash=core::hash_bytes(row,w*4,hash);
        for (unsigned x=0;x<w;++x) varied+=row[4*x]!=image.data[0];
        if (!dump.empty()) out.write(reinterpret_cast<const char *>(row),w*4);
    }
    if ((!dump.empty() && !out) || varied<w*h/16)
        throw std::runtime_error("failed or uniform final frame");
    std::cout << "rgba8=" << std::hex << hash << std::dec << " varied=" << varied << std::endl;
    pipeline.set_particles({});
    particles.release(renderer);
    pipeline.release(renderer);
    for (const auto handle : {vb,ib,grading,target}) renderer.destroy_resource(handle);
    return 0;
}
} // namespace

int main(int argc, char **argv) try {
    bool quick = false, wide = false, million = false, instances = false;
    bool ultra=false, dense=false, framePolicy=true, traversal=false;
    unsigned measured=0;
    std::string dump, timings, models;
    std::string device = "null";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--quick")
            quick = true;
        else if (arg == "--wide")
            wide = true;
        else if (arg == "--million")
            million = true;
        else if (arg == "--instances")
            instances = true;
        else if (arg == "--ultra") ultra=true;
        else if (arg == "--dense") dense=true;
        else if (arg == "--traversal") traversal=true;
        else if (arg == "--models" && i+1<argc) models=argv[++i];
        else if (arg == "--no-frame-thread") framePolicy=false;
        else if (arg == "--frames" && i+1<argc) {
            const std::string n=argv[++i];
            std::size_t end=0;
            const auto count=std::stoul(n,&end);
            // Keep the burst alive for the entire uninterrupted sweep.
            if (end!=n.size() || !count || count>540)
                throw std::runtime_error("expected 1..540 measured frames");
            measured=unsigned(count);
        }
        else if (arg == "--timings" && i+1<argc) timings=argv[++i];
        else if (arg == "--dump" && i+1<argc) dump=argv[++i];
        else if (arg == "--gpu" && i + 1 < argc)
            device = argv[++i];
        else
            throw std::runtime_error("expected [--quick] [--wide] [--million] [--instances] "
                                     "[--gpu dx11|dx12|vulkan] [--ultra [--dense [--traversal [--models obj-directory]]] [--frames N] [--no-frame-thread] [--timings frames.csv] [--dump file.rgba]]");
    }
    const auto api = device == "null" ? BackendApi::Null : device == "dx11" ? BackendApi::DirectX11
                   : device == "dx12" ? BackendApi::DirectX12 : device == "vulkan" ? BackendApi::Vulkan
                   : throw std::runtime_error("unknown graphics backend");
    const bool gpu = api != BackendApi::Null;
    const unsigned side = million ? 1024 : gpu ? 128 : quick ? 256 : 1024;
    const unsigned frames = quick ? 10 : gpu ? 60 : 30;
    if (measured && (!ultra || quick))
        throw std::runtime_error("--frames requires --ultra and cannot be combined with --quick");
    if (!timings.empty() && (!ultra || dump == timings))
        throw std::runtime_error("--timings requires --ultra and a separate output file");
    if ((traversal && (!ultra || !dense || !million)) || (!traversal && !models.empty()))
        throw std::runtime_error("use --ultra --million --dense --traversal [--models obj-directory]");
    if (traversal && models.empty()) models="out/vendor/ufbx/data";
    if (ultra) return combined(api,device,side,measured ? measured : frames,dump,dense,timings,framePolicy,models);
    if (dense) throw std::runtime_error("--dense requires --ultra");
    if (!dump.empty()) throw std::runtime_error("--dump requires --ultra");
    Renderer renderer(api, {nullptr, width, height, false, false});
    PbrMaterialLibrary library;
    if (!renderer.initialize() || (gpu && !renderer.capabilities().deviceReady))
        throw std::runtime_error("renderer initialization failed: " + renderer.last_error());
    if (!library.initialize(renderer))
        throw std::runtime_error(library.last_error());
    const PbrMeshVertex vertices[]{{{-.3f,-.3f,0},{0,1},{0,0,-1}},
                                   {{0,.3f,0},{.5f,0},{0,0,-1}},
                                   {{.3f,-.3f,0},{1,1},{0,0,-1}}};
    const std::uint32_t indices[]{0, 1, 2};
    const auto vb = renderer.create_buffer({sizeof(vertices), sizeof(PbrMeshVertex), true, false, bytes(vertices)});
    const auto ib = renderer.create_buffer({sizeof(indices), 4, false, true, bytes(indices)});
    PbrMaterialDesc desc;
    desc.doubleSided = true;
    desc.emissiveFactor = {2, .3f, .1f};
    const auto material = library.create_material(renderer, desc);
    if (!vb || !ib || !material)
        throw std::runtime_error("static world resources unavailable");
    MeshRendererComponent mesh{vb, ib, material, 3};
    mesh.boundsRadius = .5f;
    std::cout << "backend=" << device << " atlas=" << atlasSize << " cascades=" << cascades
              << " view=" << (wide ? "perspective" : "orthographic")
              << " far=" << (wide ? wideRange : nearRange) << " instances=" << instances << std::endl;
    const Scenario scenario{side, frames, gpu, wide, instances};
    const auto ordinary = run(renderer, library, mesh, scenario, false);
    if (instances) {
        desc.instanced = true;
        mesh.material = library.create_material(renderer, desc);
        if (!mesh.material)
            throw std::runtime_error("instanced material creation failed: " + library.last_error());
    }
    const auto paged = run(renderer, library, mesh, scenario, true);
    for (unsigned i = 0; i < frames; ++i) {
        if (ordinary.frames[i].visible != paged.frames[i].visible ||
            ordinary.frames[i].casters != paged.frames[i].casters)
            throw std::runtime_error("visibility or caster mismatch at frame " + std::to_string(i));
    }
    if (ordinary.first != paged.first || ordinary.last != paged.last)
        throw std::runtime_error("static world RGBA16F mismatch");
    if (ordinary.firstDepth != paged.firstDepth || ordinary.lastDepth != paged.lastDepth)
        throw std::runtime_error("static world shadow depth mismatch");
    library.release(renderer);
    std::cout << "ECS and static pages agree" << std::endl;
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
