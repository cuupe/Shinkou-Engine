#include "shinkou/anime/AnimePipeline.h"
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

    PbrMaterialDesc material;
    material.doubleSided = true;
    material.alphaTest = mask;
    material.emissiveFactor = {0, 1, 0};
    material.baseColorFactor = {1, 0, 0, 1};
    const auto standard = pipeline.create_material(renderer, material);
    const auto face = create_material(renderer, pipeline, material, SurfaceShading::Face);
    const auto ink = create_material(renderer, pipeline, material, SurfaceShading::Ink);
    require(standard && face && ink, pipeline.last_error());
    AnimeFaceBinding binding;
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
    for (unsigned i = 0; i < 2; ++i) {
        auto object = world.ecs().create();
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
