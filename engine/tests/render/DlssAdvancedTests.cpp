#include "../../dlss/DlssGraph.h"
#include "shinkou/render/RenderScene.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::render;
using namespace shinkou::ngx;

// A static HDR plane isolates inference and readback from swapchain pacing.
int run(Feature feature) {
    constexpr unsigned width = 1280, height = 720;
    RenderBackendConfig config{nullptr, width, height, false, false};
    config.adapter.vendor = GpuVendor::Nvidia;
    config.enableDlss = true;
    Renderer r(BackendApi::DirectX12, config);
    if (!r.initialize() || !r.capabilities().deviceReady) {
        std::cerr << r.last_error() << '\n';
        return 77;
    }
    const unsigned mask = DlssGraphBackend::features(r);
    std::cout << "NGX features " << mask << ", requested " << unsigned(feature) << std::endl;
    if (!(mask & unsigned(feature)))
        return 77;
    const bool generation = feature == Feature::Generation;
    unsigned w = width, h = height;
    if (!generation && !DlssGraphBackend::input_size(r, 1, width, height, w, h))
        throw std::runtime_error("NGX reconstruction input query failed");
    std::cout << "input " << w << 'x' << h << std::endl;
    std::vector<ResourceHandle> textures;
    auto texture = [&](TextureDesc d) {
        auto result = r.create_texture(d);
        if (!result)
            throw std::runtime_error("texture " + d.format + ": " + r.last_error());
        textures.push_back(result);
        return result;
    };
    auto solid = [&](const char *format, const auto &pixel) {
        TextureDesc d{w, h, 1, 1, format};
        d.initialData.resize(std::size_t(w) * h * sizeof(pixel));
        for (std::size_t i = 0; i < d.initialData.size(); i += sizeof(pixel))
            std::memcpy(d.initialData.data() + i, &pixel, sizeof(pixel));
        return texture(std::move(d));
    };
    using Half4 = std::array<std::uint16_t, 4>;
    DlssGraphImages images;
    images.color = solid("rgba16f", Half4{0x3c00, 0x3400, 0x3000, 0x3c00});
    images.depth = solid("r32f", .95f);
    images.motion = solid("rg16f", std::uint32_t{});
    TextureDesc output{width, height, 1, 1, "rgba16f"};
    output.storage = true;
    images.output = texture(output);
    if (!generation) {
        images.diffuseAlbedo = solid("rgba16f", Half4{0x3800, 0x3800, 0x3800, 0x3c00});
        images.specularAlbedo = solid("rgba16f", Half4{0x2900, 0x2900, 0x2900, 0x3c00});
        images.normals = solid("rgba16f", Half4{0, 0, 0xbc00, 0x3800});
        images.specularHitDistance = solid("r32f", 1.f);
    }
    CameraComponent camera;
    float aspect = float(width) / height;
    const auto projection = make_render_view(camera, {}, aspect).projectionMatrix;
    math::Mat4 inverse;
    if (!math::Inverse(projection, inverse))
        throw std::runtime_error("bad projection");
    auto copy = [](float *out, const math::Mat4 &matrix) { std::copy_n(matrix.m, 16, out); };
    for (unsigned frame = 0; frame < 4; ++frame) {
        r.begin_graph();
        auto &graph = r.graph();
        for (auto t : textures)
            graph.import_resource(t, *r.resource_description(t));
        D3D12Inputs inputs;
        inputs.width = w;
        inputs.height = h;
        inputs.outputWidth = width;
        inputs.outputHeight = height;
        inputs.flags = Hdr | CameraMotion | (frame == 0 ? unsigned(ResetHistory) : 0u);
        if (generation) {
            GenerationFrame p;
            p.inputs = inputs;
            copy(p.viewToClip, projection);
            copy(p.clipToView, inverse);
            copy(p.clipToPreviousClip, math::Mat4::Identity());
            copy(p.previousClipToClip, math::Mat4::Identity());
            p.right[0] = p.up[1] = p.forward[2] = 1;
            p.invalidMotion = -65504.f;
            p.nearPlane = camera.nearPlane;
            p.farPlane = camera.farPlane;
            p.verticalFov = camera.verticalFieldOfView;
            p.aspect = aspect;
            add_dlss_effect(graph, images, p);
        } else {
            ReconstructionFrame p;
            p.inputs = inputs;
            copy(p.viewToClip, projection);
            copy(p.worldToView, math::Mat4::Identity());
            p.milliseconds = 16.67f;
            add_dlss_effect(graph, images, p);
        }
        std::string error;
        if (!r.execute_graph(graph, &error))
            throw std::runtime_error(error + " " + r.last_error());
    }
    TextureReadbackRequest request{images.output};
    request.x = width / 2;
    request.y = height / 2;
    request.width = request.height = 1;
    TextureReadback data;
    Half4 pixel{};
    if (!r.read_texture(request, data) || data.data.size() < sizeof(pixel))
        throw std::runtime_error("output readback: " + r.last_error());
    std::memcpy(&pixel, data.data.data(), sizeof(pixel));
    std::cout << "center RGB16F " << std::hex << pixel[0] << ' ' << pixel[1] << ' ' << pixel[2]
              << std::dec << std::endl;
    if (!(pixel[0] > 0x3000 && pixel[0] < 0x4400 && pixel[0] > pixel[1] && pixel[1] > pixel[2] &&
          pixel[2] > 0))
        throw std::runtime_error("output did not preserve the HDR test plane");
    r.wait_idle();
    if (!DlssGraphBackend::release(r, feature))
        throw std::runtime_error("feature still in flight");
    for (auto t : textures)
        r.destroy_resource(t);
    return 0;
}
} // namespace

int main(int argc, char **argv) try {
    if (argc != 2)
        return 1;
    const std::string effect = argv[1];
    if (effect == "generation")
        return run(shinkou::ngx::Feature::Generation);
    if (effect == "reconstruction")
        return run(shinkou::ngx::Feature::Reconstruction);
    return 1;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
