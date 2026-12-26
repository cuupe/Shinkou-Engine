#include "shinkou/anime/AnimePipeline.h"
#include "shinkou/render/BuiltinShaders.h"
#include "shinkou/render/GraphicsSettings.h"
#include <iostream>
#include <stdexcept>

using namespace shinkou::render;
using namespace shinkou::anime;

namespace {
void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}

template<class T> std::vector<std::uint8_t> bytes(const T &v) {
    const auto *p = reinterpret_cast<const std::uint8_t *>(&v);
    return {p, p + sizeof(v)};
}

void verify(Renderer &renderer, bool mask) {
    auto config = quality_preset(QualityPreset::Low);
    config.width = config.height = 64;
    config.renderScale = 1;
    config.exposure = false;
    config.presentationFormat = "rgba8";
    config.antiAliasing.mode = mask ? AntiAliasing::MSAA : AntiAliasing::Off;
    config.antiAliasing.samples = mask ? 4 : 1;
    StandardRenderPipeline pipeline;
    require(pipeline.initialize(renderer, config), pipeline.last_error());
    require(pipeline.anti_aliasing().samples == (mask ? 4u : 1u), "unexpected sample count");

    PbrMaterialDesc material;
    material.doubleSided = true;
    material.alphaTest = mask;
    material.emissiveFactor = {0, 1, 0};
    material.baseColorFactor = {1, 0, 0, 1};
    const auto standard = mask ? pipeline.create_material(renderer, material,
                                                          {builtin_linear_pbr_fragment, {}, true})
                               : pipeline.create_material(renderer, material);
    const auto ink = create_material(renderer, pipeline, material, SurfaceShading::Ink);
    if (mask) material.baseColorFactor.w = material.alphaCutoff; // two covered samples out of four
    const auto face = create_material(renderer, pipeline, material, SurfaceShading::Face);
    const auto linearFace = create_material(renderer, pipeline, material, SurfaceShading::Face,
                                            LightSelection::Linear);
    require(standard && face && linearFace && ink, pipeline.last_error());
    AnimeFaceBinding binding;
    AnimeFaceBinding linearBinding;
    require(linearBinding.bind(renderer, linearFace) && linearBinding.update(renderer, {{0,0,0}, .1f, {}}),
            "linear face binding failed");
    require(!binding.bind(renderer, standard) && !binding.bind(renderer, ink) &&
            binding.bind(renderer, face) && binding.update(renderer, {{0,0,0}, .1f, {}}),
            "face binding crossed material boundaries");

    // Both triangles use identical physical inputs. Only the PBR triangle
    // should show green emission. The custom fragment outputs the red base.
    const PbrMeshVertex vertices[] = {{{-.02f,-3,0},{},{0,0,-1}}, {{-.02f,3,0},{},{0,0,-1}},
                                      {{-3,0,0},{},{0,0,-1}}, {{.02f,-3,0},{},{0,0,-1}},
                                      {{.02f,3,0},{},{0,0,-1}}, {{3,0,0},{},{0,0,-1}}};
    const std::uint32_t indices[] = {0,1,2,3,4,5};
    auto vb = renderer.create_buffer({sizeof(vertices), sizeof(PbrMeshVertex), true, false, bytes(vertices)});
    auto ib = renderer.create_buffer({sizeof(indices), 4, false, true, bytes(indices)});
    const auto output = renderer.create_texture({64,64,1,1,"rgba8",true});
    shinkou::World world;
    shinkou::Entity rightObject;
    for (unsigned i = 0; i < 2; ++i) {
        auto object = world.ecs().create();
        if (i) rightObject = object;
        world.ecs().emplace<TransformComponent>(object, TransformComponent{});
        MeshRendererComponent mesh{vb, ib, i ? ink : standard, 3};
        mesh.firstIndex = i * 3;
        world.ecs().emplace<MeshRendererComponent>(object, mesh);
    }
    CameraComponent camera;
    camera.orthographic = true;
    camera.orthographicSize = 2;
    shinkou::math::Transform pose;
    pose.position = {0,0,-5};
    auto view = make_render_view(camera, pose, 1);
    RenderScene scene;
    scene.extract(world, renderer, 1, &view);
    renderer.begin_graph();
    require(pipeline.build(renderer, scene, output), pipeline.last_error());
    std::string error;
    require(renderer.execute_graph(renderer.graph(), &error), error);
    pipeline.complete_frame(true);
    renderer.wait_idle();
    TextureReadback data;
    require(renderer.read_texture({output}, data), renderer.last_error());
    const auto *left = data.data.data() + 32 * data.rowPitch + 16 * 4;
    const auto *right = left + 32 * 4;
    std::cout << "samples=" << pipeline.anti_aliasing().samples << " PBR RG=" << int(left[0])
              << "," << int(left[1]) << " custom RG=" << int(right[0]) << "," << int(right[1]) << '\n';
    require(left[1] > left[0] + 40 && right[0] > right[1] + 40, "forward programs mixed");
    // Compare the fixed-rig variant with automatic selection, including a
    // sparse set large enough to exercise tiled lookup under perspective.
    camera.orthographic = false;
    view = make_render_view(camera, pose, 1);
    const auto renderFace = [&](ResourceHandle surface, bool expectLayers = false) {
        world.ecs().get<MeshRendererComponent>(rightObject).material = surface;
        scene.extract(world, renderer, 1, &view);
        renderer.begin_graph();
        require(pipeline.build(renderer, scene, output), pipeline.last_error());
        if (expectLayers) {
            bool found = false;
            for (const auto &node : renderer.graph().resources())
                if (const auto *b = std::get_if<BufferDesc>(&node.description))
                    found |= !node.external && b->structuredBuffer && b->size == 465*sizeof(GpuLightData);
            require(found, "anime depth mask was not bound");
        }
        require(renderer.execute_graph(renderer.graph(), &error), error);
        pipeline.complete_frame(true);
        renderer.wait_idle();
        TextureReadback frame;
        require(renderer.read_texture({output}, frame), renderer.last_error());
        std::vector<std::uint8_t> result;
        for (unsigned y = 0; y < 64; ++y) {
            const auto *row = frame.data.data() + y * frame.rowPitch;
            result.insert(result.end(), row + 32 * 4, row + 64 * 4);
        }
        return result;
    };
    auto previous = renderFace(face);
    for (unsigned i = 0; i < 48; ++i) {
        auto light = world.ecs().create();
        TransformComponent transform;
        // Start in the middle of the right triangle, then fill the rest
        // of the grid. The three-light case must exercise direct lighting.
        const auto cell = (i + 28) % 48;
        transform.local.position = {float(cell % 8) * .65f - 2.25f,
                                    float(cell / 8) * .65f - 1.6f, -.4f};
        LightComponent point;
        point.type = LightType::Point;
        point.range = .95f;
        world.ecs().emplace<TransformComponent>(light, transform);
        world.ecs().emplace<LightComponent>(light, point);
        if (i != 2 && i != 47) continue;
        const auto pixels = renderFace(face);
        require(pixels == renderFace(linearFace), "linear and automatic face lighting differ");
        require(pixels != previous, "light changes did not affect the face");
        previous = pixels;
    }
    // Separate local-light layers behind the face must be skipped while
    // retaining the foreground rig, including alpha-to-coverage samples.
    for (unsigned i = 0; i < 96; ++i) {
        const auto e = world.ecs().create();
        const float z = float(10u << (i%3));
        TransformComponent transform;
        transform.local.position = {(float(i/3%8)-3.5f)*z*.12f,
                                    (float(i/24)-1.5f)*z*.2f, z-5};
        LightComponent point;
        point.type = LightType::Point;
        point.range = .25f*z;
        world.ecs().emplace<TransformComponent>(e, transform);
        world.ecs().emplace<LightComponent>(e, point);
    }
    const auto layered = renderFace(face, true);
    require(layered == previous && layered == renderFace(linearFace), "layered face lighting differs");
    view.projection.lightDepthBins = false;
    require(layered == renderFace(face), "face XY fallback differs");
    pipeline.release(renderer);
    for (auto handle : {vb, ib, output})
        renderer.destroy_resource(handle);
}
} // namespace

int main(int argc, char **argv) try {
    const std::string api = argc > 1 ? argv[1] : "vulkan";
    RenderBackendConfig config;
    config.enableValidation = true;
    Renderer renderer(api == "dx11" ? BackendApi::DirectX11 :
                      api == "dx12" ? BackendApi::DirectX12 : BackendApi::Vulkan, config);
    if (!renderer.initialize()) {
        std::cerr << renderer.last_error() << '\n';
        return 77;
    }
    verify(renderer, false);
    if (renderer.capabilities().hardware.supports_msaa(4))
        verify(renderer, true);
    const auto stats = renderer.stats();
    for (const auto &message : stats.validationDiagnostics) {
        // D3D12 reports a normal first-use pipeline library miss as a warning.
        if (api == "dx12" && message.find("warning: ID3D12PipelineLibrary::Load") == 0 &&
            message.find("does not have a pipeline stored") != std::string::npos)
            continue;
        require(false, message);
    }
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
