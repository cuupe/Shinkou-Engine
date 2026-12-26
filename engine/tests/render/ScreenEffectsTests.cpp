#include "shinkou/render/GraphicsSettings.h"
#include "shinkou/render/StandardRenderPipeline.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::render;

void require(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}
template <class T> std::vector<std::uint8_t> bytes(const T &data) {
    const auto *p = reinterpret_cast<const std::uint8_t *>(&data);
    return {p, p + sizeof(data)};
}
constexpr unsigned width = 97, height = 65;
using Clock = std::chrono::steady_clock;

int red(const TextureReadback &readback, unsigned x, unsigned y = height / 2) {
    return readback.data.at(y * readback.rowPitch + x * 4);
}

void check_settings() {
    GraphicsSettings parsed;
    std::string error;
    require(parse_graphics_settings(R"({"hierarchicalReflections":true,"tileMotionBlur":true,
        "layeredDof":true,"toneMapper":"pbrNeutral"})", parsed, error), error);
    const auto &p = parsed.pipeline;
    require(p.hierarchicalReflections && p.tileMotionBlur && p.film.layeredDof &&
            p.display.toneMapper == ToneMapper::PbrNeutral, "screen settings lost");
    require(!parse_graphics_settings(R"({"tileMotionBlur":3})", parsed, error), "invalid boolean");
    require(!quality_preset(QualityPreset::Low).hierarchicalReflections, "low preset has MRT");
}

void exercise(Renderer &renderer, bool enhanced, bool benchmark, bool production) {
    StandardRenderPipeline pipeline;
    StandardRenderPipelineDesc config;
    config.width = width;
    config.height = height;
    config.presentationFormat = "rgba8";
    config.taa = config.temporalJitter = config.exposure = config.bloom = false;
    config.shadows.enabled = false;
    config.display.toneMapper = ToneMapper::PbrNeutral;
    config.ssr = config.ssao = true;
    config.motionBlur = config.motionVectors = true;
    config.hierarchicalReflections = config.tileMotionBlur = enhanced;
    require(pipeline.initialize(renderer, config), pipeline.last_error());
    TextureDesc target;
    target.width = width;
    target.height = height;
    target.renderTarget = true;
    auto color = renderer.create_texture(target);
    require(bool(color), renderer.last_error());
    const std::uint32_t indices[]{0, 1, 2, 0, 2, 3};
    auto ib = renderer.create_buffer({sizeof(indices), 4, false, true, bytes(indices)});
    const auto vertices = [&](float r, math::Vec3 normal) {
        const PbrMeshVertex v[]{{{-r, -r, 0}, {0, 1}, normal}, {{-r, r, 0}, {0, 0}, normal},
                                {{r, r, 0}, {1, 0}, normal}, {{r, -r, 0}, {1, 1}, normal}};
        return renderer.create_buffer({sizeof(v), sizeof(PbrMeshVertex), true, false, bytes(v)});
    };
    auto receiver = vertices(.35f, {.9396926f, 0, -.3420201f});
    auto emitter = vertices(.25f, {0, 0, -1});
    World world;
    auto &ecs = world.ecs();
    const auto add = [&](ResourceHandle vb, ResourceHandle material, float x, float z) {
        require(bool(material) && vb && ib, pipeline.last_error() + renderer.last_error());
        auto e = ecs.create();
        TransformComponent pose;
        pose.local.position = {x, 0, z};
        ecs.emplace<TransformComponent>(e, pose);
        ecs.emplace<MeshRendererComponent>(e, MeshRendererComponent{vb, ib, material, 6});
        return e;
    };
    CameraComponent camera;
    camera.orthographic = true;
    camera.orthographicSize = 2;
    camera.farPlane = 25;
    math::Transform pose;
    pose.position.z = -5;
    auto view = make_render_view(camera, pose, float(width) / height);
    PbrMaterialDesc mirror;
    mirror.metallic = 1;
    mirror.roughness = .05f;
    mirror.doubleSided = true;
    mirror.instanced = true;
    auto glossy = pipeline.create_material(renderer, mirror);
    auto object = add(receiver, glossy, -.62f, 0);
    PbrMaterialDesc lamp;
    lamp.emissiveFactor = {1, 0, 0};
    lamp.clearCoat = .2f;
    lamp.doubleSided = true;
    const auto light = add(emitter, pipeline.create_material(renderer, lamp), .64f, 1.5f);

    const auto frame = [&](bool read = true) {
        renderer.begin_graph();
        require(pipeline.build_world(renderer, world, color, 1.f / 60, &view),
                pipeline.last_error() + " " + renderer.last_error());
        std::string error;
        bool submitted = renderer.execute_graph(renderer.graph(), &error);
        pipeline.complete_frame(submitted);
        require(submitted, error + " " + renderer.last_error());
        TextureReadback pixels;
        if (read) require(renderer.read_texture({color}, pixels), renderer.last_error());
        return pixels;
    };
    const auto has = [&](std::string_view name) {
        for (const auto &pass : renderer.graph().passes()) if (pass.name == name) return true;
        return false;
    };
    auto first = frame();
    // Exercise a padded row pitch and reuse of both the caller's allocation
    // and a larger native staging surface. Compare against a full-size read.
    TextureReadback region;
    region.data.reserve(first.data.size());
    for (unsigned extent : {7u, 59u, 1u}) {
        TextureReadbackRequest request{color};
        request.x = 16;
        request.y = 28;
        request.width = extent;
        request.height = 9;
        request.maxBytes = extent * 4 * request.height;
        require(renderer.read_texture(request, region), renderer.last_error());
        require(region.width == extent && region.height == request.height &&
                region.rowPitch == extent * 4 && region.data.size() == request.maxBytes,
                "readback extent or padding changed");
        for (unsigned y = 0; y < request.height; ++y) {
            const auto *src = first.data.data() + (request.y + y) * first.rowPitch + request.x * 4;
            require(std::equal(src, src + region.rowPitch, region.data.data() + y * region.rowPitch),
                    "cropped readback differs from full frame");
        }
    }
    require(has("ssr/hiz_1") == enhanced && has("ssr/hiz_4") == enhanced &&
            has("motion_blur/neighbor_max") == enhanced, "unexpected effect passes");
    auto &resources = pipeline.last_plan().resources;
    auto data = std::find_if(resources.begin(), resources.end(),
                             [](const auto &r) { return r.name == "surface_data"; });
    require((data != resources.end()) == enhanced, "surface data was not allocated on demand");
    if (enhanced) {
        unsigned w = width, h = height, levels = 0;
        for (const auto &pass : renderer.graph().passes()) {
            if (pass.name.find("ssr/hiz_") != 0) continue;
            auto *target = renderer.graph().find_resource(pass.accesses[0].resource);
            const auto &tex = std::get<TextureDesc>(target->description);
            w = (w + 1) / 2;
            h = (h + 1) / 2;
            require(tex.width == w && tex.height == h && tex.format == "r32f", "odd depth extent");
            ++levels;
        }
        require(levels == 4, "missing reduced levels");
    }
    int sharp = red(first, 28);
    std::cout << "enhanced=" << enhanced << " reflected=" << sharp
              << " target=" << red(first, 69) << std::endl;
    require(red(first, 69) > 205 && red(first, 69) < 255, "neutral shoulder");
    mirror.roughness = 1;
    auto &surface = ecs.get<MeshRendererComponent>(object);
    surface.material = pipeline.create_material(renderer, mirror);
    require(bool(surface.material), pipeline.last_error());
    auto rough = frame();
    if (enhanced) require(sharp > 125 && red(rough, 28) < 12, "roughness did not gate reflection");
    require(!has("depth_of_field/split"), "disabled lens allocated DOF targets");

    FilmSettings film;
    film.layeredDof = enhanced;
    film.focusDistance = 5;
    film.focusHalfRange = .05f;
    film.aperture = 6;
    film.maxBlurPixels = 10;
    film.samples = 32;
    require(pipeline.set_film(film), pipeline.last_error());
    auto blurred = frame();
    require(has("depth_of_field/gather") == enhanced, "wrong lens path");
    require(red(blurred, 69) > 30 && red(blurred, 28) < 15, "lens mixed unrelated layers");
    if (!enhanced && !benchmark) {
        // Exercise the tail by itself, after a complete group and at the upper bound.
        for (unsigned taps : {1u, 3u, 5u, 31u, 64u}) {
            film.samples = taps;
            require(pipeline.set_film(film), pipeline.last_error());
            const auto sample = frame();
            require(red(sample, 69) > 30 && red(sample, 28) < 15, "invalid lens tap count");
        }
        film.samples = 32;
    }
    film.focusDistance = 6.5f;
    require(pipeline.set_film(film), pipeline.last_error());
    auto focused = frame();
    require(red(focused, 69) >= red(blurred, 69) && red(focused, 69) > 200, "focus lost target");
    if (enhanced) require(red(focused, 62) > red(blurred, 62) + 5, "DOF did not soften boundary");

    require(pipeline.set_film({}), pipeline.last_error());
    (void)frame();
    ecs.get<TransformComponent>(light).local.position.x = 1.23f;
    auto moving = frame();
    auto stopped = frame();
    if (enhanced) require(red(moving, 78) > red(stopped, 78) + 5,
                          "tile blur failed to cross the silhouette");
    pipeline.invalidate_history();
    auto cut = frame();
    require(red(cut, 78) == red(stopped, 78), "stale velocity after camera cut");

    if (benchmark) {
        const unsigned w = production ? 1920 : 1280, h = production ? 1080 : 720;
        renderer.wait_idle();
        renderer.destroy_resource(color);
        require(pipeline.resize(renderer, w, h), pipeline.last_error());
        target.width = w;
        target.height = h;
        color = renderer.create_texture(target);
        view = make_render_view(camera, pose, float(w) / h);
        surface.material = glossy;
        ecs.get<TransformComponent>(light).local.position.x = .64f;
        require(pipeline.set_film(film), pipeline.last_error());
        for (unsigned i = 0; i < 6; ++i) frame(false);
        renderer.wait_idle();
        const unsigned count = production ? 180 : 60;
        std::vector<double> gpu;
        gpu.reserve(count);
        auto lastSample = renderer.gpu_time_sample().frame;
        auto start = Clock::now();
        for (unsigned i = 0; i < count; ++i) {
            frame(false);
            const auto sample = renderer.gpu_time_sample();
            if (sample.nanoseconds && sample.frame != lastSample) {
                gpu.push_back(double(sample.nanoseconds) * .000001);
                lastSample = sample.frame;
            }
        }
        renderer.wait_idle();
        const auto elapsed = Clock::now() - start;
        std::sort(gpu.begin(), gpu.end());
        if (!gpu.empty())
            std::cout << "gpu_count=" << gpu.size() << " gpu_p50_ms=" << gpu[gpu.size()/2]
                      << " gpu_p95_ms=" << gpu[gpu.size()*95/100] << " ";
        std::cout << "size=" << w << "x" << h << " frames=" << count
                  << " drained_mean_ms="
                  << std::chrono::duration<double, std::milli>(elapsed).count()/count
                  << std::endl;
    }
    pipeline.release(renderer);
    for (auto h : {receiver, emitter, ib, color}) renderer.destroy_resource(h);
}
} // namespace

int main(int argc, char **argv) try {
    check_settings();
    std::string api = argc > 1 ? argv[1] : "dx11";
    const bool production = argc > 2 && std::string(argv[2]) == "--production";
    RenderBackendConfig options{nullptr, width, height, false, !production};
    options.framesInFlight = 3;
    Renderer renderer(api == "dx12" ? BackendApi::DirectX12 :
                      api == "vulkan" ? BackendApi::Vulkan : BackendApi::DirectX11, options);
    if (!renderer.initialize() || !renderer.capabilities().deviceReady) {
        std::cerr << renderer.last_error() << std::endl;
        return 77;
    }
    for (bool enhanced : {false, true}) exercise(renderer, enhanced, argc > 2, production);
    std::cout << api << " screen effects verified\n";
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
