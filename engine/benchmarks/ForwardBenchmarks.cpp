#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/core/Hash.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace shinkou::render;
namespace {
using Clock = std::chrono::steady_clock;
double ms(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}
void report(const char *label, std::vector<double> &samples) {
    std::sort(samples.begin(), samples.end());
    std::cout << ' ' << label << "_p50_ms=" << samples[(samples.size() - 1) / 2]
              << ' ' << label << "_p95_ms=" << samples[(samples.size() * 95 + 99) / 100 - 1];
}

template <typename T> std::vector<std::uint8_t> bytes(const T &values) {
    std::vector<std::uint8_t> result(sizeof(values));
    std::memcpy(result.data(), &values, sizeof(values));
    return result;
}

void run(unsigned count, unsigned materials, unsigned frames, bool depthAndShadows,
         BackendApi api = BackendApi::Null) {
    Renderer renderer(api, {nullptr, 1280, 720, false, false});
    PbrMaterialLibrary library;
    if (!renderer.initialize() || !library.initialize(renderer))
        throw std::runtime_error(renderer.last_error());
    const TextureDesc color{1280, 720, 1, 1, "rgba16f", true};
    const TextureDesc z{1280, 720, 1, 1, "d24s8"};
    const auto target = renderer.create_texture(color);
    const auto depth = renderer.create_depth_stencil(z);
    const auto atlas = renderer.create_depth_stencil(z);
    const PbrMeshVertex vertices[]{{{-.025f,-.025f,0},{0,1},{0,0,-1}},
                                   {{0,.025f,0},{.5f,0},{0,0,-1}},
                                   {{.025f,-.025f,0},{1,1},{0,0,-1}}};
    const std::uint32_t indices[]{0,1,2};
    const auto vb = renderer.create_buffer({sizeof(vertices), sizeof(PbrMeshVertex), true, false, bytes(vertices)});
    const auto ib = renderer.create_buffer({sizeof(indices), 4, false, true, bytes(indices)});
    shinkou::World world;
    auto &ecs = world.ecs();
    const auto sun = ecs.create();
    LightComponent directional;
    directional.castsShadow = true;
    ecs.emplace<LightComponent>(sun, directional);
    ecs.emplace<TransformComponent>(sun, TransformComponent{});
    std::vector<ResourceHandle> surfaces;
    for (unsigned i = 0; i < materials; ++i) {
        PbrMaterialDesc desc;
        desc.name = std::to_string(i);
        desc.doubleSided = true;
        desc.emissiveFactor = {1, 0, 0};
        surfaces.push_back(library.create_material(renderer, desc));
        if (!surfaces.back())
            throw std::runtime_error(renderer.last_error());
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto entity = ecs.create();
        TransformComponent pose;
        pose.local.position = {(float(i % 32) + .5f) / 16 - 1, (float(i / 32) + .5f) / 16 - 1, .5f};
        ecs.emplace<TransformComponent>(entity, pose);
        ecs.emplace<MeshRendererComponent>(entity, MeshRendererComponent{vb, ib, surfaces[i % materials], 3});
    }
    RenderScene scene;
    ForwardRenderer forward;
    std::vector<double> build, compile, submit, total;
    Clock::time_point measuredStart;
    for (unsigned i = 0; i < frames + 5; ++i) {
        if (i == 5) {
            renderer.wait_idle();
            measuredStart = Clock::now();
        }
        const auto draws = renderer.stats().drawCalls;
        const auto start = Clock::now();
        renderer.begin_graph();
        scene.extract(world, renderer);
        auto &graph = renderer.graph();
        if (depthAndShadows) {
            forward.build_depth(renderer, graph, scene, scene.view(), library.shadow_pipeline(),
                                depth, z, &library);
            forward.build_shadows(renderer, scene, {}, library.shadow_pipeline(), atlas, z,
                                  &graph, &library);
        }
        forward.build(renderer, scene, target, color, depth, z, {}, &graph, nullptr, depthAndShadows);
        const auto built = Clock::now();
        std::string error;
        if (!graph.compile(&error))
            throw std::runtime_error(error);
        const auto compiled = Clock::now();
        if (!renderer.execute_graph(graph, &error))
            throw std::runtime_error(error);
        const auto end = Clock::now();
        if (renderer.stats().drawCalls - draws != count * (depthAndShadows ? 6u : 1u))
            throw std::runtime_error("unexpected draw count");
        if (i >= 5) {
            build.push_back(ms(start, built));
            compile.push_back(ms(built, compiled));
            submit.push_back(ms(compiled, end));
            total.push_back(ms(start, end));
        }
    }
    renderer.wait_idle();
    const double mean = ms(measuredStart, Clock::now()) / frames;
    if (renderer.capabilities().supportsTextureReadback) {
        TextureReadback image;
        if (!renderer.read_texture({target}, image))
            throw std::runtime_error(renderer.last_error());
        std::size_t lit = 0;
        for (unsigned y = 0; y < color.height; ++y)
            for (unsigned x = 0; x < color.width; ++x) {
                std::uint16_t red;
                std::memcpy(&red, image.data.data() + y * image.rowPitch + x * 8, 2);
                lit += red >= 0x3b00 && red < 0x7c00;
            }
        if (lit < count * 32)
            throw std::runtime_error("too few visible pixels in the final frame");
        auto hash = shinkou::core::fnv1aOffset;
        for (unsigned y = 0; y < color.height; ++y)
            hash = shinkou::core::hash_bytes(image.data.data() + y * image.rowPitch,
                                              color.width * 8, hash);
        std::cout << "lit=" << lit << " rgba16f=" << std::hex << hash << std::dec << ' ';
    }
    const char *name = api == BackendApi::DirectX11 ? "DX11" : api == BackendApi::DirectX12 ? "DX12"
                        : api == BackendApi::Vulkan ? "Vulkan" : "Null";
    std::cout << name << " meshes=" << count << " materials=" << materials << " frames=" << frames
              << " shadows=" << depthAndShadows << " passes=" << renderer.graph().passes().size()
              << " resources=" << renderer.graph().resources().size() << " drained_mean_ms=" << mean;
    report("extract_build", build);
    report("compile", compile);
    report("execute", submit);
    report("total", total);
    std::cout << '\n';
    forward.release(renderer);
    library.release(renderer);
}

void unload(unsigned count) {
    Renderer renderer;
    if (!renderer.initialize())
        throw std::runtime_error(renderer.last_error());
    std::vector<double> times;
    std::vector<ResourceHandle> handles(count);
    for (unsigned run = 0; run < 11; ++run) {
        for (auto &handle : handles)
            handle = renderer.create_buffer({64, 16});
        const auto start = Clock::now();
        for (auto handle : handles)
            renderer.destroy_resource(handle);
        const auto end = Clock::now();
        if (renderer.stats().resourceDestroys != (run + 1) * count)
            throw std::runtime_error("resource destruction failed");
        if (run)
            times.push_back(ms(start, end));
    }
    std::cout << "Null buffers=" << count;
    report("unload", times);
    std::cout << '\n';
}
} // namespace

int main(int argc, char **argv) try {
    unsigned frames = 300;
    BackendApi api = BackendApi::Null;
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--quick") frames = 30;
        else if (arg == "dx11") api = BackendApi::DirectX11;
        else if (arg == "dx12") api = BackendApi::DirectX12;
        else if (arg == "vulkan") api = BackendApi::Vulkan;
        else throw std::runtime_error("expected [--quick] [dx11|dx12|vulkan]");
    }
    if (api != BackendApi::Null) {
        run(256, 16, frames, true, api);
        return 0;
    }
    run(16, 4, frames, true);
    run(1024, 512, frames, false);
    run(1024, 16, frames, true);
    unload(4096);
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
