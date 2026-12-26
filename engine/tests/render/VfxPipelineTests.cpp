#include "../../dlss/DlssGraph.h"
#include "../../src/render/NativeDrawBatch.h"
#include "shinkou/render/GraphicsSettings.h"
#include "shinkou/render/LightingPipeline.h"
#include "shinkou/render/Particles3D.h"
#include "shinkou/render/StandardRenderPipeline.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::render;
void check(bool test, const std::string &why) {
    if (!test)
        throw std::runtime_error(why);
}

template <class T> std::vector<std::uint8_t> bytes(const T &a) {
    const auto *p = reinterpret_cast<const std::uint8_t *>(&a);
    return {p, p + sizeof(a)};
}

void validation() {
    PbrLightingParameters p;
    p.clearCoat = .7f;
    auto layer = make_pbr_material(p);
    check(layer.clearCoat == .7f && validate_pbr_material(layer).valid(), "coat conversion");
    layer.anisotropy = NAN;
    check(!validate_pbr_material(layer).valid(), "invalid anisotropy");
    layer.anisotropy = 0;
    layer.transmission = .3f;
    check(!validate_pbr_material(layer).valid(), "opaque transmission");
    layer.blend = SurfaceBlend::Alpha;
    check(validate_pbr_material(layer).valid(), "valid glass rejected");
    layer.instanced = true;
    check(!validate_pbr_material(layer).valid(), "conflicting auxiliary slot");
    FilmSettings film;
    film.samples = 0;
    check(!film.valid(), "zero DOF taps");
    film.samples = 8;
    film.gradingStrength = .5f;
    check(!film.valid(), "missing LUT");
    GraphicsSettings settings;
    std::string error;
    check(parse_graphics_settings(R"({"shadowTiles":19,"dofFocusDistance":3,"dofHalfRange":0.5,
             "dofRadius":7,"dofAperture":2,"dofSamples":16,"vignette":0.3,"chromaticAberration":3})",
                                  settings, error),
          error);
    const auto &profile = settings.pipeline.film;
    check(settings.pipeline.shadows.maxTiles == 19 && profile.samples == 16 &&
              profile.maxBlurPixels == 7 && profile.focusDistance == 3 && profile.aperture == 2 &&
              profile.chromaticAberrationPixels == 3 && profile.vignette == .3f,
          "film profile");
    for (auto invalid : {R"({"dofSamples":0})", R"({"shadowTiles":25})", R"({"vignette":2})"})
        check(!parse_graphics_settings(invalid, settings, error) && profile.samples == 16,
              "invalid settings should leave the profile intact");
    RenderGraph graph;
    try {
        add_dlss_effect(graph, {}, ngx::GenerationFrame{});
        check(false, "missing DLSS inputs accepted");
    } catch (const std::invalid_argument &) {
    }
    TextureDesc image;
    image.width = image.height = 64;
    ngx::GenerationFrame generation;
    auto &f = generation.inputs;
    f.width = f.height = f.outputWidth = f.outputHeight = 64;
    DlssGraphImages images;
    images.color = graph.create_texture(image);
    images.depth = graph.create_texture(image);
    images.motion = graph.create_texture(image);
    images.output = images.color;
    try {
        add_dlss_effect(graph, images, generation);
        check(false, "aliased output accepted");
    } catch (const std::invalid_argument &) {
    }
    image.storage = true;
    images.output = graph.create_texture(image);
    add_dlss_effect(graph, images, generation);
    try {
        add_dlss_effect(graph, images, generation);
        check(false, "duplicate NGX history accepted");
    } catch (const std::invalid_argument &) {
    }
    check(graph.passes().size() == 1, "invalid effect mutated the graph");
}

void shadows(Renderer &renderer) {
    World world;
    for (unsigned i = 0; i < 4; ++i) {
        auto e = world.ecs().create();
        LightComponent l;
        l.castsShadow = true;
        l.type = LightType::Point;
        world.ecs().emplace<TransformComponent>(e, TransformComponent{});
        world.ecs().emplace<LightComponent>(e, l);
    }
    RenderScene scene;
    auto view = make_render_view({}, {}, 1);
    ShadowSettings settings;
    settings.atlasSize = 128;
    RasterExtraction raster{settings, 64, 64};
    scene.extract_raster(world, renderer, raster, &view);
    TextureDesc z{128, 128, 1, 1, "d24s8"};
    auto atlas = renderer.create_depth_stencil(z);
    PbrMaterialLibrary materials;
    check(materials.initialize(renderer), materials.last_error());
    for (unsigned budget : {5u, 8u, 13u, 24u}) {
        settings.maxTiles = budget;
        RenderGraph graph;
        ForwardRenderer forward;
        forward.build_shadows(renderer, scene, settings, materials.shadow_pipeline(), atlas, z,
                              &graph, &materials);
        const auto &tiles = forward.shadow_cascades();
        check(tiles.size() == budget / 6 * 6, "point shadow allocated a partial cube");
        for (unsigned i = 0; i < tiles.size(); ++i) {
            const auto &t = tiles[i];
            check(t.cubeFace == i % 6 && t.atlasLight == i / 6 && t.atlasSize > 0 &&
                      t.atlasX + t.atlasSize <= 128 && t.atlasY + t.atlasSize <= 128,
                  "shadow atlas placement");
            math::Vec3 axes[] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                 {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
            auto clip = math::TransformPoint(t.viewProjection, axes[t.cubeFace]);
            check(std::abs(clip.x) < 1e-4 && std::abs(clip.y) < 1e-4 && clip.z >= 0 && clip.z <= 1,
                  "cube orientation");
            for (unsigned j = 0; j < i; ++j)
                check(tiles[j].atlasX != t.atlasX || tiles[j].atlasY != t.atlasY, "shadow overlap");
        }
        forward.release(renderer);
    }
    materials.release(renderer);
    renderer.destroy_resource(atlas);
}

void layers(Renderer &r) {
    StandardRenderPipeline p;
    StandardRenderPipelineDesc settings;
    settings.width = settings.height = 64;
    settings.presentationFormat = "rgba8";
    settings.ssao = settings.ssr = settings.taa = settings.bloom = settings.exposure = false;
    settings.temporalJitter = settings.motionVectors = false;
    settings.shadows.atlasSize = 512;
    check(p.initialize(r, settings), p.last_error());
    TextureDesc out;
    out.width = out.height = 64;
    out.renderTarget = true;
    auto target = r.create_texture(out);
    const PbrMeshVertex vertices[]{{{-.8f, -.8f, 0}, {0, 1}, {0, 0, -1}},
                                   {{-.8f, .8f, 0}, {0, 0}, {0, 0, -1}},
                                   {{.8f, .8f, 0}, {1, 0}, {0, 0, -1}},
                                   {{.8f, -.8f, 0}, {1, 1}, {0, 0, -1}}};
    const std::uint32_t indices[]{0, 1, 2, 0, 2, 3};
    auto vb =
        r.create_buffer({sizeof(vertices), sizeof(PbrMeshVertex), true, false, bytes(vertices)});
    auto ib = r.create_buffer({sizeof(indices), 4, false, true, bytes(indices)});
    World world;
    auto &ecs = world.ecs();
    auto camera = ecs.create();
    TransformComponent pose;
    pose.local.position.z = -5;
    ecs.emplace<TransformComponent>(camera, pose);
    CameraComponent projection;
    projection.orthographic = true;
    projection.orthographicSize = 2;
    ecs.emplace<CameraComponent>(camera, projection);
    auto create = [&](PbrMaterialDesc m) {
        m.doubleSided = true;
        auto h = p.create_material(r, m);
        check(bool(h), p.last_error() + " " + r.last_error());
        return h;
    };
    auto object = [&](ResourceHandle material, float z) {
        auto e = ecs.create();
        pose.local.position.z = z;
        ecs.emplace<TransformComponent>(e, pose);
        ecs.emplace<MeshRendererComponent>(e, MeshRendererComponent{vb, ib, material, 6});
        return e;
    };
    PbrMaterialDesc glass;
    glass.baseColorFactor = {0, 0, 0, .5f};
    glass.emissiveFactor = {1, 0, 0};
    glass.blend = SurfaceBlend::Alpha;
    auto red = create(glass);
    glass.emissiveFactor = {0, 1, 0};
    auto green = create(glass);
    auto nearObj = object(red, 0), farObj = object(green, 1);
    auto draw = [&]() {
        r.begin_graph();
        check(p.build_world(r, world, target), p.last_error());
        std::string error;
        bool done = r.execute_graph(r.graph(), &error);
        p.complete_frame(done);
        check(done, error + " " + r.last_error());
        TextureReadback data;
        TextureReadbackRequest req{target};
        req.x = req.y = 32;
        req.width = req.height = 1;
        check(r.read_texture(req, data), r.last_error());
        return data.data;
    };
    auto a = draw();
    check(a.size() >= 4 && a[0] > a[1] && a[1] > 15, "alpha depth order");
    ecs.get<TransformComponent>(nearObj).local.position.z = 2;
    auto b = draw();
    check(b[1] > b[0] && b[0] > 15, "transparent sort did not update");
    glass.blend = SurfaceBlend::Additive;
    ecs.get<MeshRendererComponent>(farObj).material = create(glass);
    glass.emissiveFactor = {1, 0, 0};
    ecs.get<MeshRendererComponent>(nearObj).material = create(glass);
    auto sum = draw();
    check(sum[0] > b[0] && sum[1] >= b[1] && std::abs(int(sum[0]) - int(sum[1])) < 3,
          "additive transparent layers attenuated the destination");
    glass.emissiveFactor = {0, 1, 0};
    glass.blend = SurfaceBlend::WeightedOIT;
    auto greenOit = create(glass);
    glass.emissiveFactor = {1, 0, 0};
    auto redOit = create(glass);
    ecs.get<MeshRendererComponent>(nearObj).material = redOit;
    ecs.get<MeshRendererComponent>(farObj).material = greenOit;
    a = draw();
    std::swap(ecs.get<MeshRendererComponent>(nearObj).material,
              ecs.get<MeshRendererComponent>(farObj).material);
    b = draw();
    check(a == b && a[0] > 30 && std::abs(int(a[0]) - int(a[1])) < 3, "OIT composite");
    TextureDesc lut;
    lut.width = 4;
    lut.height = 2;
    lut.initialData.resize(32, 0);
    for (int i = 0; i < 8; ++i)
        lut.initialData[4 * i + 2] = 255;
    auto blue = r.create_texture(lut);
    FilmSettings film;
    film.gradingLut = blue;
    film.gradingStrength = 1;
    film.maxBlurPixels = 4;
    film.chromaticAberrationPixels = 2;
    film.vignette = .75f;
    check(p.set_film(film), p.last_error());
    auto graded = draw();
    check(graded[2] > 100 && graded[0] < 8 && graded[1] < 8, "film blue LUT");
    check(p.set_film({}), p.last_error());
    PbrMaterialDesc surface;
    surface.clearCoat = .8f;
    surface.anisotropy = -.75f;
    surface.subsurface = .3f;
    surface.lightmap = blue;
    surface.ibl.irradianceTexture = surface.ibl.prefilteredEnvironment = surface.ibl.brdfLut = blue;
    surface.reflectionProbes = {{{0, 0, 1}, {3, 3, 3}}, {{0, 0, 3}, {4, 4, 4}}};
    ecs.get<MeshRendererComponent>(nearObj).material = create(surface);
    glass.blend = SurfaceBlend::Alpha;
    glass.transmission = 1;
    glass.baseColorFactor = {1, 1, 1, .8f};
    glass.emissiveFactor = {};
    ecs.get<MeshRendererComponent>(farObj).material = create(glass);
    for (int i = 0; i < 2; ++i) {
        auto e = ecs.create();
        LightComponent light;
        light.castsShadow = true;
        light.type = LightType::Point;
        pose.local.position = {float(i) + 30, 0, -1};
        ecs.emplace<TransformComponent>(e, pose);
        ecs.emplace<LightComponent>(e, light);
    }
    auto refracted = draw();
    check(refracted[2] > refracted[0], "refraction and baked lighting");
    {
        auto &back = ecs.get<MeshRendererComponent>(nearObj);
        auto &front = ecs.get<MeshRendererComponent>(farObj);
        const auto oldBack = back.material, oldFront = front.material;
        // A white environment with a unity scale and zero bias BRDF LUT.
        // The red lobe redistributes energy from the white base and coat.
        TextureDesc texel;
        texel.initialData = {255,255,255,255};
        const auto white = r.create_texture(texel);
        texel.initialData = {255,0,0,255};
        const auto brdf = r.create_texture(texel);
        check(white && brdf, "white environment textures");
        PbrMaterialDesc cloth;
        cloth.ibl = {white, white, brdf, .3f};
        front.visible = false;
        back.material = create(cloth);
        const auto plain = draw();
        cloth.sheen = cloth.sheenRoughness = cloth.clearCoat = 1;
        cloth.sheenColor = {1,0,0};
        back.material = create(cloth);
        const auto fabric = draw();
        check(std::abs(int(plain[0])-int(fabric[0])) <= 2 && fabric[0] > fabric[1]+4 &&
              std::abs(int(fabric[1])-int(fabric[2])) <= 2, "white environment layer energy");

        PbrMaterialDesc lamp;
        lamp.baseColorFactor = {0,0,0,1};
        lamp.emissiveFactor = {1,1,1};
        back.material = create(lamp);
        front.visible = true;
        PbrMaterialDesc slab;
        slab.transmission = 1;
        slab.blend = SurfaceBlend::Alpha;
        slab.thickness = 0;
        slab.absorption = {10,1,0};
        front.material = create(slab);
        const auto thin = draw();
        slab.thickness = 1;
        front.material = create(slab);
        const auto thick = draw();
        check(thin[0] > thick[0]+60 && thick[2] > thick[1]+8 && thick[1] > thick[0]+20 &&
              std::abs(int(thin[2])-int(thick[2])) <= 2, "sheet absorption or thickness");

        // A steep sheet sends the center sample past one edge. With no
        // environment it should see the white background, then the blue probe.
        auto &frontPose = ecs.get<TransformComponent>(farObj).local;
        const auto original = frontPose.rotation;
        frontPose.rotation = math::FromAxisAngle({0,1,0}, .95f);
        ecs.get<CameraComponent>(camera).orthographicSize = 1;
        slab.absorption = {};
        slab.indexOfRefraction = 3;
        front.material = create(slab);
        const auto uncovered = draw();
        slab.ibl = {blue, blue, brdf};
        front.material = create(slab);
        const auto environment = draw();
        check(uncovered[0] > 80 && environment[2] > environment[0]+80,
              "offscreen transmission fallback");
        frontPose.rotation = original;
        ecs.get<CameraComponent>(camera).orthographicSize = projection.orthographicSize;
        back.material = oldBack;
        front.material = oldFront;
    }
    for (auto simulation : {ParticleSimulation3D::Cpu, ParticleSimulation3D::Compute}) {
        if (simulation == ParticleSimulation3D::Compute && !r.capabilities().supportsCompute)
            continue;
        ParticleSystem3D fx;
        ParticleEmitter3D config;
        config.simulation = simulation;
        config.rate = 0;
        config.velocity = {};
        config.collideDepth = simulation == ParticleSimulation3D::Compute;
        config.curve = {{0, .75f, 2, {1, 0, 0, 1}}, {1, .75f, 2, {1, 0, 0, 1}}};
        check(fx.initialize(r, config), fx.last_error());
        check(!p.set_particles({&fx, &fx}) && p.set_particles({&fx}), "particle registration");
        check(fx.emit(1), fx.last_error());
        r.begin_graph();
        check(p.build_world(r, world, target), p.last_error());
        p.complete_frame(false);
        check(fx.alive() == 0, "discarded frame advanced the particle emitter");
        auto spark = draw();
        check(fx.alive() == 1 && spark[0] > refracted[0] + 25,
              "particle retry failed to light the HDR scene");
        check(p.set_particles({}), p.last_error());
        fx.release(r);
    }

    // Two out-of-range points still occupy slots 0..11. The third light
    // illuminates the center from the side, well outside the camera frustum.
    LightComponent source;
    source.castsShadow = true;
    source.type = LightType::Point;
    source.intensity = 40;
    auto third = ecs.create();
    pose.local.position = {2, 0, -2};
    ecs.emplace<TransformComponent>(third, pose);
    ecs.emplace<LightComponent>(third, source);
    PbrMaterialDesc matte;
    matte.castsShadow = true;
    auto white = create(matte);
    ecs.get<MeshRendererComponent>(nearObj).material = white;
    ecs.get<MeshRendererComponent>(farObj).visible = false;
    pose.local.position = {1, 0, 0};
    auto blocker = object(white, 0);
    ecs.get<TransformComponent>(blocker).local.scale = {.6f, .6f, 1};
    auto dark = draw();
    ecs.get<MeshRendererComponent>(blocker).visible = false;
    auto lit = draw();
    std::cout << "point shadow pixel " << int(dark.at(0)) << " -> " << int(lit.at(0)) << '\n';
    check(lit[0] > dark[0] + 25, "point shadow beyond first eight tiles");
    // The U axis of this quad runs along X. A side light should produce a
    // different lobe when the tangent and bitangent roughness are swapped.
    PbrMaterialDesc silk;
    silk.metallic = 1;
    silk.roughness = .4f;
    silk.anisotropy = .85f;
    ecs.get<MeshRendererComponent>(nearObj).material = create(silk);
    auto along = draw();
    silk.anisotropy = -.85f;
    ecs.get<MeshRendererComponent>(nearObj).material = create(silk);
    auto across = draw();
    check(std::abs(int(along[0]) - int(across[0])) > 20, "anisotropic highlight did not rotate");
    PbrMaterialDesc velvet;
    velvet.baseColorFactor = {0,0,0,1};
    velvet.sheen = velvet.sheenRoughness = 1;
    velvet.sheenColor = {1,0,0};
    ecs.get<MeshRendererComponent>(nearObj).material = create(velvet);
    const auto direct = draw();
    check(direct[0] > direct[1]+25, "direct fabric response");
    pose.local.position = {};
    if (r.capabilities().api == BackendApi::DirectX12) {
        // Exercise real bundles, including fence-protected reuse on the fourth frame.
        PbrMaterialDesc opaque;
        opaque.emissiveFactor = {0, 0, 1};
        opaque.castsShadow = false;
        auto material = create(opaque);
        for (unsigned i = 0; i < 520; ++i)
            object(material, -.5f - .0001f * i);
        std::uint64_t lists{};
        for (unsigned frame = 0; frame < 5; ++frame) {
            r.begin_graph();
            check(p.build_world(r, world, target), p.last_error());
            r.graph().add_pass("native_counter", std::vector<ResourceAccess>{},
                               [&](IRenderBackend &backend, const auto &) {
                                   if (auto *native =
                                           dynamic_cast<render_detail::NativeDrawBatch *>(&backend))
                                       lists = native->native_lists();
                               });
            std::string error;
            const bool done = r.execute_graph(r.graph(), &error);
            p.complete_frame(done);
            check(done, error + " " + r.last_error());
        }
        TextureReadback data;
        TextureReadbackRequest req{target};
        req.x = req.y = 32;
        req.width = req.height = 1;
        check(r.read_texture(req, data) && data.data.at(2) > 100, "DX12 bundle pixels");
        check(lists >= 10, "DX12 bundles not submitted");
        std::cout << "submitted " << lists << " native bundles\n";
    }
    p.release(r);
    for (auto h : {vb, ib, target, blue})
        r.destroy_resource(h);
}
} // namespace

int main(int argc, char **argv) {
    try {
        validation();
        const std::string api = argc > 1 ? argv[1] : "dx11";
        RenderBackendConfig config{nullptr, 64, 64, false, true};
        config.framesInFlight = 3;
        Renderer r(api == "dx12"     ? BackendApi::DirectX12
                   : api == "vulkan" ? BackendApi::Vulkan
                                     : BackendApi::DirectX11,
                   config);
        if (!r.initialize() || !r.capabilities().deviceReady) {
            std::cerr << r.last_error() << '\n';
            return 77;
        }
        if (api != "dx11")
            check(r.capabilities().framesInFlight == 3, "requested triple buffering");
        check(!DlssGraphBackend::features(r), "NGX disabled by configuration");
        shadows(r);
        layers(r);
        std::cout << api << " VFX pipeline passed\n";
    } catch (const std::exception &e) {
        std::cerr << "VFX pipeline: " << e.what() << '\n';
        return 1;
    }
}
