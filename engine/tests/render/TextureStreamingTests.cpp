#include "shinkou/render/TextureStreaming.h"
#include "../../src/render/TextureTransfer.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/jobs/JobSystem.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::render;
using Bytes = std::vector<std::uint8_t>;
using Format = TextureFormat;

void check(bool ok, const std::string &reason) {
    if (!ok) throw std::runtime_error(reason);
}

template<class Fn> void rejects(Fn fn, const char *reason) {
    try { fn(); } catch (const std::runtime_error &) { return; }
    throw std::runtime_error(reason);
}

struct TestFile {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("shinkou-bc-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    void write(const Bytes &bytes) {
        std::ofstream out(path, std::ios::binary);
        check(bool(out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size())), "test file write");
    }
    ~TestFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

void put(Bytes &v, unsigned pos, unsigned n) {
    for (unsigned i = 0; i < 4; ++i) v[pos + i] = std::uint8_t(n >> (8 * i));
}

Bytes dds(unsigned dxgi = 0, unsigned layers = 1, unsigned block = 8) {
    Bytes b(dxgi ? 148 : 128);
    put(b, 0, 0x20534444);
    put(b, 4, 124);
    put(b, 8, 0xa1007);
    put(b, 12, 16);
    put(b, 16, 16);
    put(b, 20, block * 16);
    put(b, 28, 5);
    put(b, 76, 32);
    put(b, 80, 4);
    put(b, 84, dxgi ? 0x30315844 : 0x31545844);
    put(b, 108, 0x401008);
    if (dxgi) {
        put(b, 128, dxgi);
        put(b, 132, 3);
        put(b, 140, layers);
    }
    for (unsigned layer = 0; layer < layers; ++layer)
        for (unsigned i = 0; i < 5; ++i)
            b.resize(b.size() + block * std::max(1u, 16u >> (2 * i)), std::uint8_t(10 * layer + i));
    return b;
}

Bytes ktx() {
    Bytes b{0xab, 'K','T','X',' ','2','0',0xbb,13,10,26,10};
    b.resize(256);
    put(b, 12, 146); // VK_FORMAT_BC7_SRGB_BLOCK
    put(b, 16, 1);
    put(b, 20, 16);
    put(b, 24, 16);
    put(b, 32, 2);
    put(b, 36, 1);
    put(b, 40, 5);
    put(b, 48, 200);
    put(b, 52, 44);
    put(b, 200, 44);
    put(b, 208, 2 | 40u << 16);
    put(b, 212, 134 | 1u << 8 | 2u << 16);
    put(b, 216, 0x0303);
    put(b, 220, 16);
    put(b, 228, 127u << 16);
    put(b, 240, 0xffffffffu);
    for (int i = 4; i >= 0; --i) {
        const auto bytes = 16 * std::max(1u, 16u >> (2 * i));
        put(b, 80 + i * 24, unsigned(b.size()));
        put(b, 88 + i * 24, bytes * 2);
        put(b, 96 + i * 24, bytes * 2);
        for (unsigned layer = 0; layer < 2; ++layer)
            b.resize(b.size() + bytes, std::uint8_t(10 * layer + i));
    }
    return b;
}

void containers(TestFile &file) {
    file.write(dds());
    TextureMipSource legacy(file.path);
    check(legacy.metadata().formatKind == Format::BC1RGBAUnorm && legacy.bytes() == 184 &&
          legacy.bytes(2) == 24 && legacy.bytes(1, 2) == 32, "DDS block layout");
    check(legacy.read(1, 2).initialSubresources.front().data == Bytes(32, 1), "DDS mip range");
    rejects([&] { legacy.read(0, 5, 183); }, "read exceeded byte budget");
    rejects([&] { legacy.read(5); }, "invalid range accepted");
    for (auto data : {dds(99, 2, 16), ktx()}) {
        file.write(data);
        TextureMipSource fileIndex(file.path);
        auto image = fileIndex.read(1);
        check(image.formatKind == Format::BC7RGBASrgb && image.colorSpace == "srgb" &&
              image.width == 8 && image.mipLevels == 4 && image.layers == 2 &&
              image.dimension == TextureDimension::Texture2DArray &&
              image.initialSubresources.size() == 8, "BC7 array metadata");
        for (const auto &s : image.initialSubresources)
            check(s.data == Bytes(s.mipLevel ? 16 : 64, std::uint8_t(10 * s.layer + s.mipLevel + 1)),
                  "array slices or mip order changed");
        auto &levels = image.initialSubresources;
        for (std::size_t i = 0; i < levels.size(); ++i) {
            const auto upload = render_detail::initial_upload({}, levels, i);
            check(upload.beginTransfer == (i == 0) && upload.endTransfer == (i + 1 == levels.size()),
                  "extra transitions inside a distinct mip chain");
        }
        levels[2].mipLevel = levels[1].mipLevel;
        check(render_detail::initial_upload({}, levels, 1).endTransfer &&
              render_detail::initial_upload({}, levels, 2).beginTransfer,
              "overlapping writes must use separate transfers");
        data.pop_back();
        file.write(data);
        rejects([&] { TextureMipSource bad(file.path); }, "truncated image accepted");
    }
    for (unsigned field : {44u, 80u, 84u, 88u, 96u}) {
        auto data = ktx();
        put(data, field, 1);
        file.write(data);
        rejects([&] { TextureMipSource bad(file.path); }, "bad KTX2 index or compression accepted");
    }
    auto overlapping = ktx();
    put(overlapping, 80, 256);
    file.write(overlapping);
    rejects([&] { TextureMipSource bad(file.path); }, "overlapping KTX2 levels accepted");
    auto broken = dds();
    put(broken, 28, 32);
    file.write(broken);
    rejects([&] { TextureMipSource bad(file.path); }, "impossible DDS level count accepted");
}

const TextureDesc &texture(Renderer &renderer, ResourceHandle h) {
    const auto *resource = renderer.resource_description(h);
    check(resource && std::holds_alternative<TextureDesc>(*resource), "streamed handle lost");
    return std::get<TextureDesc>(*resource);
}

void formats(Renderer &renderer, TestFile &file) {
    file.write(ktx());
    const auto ktxArray = renderer.create_texture(TextureMipSource(file.path).read(1));
    check(bool(ktxArray), renderer.last_error());
    renderer.destroy_resource(ktxArray);
    struct Code { unsigned dxgi; Format format; unsigned block; };
    const Code codes[] = {
        {71, Format::BC1RGBAUnorm, 8}, {72, Format::BC1RGBASrgb, 8},
        {74, Format::BC2RGBAUnorm, 16}, {75, Format::BC2RGBASrgb, 16},
        {77, Format::BC3RGBAUnorm, 16}, {78, Format::BC3RGBASrgb, 16},
        {80, Format::BC4RUnorm, 8}, {81, Format::BC4RSnorm, 8},
        {83, Format::BC5RGUnorm, 16}, {84, Format::BC5RGSnorm, 16},
        {95, Format::BC6HUFloat, 16}, {96, Format::BC6HSFloat, 16},
        {98, Format::BC7RGBAUnorm, 16}, {99, Format::BC7RGBASrgb, 16}
    };
    for (auto c : codes) {
        file.write(dds(c.dxgi, 2, c.block));
        auto image = TextureMipSource(file.path).read();
        std::size_t bytes = 0;
        check(texture_format_from_name(texture_format_name(c.format)) == c.format &&
              texture_format_block_bytes(c.format) == c.block && image.formatKind == c.format &&
              texture_storage_bytes(image, bytes) && bytes == 46 * c.block, "BC format mapping");
        const auto h = renderer.create_texture(image);
        check(bool(h), renderer.last_error());
        check(!renderer.generate_mips(h), "runtime BC mip generation accepted");
        TextureUpdate update{h, 0, 1, 4, 8, 2 * c.block, Bytes(4 * c.block, 42), 4, 4};
        check(renderer.update_texture(update), "padded BC block rows");
        const auto &base = texture(renderer, h).initialSubresources[5].data;
        check(base[5*c.block] == 42 && base[9*c.block] == 42 && base[6*c.block] == 10,
              "retained BC rows lost untouched blocks");
        update.x = 2;
        check(!renderer.update_texture(update), "misaligned BC x accepted");
        update.x = 0;
        update.width = 3;
        check(!renderer.update_texture(update), "partial interior block accepted");
        update = {h, 4, 1, 1, 1, 0, Bytes(c.block, 42)};
        check(renderer.update_texture(update), "last mip upload");
        update.data.pop_back();
        check(!renderer.update_texture(update), "short final block accepted");
        renderer.destroy_resource(h);
        image.initialSubresources.back().data.pop_back();
        check(!renderer.create_texture(image), "truncated initial block accepted");
    }
}

void streaming(Renderer &renderer, TestFile &file) {
    file.write(dds());
    jobs::JobSystem workers(2);
    TextureStreamBudget budget;
    budget.residentBytes = 184 + 24; // One full texture and one resident tail.
    budget.uploadBytesPerFrame = 184;
    budget.maxPublishes = 1;
    budget.holdFrames = 0;
    budget.retryFrames = 0;
    TextureStreamer stream(renderer, workers, budget);
    const auto a = stream.add(file.path, 5), b = stream.add(file.path, 5);
    check(texture(renderer, a).width == 4 && stream.stats().residentBytes == 48 &&
          stream.stats().bytesRead == 48, "initial coarse mip tail");
    const auto tick = [&](float da, float db) {
        check(stream.request(a, da) && stream.request(b, db), "invalid request");
        stream.update();
        stream.wait();
        check(stream.stats().residentBytes <= budget.residentBytes &&
              stream.stats().uploadedThisFrame <= budget.uploadBytesPerFrame,
              "streaming budget exceeded");
    };
    check(!stream.request(a, -1), "negative distance accepted");
    check(stream.request(a, 0), "nearest instance");
    tick(150, 3);
    check(stream.stats().inFlight == 1 && stream.stats().pendingBytes == 160 &&
          texture(renderer, a).width == 4, "read published early or ignored nearest instance");
    tick(0, 3);
    check(texture(renderer, a).width == 16 && texture(renderer, b).width == 4 &&
          stream.stats().residentBytes == 208 && stream.stats().bytesRead == 208,
          "promotion re-read tail, lost stable handle or ignored pressure");
    tick(15, 0);
    tick(15, 0);
    check(texture(renderer, b).width == 16 && texture(renderer, a).width == 4,
          "priority switch did not release lower-priority mips");
    tick(12, 100);
    tick(12, 100);
    check(texture(renderer, a).width == 8 && texture(renderer, b).width == 4,
          "distance selection did not choose an intermediate mip");
    tick(0, 100);
    tick(12, 100);
    check(stream.stats().discarded == 1 && texture(renderer, a).width == 8,
          "obsolete upload replaced current mip chain");
    file.write({});
    tick(0, 100);
    tick(0, 100);
    check(stream.stats().failures == 1 && texture(renderer, a).width == 8,
          "failed file read damaged resident image");
    file.write(dds());
    tick(0, 100);
    tick(0, 100);
    check(texture(renderer, a).width == 16 &&
          texture(renderer, a).initialSubresources.size() == 5, "retry failed");
    for (auto &s : texture(renderer, a).initialSubresources)
        check(s.data.front() == s.mipLevel, "replacement changed mip contents");
    check(stream.untrack(a) && stream.untrack(b) && !stream.stats().residentBytes,
          "untrack leaked accounting");
    renderer.destroy_resource(a);
    renderer.destroy_resource(b);

    budget.holdFrames = 2;
    budget.uploadBytesPerFrame = 56; // Exactly the 8x8 chain, including its tail.
    TextureStreamer limited(renderer, workers, budget);
    const auto h = limited.add(file.path, 1);
    for (int i = 0; i < 2; ++i) {
        limited.request(h, 0);
        limited.update();
        limited.wait();
    }
    check(texture(renderer, h).width == 8 && limited.stats().uploadedThisFrame == 56,
          "upload budget did not select the finest affordable chain");
    for (unsigned i = 0; i < budget.holdFrames; ++i) {
        limited.update();
        check(texture(renderer, h).width == 8, "mip chain retired before hold interval");
    }
    limited.update();
    check(texture(renderer, h).width == 4 && limited.stats().bytesRead == 56,
          "idle image retained fine mips or re-read the coarse tail");
    limited.untrack(h);
    renderer.destroy_resource(h);
}

// Use one persistent material across multiple replacements. Red and green
// land in different mip tails, so a stale SRV or a wrong BC row is observable.
void sampled_pixels(Renderer &renderer, TestFile &file) {
    auto b = dds();
    for (std::size_t i = 128; i < b.size(); i += 8) {
        const auto color = i < 128 + 128 ? 0xf800u : 0x07e0u;
        std::fill_n(b.begin() + i, 8, 0);
        b[i] = std::uint8_t(color);
        b[i + 1] = std::uint8_t(color >> 8);
    }
    file.write(b);
    jobs::JobSystem jobs(1);
    TextureStreamBudget budget;
    budget.holdFrames = 0;
    TextureStreamer streamer(renderer, jobs, budget);
    const auto image = streamer.add(file.path, 4.f);
    ShaderDesc vertex;
    vertex.name = "bc_triangle";
    vertex.source = "float4 main(uint i:SV_VertexID):SV_Position { "
                    "return float4(i==1 ? 3.0 : -1.0, i==2 ? 3.0 : -1.0, 0, 1); }";
    ShaderDesc fragment;
    fragment.name = "bc_sample";
    fragment.stage = ShaderStage::Fragment;
    fragment.source = "Texture2D Blocks : register(t0); "
                      "float4 main():SV_Target { return Blocks.Load(int3(0,0,0)); }";
    const auto vs = renderer.create_shader(vertex);
    check(bool(vs), renderer.last_error());
    const auto ps = renderer.create_shader(fragment);
    check(bool(ps), renderer.last_error());
    PipelineDesc pipeline;
    pipeline.name = "bc_image";
    pipeline.vertexShader = vs.id;
    pipeline.fragmentShader = ps.id;
    pipeline.depthFormat = "none";
    pipeline.depthTest = pipeline.depthWrite = false;
    pipeline.cullMode = "none";
    const auto program = renderer.create_pipeline(pipeline);
    check(bool(program), renderer.last_error());
    const auto material = renderer.create_material({"bc_persistent", program,
                                                  {{"Blocks", image, DescriptorType::Texture, 0}}});
    check(bool(material), renderer.last_error());
    TextureDesc output;
    output.width = output.height = 8;
    output.renderTarget = true;
    std::array<ResourceHandle, 6> targets{};
    for (unsigned frame = 0; frame < targets.size(); ++frame) {
        const auto target = targets[frame] = renderer.create_texture(output);
        check(bool(target), renderer.last_error());
        const bool near = (frame & 1) != 0;
        for (int i = 0; i < 2; ++i) {
            streamer.request(image, near ? 1.f : 200.f);
            streamer.update();
            streamer.wait();
        }
        check(!streamer.stats().failures, streamer.last_error());
        renderer.begin_graph();
        auto &graph = renderer.graph();
        for (auto resource : {image, program, material, target})
            graph.import_resource(resource, *renderer.resource_description(resource));
        graph.add_pass("bc_sample", {{image, ResourceUsage::ShaderRead},
                                      {material, ResourceUsage::ShaderRead},
                                      {target, ResourceUsage::ColorAttachment}},
            [material](auto &backend, const auto &) {
                backend.bind_material(material);
                backend.draw_sprite({});
            });
        std::string error;
        check(renderer.execute_graph(graph, &error), error);
    }
    // Reading back after every draw would hide stale descriptors in flight.
    for (unsigned frame = 0; frame < targets.size(); ++frame) {
        const bool near = (frame & 1) != 0;
        TextureReadback pixels;
        check(renderer.read_texture({targets[frame]}, pixels), renderer.last_error());
        const auto center = 4 * pixels.rowPitch + 4 * 4;
        check(pixels.data[center + (near ? 0 : 1)] > 250 &&
              pixels.data[center + (near ? 1 : 0)] < 5, "stale or invalid BC1 shader sample");
    }
    streamer.untrack(image);
    for (auto target : targets) renderer.destroy_resource(target);
    for (auto h : {material, image, program, vs, ps}) renderer.destroy_resource(h);
}
} // namespace

int main(int argc, char **argv) try {
    const std::string name = argc > 1 ? argv[1] : "null";
    const auto api = name == "dx11" ? BackendApi::DirectX11 :
                     name == "dx12" ? BackendApi::DirectX12 :
                     name == "vulkan" ? BackendApi::Vulkan : BackendApi::Null;
    check(api != BackendApi::Null || name == "null", "expected null, dx11, dx12 or vulkan");
    TestFile file;
    containers(file);
    RenderBackendConfig config;
    config.enableValidation = true;
    Renderer renderer(api, config);
    if (!renderer.initialize()) {
        std::cerr << renderer.last_error() << '\n';
        return api == BackendApi::Null ? 1 : 77;
    }
    formats(renderer, file);
    streaming(renderer, file);
    if (api != BackendApi::Null) sampled_pixels(renderer, file);
    renderer.begin_graph();
    renderer.submit();
    check(renderer.last_error().empty(), renderer.last_error());
    std::cout << "BC texture streaming tests passed on " << name << '\n';
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
