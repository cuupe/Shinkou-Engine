#include "../../src/render/ForwardLightTiles.h"
#include "../../src/render/backends/RayLightBins.h"
#include "shinkou/render/BuiltinShaders.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace shinkou;
using namespace shinkou::math;
using namespace shinkou::render;
using Tiles = render_detail::ForwardLightTiles;

void check(bool value, const char *reason) {
    if (!value) throw std::runtime_error(reason);
}

void ray_bins() {
    using Bins = ray_detail::RayLightBins;
    for (unsigned count : {31u, 32u, 33u, 129u, 256u, 257u}) {
        std::vector<GpuLightData> data(count);
        for (unsigned i=1; i<count; ++i) {
            auto &light=data[i];
            light.position[0]=100000.f+float(i%16)*11.f;
            light.position[1]=float(i%7)*5.f;
            light.position[2]=float(i/16)*9.f;
            light.position[3]=float(1+i%2);
            light.parameters[0]=.75f+float(i%5);
        }
        const auto original=data;
        Bins::append(data);
        check(!std::memcmp(data.data(),original.data(),count*sizeof(GpuLightData)),
              "world masks reordered lights");
        if (count<32 || count>256) {
            check(data.size()==count,"unsupported count must use linear traversal");
            continue;
        }
        check(data.size()==count+1+3*Bins::bins,"missing world-space bins");
        const auto &tag=data[count];
        const auto contains=[&](unsigned i, const GpuLightData &l, unsigned axis, float offset) {
            const float x=l.position[axis]+offset;
            const auto cell=unsigned(std::clamp((x-tag.position[axis])*tag.direction[axis],0.f,63.f));
            const auto &record=data[count+1+64*axis+cell];
            Bins::Mask words{};
            std::memcpy(words.data(), &record, sizeof(words));
            const unsigned word=words[i/32];
            return (word & (1u<<(i%32)))!=0;
        };
        unsigned excluded=0;
        for (unsigned i=1;i<count;++i) {
            const auto &l=data[i];
            const auto r=l.parameters[0];
            for (unsigned axis=0;axis<3;++axis) {
                for (float dx : {-r,-.5f*r,0.f,.5f*r,r}) {
                    check(contains(i,l,axis,dx),"world bin omitted in-range light");
                    check(contains(0,l,axis,dx),"world bin omitted directional light");
                }
                excluded+=!contains(i,l,axis,1000.f);
            }
        }
        check(excluded>count,"world bins did not reject distant lights");
    }
    std::vector<GpuLightData> dense(128);
    for (auto &l : dense) {
        l.position[3]=1;
        l.parameters[0]=10;
    }
    Bins::append(dense);
    check(dense.size()==129 && dense.back().direction[0]==0,"dense ray lights need linear fallback");
    dense.resize(128);
    dense[55].position[0]=std::numeric_limits<float>::infinity();
    Bins::append(dense);
    check(dense.size()==129 && dense.back().direction[0]==0,"invalid world bins need linear fallback");
}

std::vector<GpuLightData> grid(const Transform &camera) {
    std::vector<GpuLightData> lights(256);
    for (unsigned i = 0; i < lights.size(); ++i) {
        const Vec3 local{float(i % 16) - 7.5f, (float(i / 16) - 7.5f) * .6f, 5};
        const auto p = camera.position + TransformVector(Rotation(camera.rotation), local);
        auto &l = lights[i];
        l.position[0] = p.x;
        l.position[1] = p.y;
        l.position[2] = p.z;
        l.position[3] = i % 3 ? 1.f : 2.f;
        l.parameters[0] = 1.3f;
    }
    lights[31].position[3] = lights[128].position[3] = lights[255].position[3] = 0;
    return lights;
}

std::vector<GpuLightData> streets(const Transform &camera, bool wide = false) {
    std::vector<GpuLightData> lights(256);
    const auto rotation = Rotation(camera.rotation);
    for (unsigned i = 0; i < lights.size(); ++i) {
        const float z = float(6u << (i % 5));
        const Vec3 local{(float(i / 5 % 9) - 4) * .21f * z,
                         (float(i / 45) - 2.5f) * .18f * z, z};
        const auto p = camera.position + TransformVector(rotation, local);
        auto &l = lights[i];
        l.position[0] = p.x;
        l.position[1] = p.y;
        l.position[2] = p.z;
        l.position[3] = i == 255 ? 0.f : (i % 3 ? 1.f : 2.f);
        l.parameters[0] = wide ? .85f * z : 3.f;
    }
    return lights;
}

void check_depth_masks() {
    for (float yaw : {0.f, 1.61f, -1.29f}) {
        Transform pose;
        pose.rotation = FromAxisAngle({.1f, 1, .2f}, yaw);
        pose.position = {123.f, -521.f, 742.f};
        CameraComponent camera;
        camera.nearPlane = .1f;
        camera.farPlane = 120;
        auto view = make_render_view(camera, pose, 16.f/9);
        view.worldOrigin = {1.e10, 0, -2.e10};
        view.projectionMatrix.m[8] += .002f;
        view.projectionMatrix.m[9] -= .0008f;
        view.viewProjection = view.projectionMatrix * view.viewMatrix;
        const auto rotation = Rotation(pose.rotation);
        Tiles tiles;
        check(tiles.build(view, grid(pose), true) && !tiles.layered, "coplanar depth overhead");
        for (bool wide : {false, true}) {
            auto lights = streets(pose, wide);
            check(tiles.build(view, lights, false) != wide && !tiles.layered, "XY fallback");
            check(tiles.build(view, lights, true) && tiles.layered, "layered lights disabled");
            const auto buffer = tiles.description(lights);
            check(buffer.size == 465*64 &&
                      !std::memcmp(lights.data(), buffer.initialData.data(), 256*64),
                  "layered prefix or size changed");
            GpuLightData tag;
            std::memcpy(&tag, buffer.initialData.data() + 256*64, sizeof(tag));
            check(tag.direction[2] == 64 && tag.direction[3] == 1, "bad depth tag");
            std::array<Tiles::Mask, 64> packed;
            std::array<Tiles::Mask, 32> fog{};
            for (unsigned j = 0; j < 64; ++j) {
                GpuLightData m;
                std::memcpy(&m, buffer.initialData.data() + (401+j)*64, sizeof(m));
                for (unsigned k = 0; k < 4; ++k) {
                    packed[j][k] = unsigned(m.position[k]) | (unsigned(m.direction[k]) << 16);
                    packed[j][k+4] = unsigned(m.colorIntensity[k]) | (unsigned(m.parameters[k]) << 16);
                    const auto byte = [](float value) {
                        return unsigned((value - std::floor(value)) * 256.f);
                    };
                    fog[j/2][(j%2)*4+k] = byte(m.position[k]) | (byte(m.direction[k]) << 8) |
                        (byte(m.colorIntensity[k]) << 16) | (byte(m.parameters[k]) << 24);
                }
                check(packed[j] == tiles.layers[j], "depth packing changed");
            }
            Tiles::Mask prefix{};
            unsigned lastStart = 0;
            for (unsigned j = 0; j < packed.size(); ++j) {
                for (unsigned k = 0; k < prefix.size(); ++k) {
                    if (packed[j][k] & ~prefix[k]) lastStart = j & ~1u;
                    prefix[k] |= packed[j][k];
                }
                if (j%2) check(prefix == fog[j/2], "fog prefix omitted a foreground light");
            }
            check(tag.colorIntensity[0] == float(lastStart) && tag.colorIntensity[1] == 32,
                  "invalid fog prefix bounds");
            unsigned affected = 0;
            auto sample = [&](Vec3 local) {
                const auto world = pose.position + TransformVector(rotation, local);
                const auto d = world - pose.position;
                const auto clip = TransformVector4(view.viewProjection, {d.x,d.y,d.z,0});
                if (clip.w <= 1.e-5f || std::abs(clip.x) > clip.w || std::abs(clip.y) > clip.w)
                    return;
                const auto col = std::min(15u, unsigned((clip.x/clip.w*.5f+.5f)*16));
                const auto row = std::min(8u, unsigned((clip.y/clip.w*.5f+.5f)*9));
                const auto &xy = tiles.masks[row*16+col];
                const auto bin = unsigned(std::clamp(
                    std::log2(clip.w)*tag.direction[0] + tag.direction[1], 0.f, 63.f));
                for (unsigned i = 0; i < lights.size(); ++i) {
                    const auto &l = lights[i];
                    const double x = double(world.x)-l.position[0], y = double(world.y)-l.position[1];
                    const double z = double(world.z)-l.position[2], r = l.parameters[0];
                    if (l.position[3] && x*x+y*y+z*z > r*r)
                        continue;
                    affected += l.position[3] != 0;
                    check((xy[i/32] & packed[bin][i/32]) & (1u << (i%32)),
                          "depth mask missed a sphere or directional");
                }
            };
            for (unsigned b = 0; b <= 64; ++b) {
                const float edge = float(.1 * std::pow(1200., double(b)/64));
                for (float z : {std::nextafter(edge, 0.f), std::nextafter(edge, 121.f)})
                    for (unsigned i = 0; i < 144; ++i)
                        sample({(float(i%16)-7.5f)*z*.12f, (float(i/16)-4)*z*.12f, z});
            }
            check(affected > 1000, "empty depth oracle");
            view.projection.orthographic = true;
            check(!tiles.build(view, lights, true), "orthographic depth path");
            view.projection.orthographic = false;
            view.projection.nearPlane = 0;
            check(tiles.build(view, lights, true) != wide && !tiles.layered, "invalid near fallback");
            view.projection.nearPlane = camera.nearPlane;
            for (auto &light : lights) light.parameters[0] = 300;
            check(!tiles.build(view, lights, true), "dense depth overhead");
        }
    }
}

void coverage() {
    check_depth_masks();
    Tiles tiles;
    for (const auto yaw : {0.f, 1.57f, -1.23f}) {
        Transform pose;
        pose.rotation = FromAxisAngle({.1f, 1, .15f}, yaw);
        pose.position = {192.f, 123.f, -847.f};
        auto view = make_render_view({}, pose, 16.f / 9);
        view.viewProjection.m[8] += .002f;
        auto lights = grid(pose);
        // A light entirely between the near plane and the eye can still
        // illuminate the fog. The last word contains a directional light.
        const auto p = pose.position + TransformVector(Rotation(pose.rotation), {0, 0, .02f});
        auto &nearLight = lights[32];
        nearLight.position[0] = p.x;
        nearLight.position[1] = p.y;
        nearLight.position[2] = p.z;
        nearLight.parameters[0] = .01f;
        check(tiles.build(view, lights), "sparse perspective grid disabled");
        const auto packed = tiles.description(lights);
        check(packed.size == 401 * 64 && packed.stride == 64 &&
              !std::memcmp(lights.data(), packed.initialData.data(), lights.size() * 64),
              "light prefix changed");
        for (unsigned y = 0; y <= 48; ++y) for (unsigned x = 0; x <= 96; ++x) {
            const auto ray = TransformVector(Rotation(pose.rotation),
                {(float(x)/48-1)*10, (float(y)/24-1)*5.5f, 10});
            const auto clip = TransformVector4(view.viewProjection, {ray.x, ray.y, ray.z, 0});
            if (std::abs(clip.x) > clip.w || std::abs(clip.y) > clip.w) continue;
            const auto col = std::min(15u, unsigned((clip.x/clip.w*.5f+.5f)*16));
            const auto row = std::min(8u, unsigned((clip.y/clip.w*.5f+.5f)*9));
            GpuLightData data;
            std::memcpy(&data, packed.initialData.data() + (257 + row*16 + col)*64, sizeof(data));
            for (unsigned i = 0; i < lights.size(); ++i) {
                const auto &l = lights[i];
                const auto &q = l.position;
                const auto center = Vec3{q[0], q[1], q[2]} - pose.position;
                const auto closest = ray * std::clamp(Dot(center,ray)/Dot(ray,ray), 0.f, 1.f);
                if (q[3] && LengthSquared(center-closest) > l.parameters[0]*l.parameters[0]) continue;
                const auto j = (i / 32) % 4;
                const auto low = i < 128 ? data.position[j] : data.colorIntensity[j];
                const auto high = i < 128 ? data.direction[j] : data.parameters[j];
                check((unsigned(low) | (unsigned(high)<<16)) & (1u << (i % 32)),
                      "tile missed an intersecting light");
            }
        }
        view.projection.orthographic = true;
        check(!tiles.build(view, lights), "orthographic fallback");
        view.projection.orthographic = false;
        for (auto &light : lights) light.parameters[0] = 1e4f;
        check(!tiles.build(view, lights), "dense fallback");
        lights.resize(31);
        check(!tiles.build(view, lights), "small fallback");
    }
}

void benchmark() {
    auto view = make_render_view({}, {}, 16.f / 9);
    auto lights = grid({});
    Tiles tiles;
    std::array<double, 201> times{};
    for (auto &elapsed : times) {
        lights[3].position[0] += .0001f;
        const auto start = std::chrono::steady_clock::now();
        check(tiles.build(view, lights, true) && !tiles.layered, "coplanar benchmark mode");
        const auto buffer = tiles.description(lights);
        elapsed = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start).count();
        check(buffer.initialData.size() == 401*64, "tile payload size");
    }
    std::sort(times.begin(), times.end());
    std::vector<unsigned> counts;
    for (const auto &mask : tiles.masks) {
        unsigned count = 0;
        for (auto bits : mask)
            for (; bits; bits &= bits-1) ++count;
        counts.push_back(count);
    }
    std::sort(counts.begin(), counts.end());
    std::cout << "lights=256 avg_candidates=" << double(tiles.candidates)/Tiles::tileCount
              << " p95_candidates=" << counts[95*counts.size()/100]
              << " tile_build_pack_median_us=" << times[100] << " p95_us=" << times[190] << '\n';
    view.projection.nearPlane = .1f;
    view.projection.farPlane = 120;
    for (bool wide : {false, true}) {
        lights = streets({}, wide);
        for (bool depth : {false, true}) {
            bool active = false;
            for (auto &elapsed : times) {
                lights[1].position[0] += .0001f;
                const auto start = std::chrono::steady_clock::now();
                active = tiles.build(view, lights, depth);
                const auto buffer = active ? tiles.description(lights) : BufferDesc{};
                elapsed = std::chrono::duration<double, std::micro>(
                    std::chrono::steady_clock::now() - start).count();
                check(buffer.initialData.size() == (depth ? 465 : wide ? 0 : 401)*64,
                      "unexpected auto selection");
            }
            std::sort(times.begin(), times.end());
            unsigned total = 0;
            for (float z : {6.f,12.f,24.f,48.f,96.f})
                for (const auto &xy : tiles.masks) {
                    if (!active) { total += 256; continue; }
                    for (unsigned i = 0; i < 8; ++i) {
                        auto bits = xy[i];
                        if (tiles.layered) bits &= tiles.layers[tiles.depth_bin(z)][i];
                        for (; bits; bits &= bits-1) ++total;
                    }
                }
            std::cout << (wide ? "wide" : "streets")
                      << " path=" << (tiles.layered ? "XYZ" : active ? "XY" : "linear")
                      << " avg_candidates=" << double(total)/(Tiles::tileCount*5)
                      << " build_pack_median_us=" << times[100] << " p95_us=" << times[190] << '\n';
        }
    }
}

bool compare_frames(BackendApi api, bool measure) {
    const unsigned width = measure ? 960 : 160, height = measure ? 540 : 90;
    Renderer renderer(api, {nullptr, width, height});
    if (!renderer.initialize() || (api != BackendApi::Null &&
        (!renderer.capabilities().deviceReady || !renderer.capabilities().supportsTextureReadback))) {
        if (api == BackendApi::Null)
            throw std::runtime_error("device initialization failed " + renderer.last_error());
        std::cerr << "GPU readback unavailable " << renderer.last_error() << '\n';
        return false;
    }
    PbrMaterialLibrary library;
    if (!library.initialize(renderer, "rgba8"))
        throw std::runtime_error("PBR programs failed " + library.last_error() + renderer.last_error());
    PbrMaterialDesc surface;
    surface.name = "light_tiles";
    surface.doubleSided = true;
    const auto tiled = library.create_material(renderer, surface);
    // Use the very same shader through the external program interface. It
    // receives the regular buffer and performs the full reference scan.
    ForwardMaterialProgram external;
    external.fragment = [](BackendApi backend, bool) {
        return builtin_pbr_shader(backend, ShaderStage::Fragment);
    };
    const auto linear = library.create_material(renderer, surface, external);
    const auto fixed = library.create_material(renderer, surface, {builtin_linear_pbr_fragment, {}, true});
    if (!tiled || !linear || !fixed)
        throw std::runtime_error("light materials failed " + library.last_error() + renderer.last_error());
    const PbrMeshVertex v[] = {{{-8,-5,6},{},{0,0,-1}}, {{-8,5,6},{},{0,0,-1}},
                               {{8,5,6},{},{0,0,-1}}, {{8,-5,6},{},{0,0,-1}}};
    const unsigned indices[] = {0,1,2, 0,2,3};
    BufferDesc vb{sizeof(v), sizeof(v[0]), true}, ib{sizeof(indices), 4, false, true};
    vb.initialData.resize(sizeof(v));
    ib.initialData.resize(sizeof(indices));
    std::memcpy(vb.initialData.data(), v, sizeof(v));
    std::memcpy(ib.initialData.data(), indices, sizeof(indices));
    const TextureDesc color{width, height, 1, 1, "rgba8", true};
    TextureDesc depth{width, height, 1, 1, "d24s8"};
    depth.depthStencil = true;
    const auto target = renderer.create_texture(color);
    const auto z = renderer.create_depth_stencil(depth);
    World world;
    auto &ecs = world.ecs();
    const auto quad = ecs.create();
    ecs.emplace<TransformComponent>(quad, TransformComponent{});
    ecs.emplace<MeshRendererComponent>(quad, MeshRendererComponent{
        renderer.create_buffer(vb), renderer.create_buffer(ib), tiled, 6});
    std::vector<Entity> entities;
    for (const auto &l : grid({})) {
        const auto e = ecs.create();
        entities.push_back(e);
        TransformComponent transform;
        transform.local.position = {l.position[0], l.position[1], l.position[2]};
        LightComponent light;
        light.type = LightType(unsigned(l.position[3]));
        light.range = l.parameters[0];
        light.intensity = .45f;
        ecs.emplace<TransformComponent>(e, transform);
        ecs.emplace<LightComponent>(e, light);
    }
    ForwardRenderer forward;
    RenderScene scene;
    auto view = make_render_view({}, {}, 16.f/9);
    using Clock = std::chrono::steady_clock;
    ResourceHandle resident{};
    auto submit = [&](ResourceHandle material, bool expectTiles, bool expectDepth,
                      Clock::time_point *built = nullptr) {
        ecs.get<MeshRendererComponent>(quad).material = material;
        renderer.begin_graph();
        scene.extract(world, renderer, 16.f/9, &view);
        forward.build(renderer, scene, target, color, z, depth);
        const auto publicLights = renderer.resource_description(forward.light_buffer());
        check(publicLights && std::get<BufferDesc>(*publicLights).size == 256*64,
              "private masks leaked into the public buffer");
        resident = {};
        ResourceHandle privateLights{}, bound{};
        for (const auto &node : renderer.graph().resources()) {
            if (node.external && node.handle.kind != ResourceKind::Buffer) continue;
            if (auto *b = std::get_if<BufferDesc>(&node.description)) {
                if (b->structuredBuffer && b->size == (expectDepth ? 465 : 401)*64) {
                    privateLights = node.handle;
                    if (node.external) {
                        check(b->initialData.empty(), "resident mask copied into graph");
                        resident = node.handle;
                    }
                }
            } else if (auto *m = std::get_if<MaterialDesc>(&node.description)) {
                for (const auto &binding : m->bindings)
                    if (binding.slot == 5 && !binding.space)
                        bound = binding.resource;
            }
        }
        check(bool(privateLights) == expectTiles &&
              bound.id == (expectTiles ? privateLights : forward.light_buffer()).id,
              "wrong light buffer bound for this frame");
        if (built) *built = Clock::now();
        std::string error;
        if (!renderer.execute_graph(renderer.graph(), &error)) throw std::runtime_error(error);
    };
    auto pixels = [&]() {
        TextureReadback result;
        if (api != BackendApi::Null && !renderer.read_texture({target}, result))
            throw std::runtime_error(renderer.last_error());
        if (api != BackendApi::Null && result.rowPitch != width * 4) {
            check(result.rowPitch >= width * 4 && result.data.size() >= result.rowPitch * height,
                  "invalid light comparison row pitch");
            for (unsigned y = 1; y < height; ++y)
                std::memmove(result.data.data() + y * width * 4,
                             result.data.data() + y * result.rowPitch, width * 4);
            result.data.resize(width * height * 4);
        }
        return std::move(result.data);
    };
    auto draw = [&](ResourceHandle material, bool expectTiles, bool expectDepth = false) {
        submit(material, expectTiles, expectDepth);
        return pixels();
    };
    // Include a final drain in throughput, then verify the last submitted image.
    auto stream = [&](const char *path, bool depthBins, const std::vector<std::uint8_t> &reference) {
        constexpr unsigned count = 180;
        for (unsigned i = 0; i < 12; ++i) submit(tiled, true, depthBins);
        renderer.wait_idle();
        auto last = renderer.gpu_time_sample().frame;
        std::vector<double> gpu;
        gpu.reserve(count);
        std::array<double, count> build{}, execute{};
        const auto ms = [](Clock::duration d) {
            return std::chrono::duration<double, std::milli>(d).count();
        };
        const auto start = Clock::now();
        for (unsigned i = 0; i < count; ++i) {
            auto begin = Clock::now(), built = begin;
            submit(tiled, true, depthBins, &built);
            build[i] = ms(built - begin);
            execute[i] = ms(Clock::now() - built);
            const auto sample = renderer.gpu_time_sample();
            if (sample.nanoseconds && sample.frame != last) {
                gpu.push_back(sample.nanoseconds * 1.e-6);
                last = sample.frame;
            }
        }
        renderer.wait_idle();
        const auto elapsed = ms(Clock::now() - start);
        const auto image = pixels();
        check(image == reference, "streamed lighting differs from full scan");
        std::uint32_t checksum = 2166136261u;
        for (auto byte : image) checksum = (checksum ^ byte) * 16777619u;
        std::sort(build.begin(), build.end());
        std::sort(execute.begin(), execute.end());
        std::sort(gpu.begin(), gpu.end());
        std::cout << "path=" << path << " fog=" << view.fog.density << " frames=" << count
                  << " drained_mean_ms=" << elapsed/count
                  << " build_p50_ms=" << build[count/2]
                  << " execute_p50_ms=" << execute[count/2]
                  << " execute_p95_ms=" << execute[count*95/100]
                  << " gpu_samples=" << gpu.size();
        if (!gpu.empty())
            std::cout << " gpu_p50_ms=" << gpu[gpu.size()/2]
                      << " gpu_p95_ms=" << gpu[gpu.size()*95/100];
        std::cout << " image=" << checksum << '\n';
    };
    std::vector<std::uint8_t> previous;
    for (float density : {0.f,.08f}) {
        view.fog.density = density;
        const auto a = draw(tiled, true);
        const auto b = draw(linear, false);
        check(a == b, "tiled output differs from full scan");
        check(b == draw(fixed, false), "fixed light shader differs from full scan");
        check(draw(tiled, true) == a && resident, "stable masks were not promoted");
        const auto cached = resident;
        check(draw(tiled, true) == a && resident.id == cached.id, "stable masks churned");
        if (api != BackendApi::Null) {
            check(a.size() == width * height * 4 && a != previous, "inactive fog frame");
            previous = a;
        }
        if (measure) {
            // End-to-end, including extraction, graph execution and synchronous
            // readback. Alternate order to reduce GPU clock and warm-up bias.
            std::array<double, 31> masked{}, full{};
            stream("grid_xy", false, a);
            const auto profile = [&](bool useTiles, int i) {
                const auto start = Clock::now();
                const auto pixels = draw(useTiles ? tiled : linear, useTiles);
                const auto elapsed = Clock::now() - start;
                check(pixels == a, "profile pixels changed");
                if (i >= 0)
                    (useTiles ? masked : full)[i] =
                        std::chrono::duration<double, std::milli>(elapsed).count();
            };
            for (int i = -4; i < int(masked.size()); ++i) {
                profile(i % 2 == 0, i);
                profile(i % 2 != 0, i);
            }
            std::sort(masked.begin(), masked.end());
            std::sort(full.begin(), full.end());
            const char *name = api == BackendApi::DirectX12 ? "dx12" :
                               api == BackendApi::Vulkan ? "vulkan" : "dx11";
            std::cout << name << ' ' << width << 'x' << height << " lights=256 fog=" << density
                      << " full_readback_median_ms=" << full[15]
                      << " tiled_readback_median_ms=" << masked[15]
                      << " full_p95_ms=" << full[29] << " tiled_p95_ms=" << masked[29] << '\n';
        }
    }
    // A non-geometric edit also changes the private prefix, even with identical masks.
    auto &intensity = ecs.get<LightComponent>(entities[128]).intensity;
    intensity = 0;
    const auto edited = draw(tiled, true);
    check(!resident && edited == draw(linear, false), "light revision reused stale data");
    intensity = .45f;
    // Keep capacity at the previous high-water mark across scene changes.
    // Neither an old mask nor an old light count may survive these transitions.
    for (auto e : entities) ecs.get<LightComponent>(e).range = 100;
    check(draw(tiled, false) == draw(linear, false), "dense light fallback");
    for (unsigned i = 0; i < entities.size(); ++i) {
        auto &lamp = ecs.get<LightComponent>(entities[i]);
        lamp.visible = i < 17;
        lamp.range = 1.3f;
    }
    check(draw(tiled, false) == draw(linear, false), "small light fallback");
    for (auto e : entities) ecs.get<LightComponent>(e).visible = true;
    ecs.get<TransformComponent>(entities.back()).local.position = {0, 0, 5};
    ecs.get<LightComponent>(entities.back()).type = LightType::Point;
    check(draw(tiled, true) == draw(linear, false), "sparse light reactivation");
    // A foreground light contributes to fog along the entire segment but
    // cannot illuminate the surface. The near street illuminates the quad.
    const auto rig = streets({});
    for (unsigned i = 0; i < entities.size(); ++i) {
        const auto &p = rig[i].position;
        auto &lamp = ecs.get<LightComponent>(entities[i]);
        lamp.type = LightType(unsigned(p[3]));
        lamp.range = rig[i].parameters[0];
        ecs.get<TransformComponent>(entities[i]).local.position = {p[0],p[1],p[2]-1};
    }
    ecs.get<TransformComponent>(entities[1]).local.position = {0,0,2};
    ecs.get<LightComponent>(entities[1]).range = 1.5f;
    previous.clear();
    for (auto density : {0.f,.08f}) {
        view.fog.density = density;
        const auto reference = draw(linear, false);
        std::array<std::array<double, 21>, 3> times{};
        for (int i = -1; i < (measure ? 21 : 0); ++i) {
            for (int j = 0; j < 3; ++j) {
                const int mode = (i+1+j)%3;
                view.projection.lightDepthBins = mode == 2;
                const auto start = std::chrono::steady_clock::now();
                const auto pixels = draw(mode ? tiled : linear, mode != 0, mode == 2);
                if (i >= 0)
                    times[mode][i] = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start).count();
                check(pixels == reference, "layered lighting or fog differs from full scan");
            }
        }
        if (api != BackendApi::Null)
            check(reference != previous, "inactive layered fog");
        previous = reference;
        if (measure) {
            view.projection.lightDepthBins = true;
            stream("streets_xyz", true, reference);
            std::cout << "streets lights=256 fog=" << density;
            unsigned i = 0;
            for (const auto name : {"full", "xy", "xyz"}) {
                auto &samples = times[i++];
                std::sort(samples.begin(), samples.end());
                std::cout << ' ' << name << "_readback_median_ms=" << samples[10]
                          << ' ' << name << "_p95_ms=" << samples[19];
            }
            std::cout << '\n';
        }
    }
    // XY alone is too dense for this rig. The depth distribution still
    // allows the combined path, including for a jittered projection.
    const auto wide = streets({}, true);
    for (unsigned i = 0; i < entities.size(); ++i) {
        const auto &p = wide[i].position;
        ecs.get<TransformComponent>(entities[i]).local.position = {p[0],p[1],p[2]};
        ecs.get<LightComponent>(entities[i]).range = wide[i].parameters[0];
    }
    ecs.get<TransformComponent>(quad).local.position.z = 2;
    view.viewProjection.m[8] += .002f;
    view.projection.lightDepthBins = false;
    const auto reference = draw(tiled, false);
    view.projection.lightDepthBins = true;
    check(draw(tiled, true, true) == reference, "wide lights differ from full scan");
    forward.release(renderer);
    library.release(renderer);
    return true;
}
} // namespace

int main(int argc, char **argv) {
    try {
        const std::string_view mode = argc == 2 ? argv[1] : "";
        if (mode == "--benchmark") benchmark();
        else {
            coverage();
            ray_bins();
            const bool measure = mode == "--benchmark-dx11" || mode == "--benchmark-dx12" ||
                                 mode == "--benchmark-vulkan";
            const auto api = mode == "--gpu-dx11" || mode == "--benchmark-dx11" ? BackendApi::DirectX11
                           : mode == "--gpu-dx12" || mode == "--benchmark-dx12" ? BackendApi::DirectX12
                           : mode == "--gpu-vulkan" || mode == "--benchmark-vulkan" ? BackendApi::Vulkan
                           : BackendApi::Null;
            check(mode.empty() || api != BackendApi::Null, "unknown lighting test mode");
            if (!compare_frames(api, measure)) return 77;
        }
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
