#include "shinkou/Engine.h"
#include "shinkou/physics/SimplePhysicsWorld.h"
#include "shinkou/render/RenderScene.h"
#include "shinkou/components/PrimitiveMeshComponent.h"
#include "shinkou/render/GraphicsSettings.h"
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {
#ifndef SHINKOU_SAMPLE_SHADER_DIR
#define SHINKOU_SAMPLE_SHADER_DIR ""
#endif
#ifndef SHINKOU_SAMPLE_PROJECT_ROOT
#define SHINKOU_SAMPLE_PROJECT_ROOT ""
#endif

std::vector<std::uint8_t> load_binary_shader(const std::string& name) {
    const std::string path = std::string(SHINKOU_SAMPLE_SHADER_DIR) + "/" + name;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto size = file.tellg();
    if (size <= 0) return {};
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return file ? data : std::vector<std::uint8_t>{};
}

struct Velocity { shinkou::math::Vec3 value{}; };
struct Position { shinkou::math::Vec3 value{}; };
struct DemoObject final : shinkou::SceneObject {
    float angle{0};
    void update(shinkou::Seconds dt) override { angle += dt; }
};

void append_wav_u16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xffu));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xffu));
}

void append_wav_u32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
}

bool write_audio_fixture(const std::filesystem::path& path) {
    constexpr std::uint32_t sampleRate = 8000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bits = 16;
    constexpr std::uint32_t sampleCount = 8000;
    constexpr std::uint32_t dataBytes = sampleCount * channels * bits / 8u;
    std::vector<std::uint8_t> bytes;
    bytes.reserve(44u + dataBytes);
    const auto chunk = [&bytes](const char* text) {
        for (int index = 0; index < 4; ++index)
            bytes.push_back(static_cast<std::uint8_t>(text[index]));
    };
    chunk("RIFF");
    append_wav_u32(bytes, 36u + dataBytes);
    chunk("WAVE");
    chunk("fmt ");
    append_wav_u32(bytes, 16u);
    append_wav_u16(bytes, 1u);
    append_wav_u16(bytes, channels);
    append_wav_u32(bytes, sampleRate);
    append_wav_u32(bytes, sampleRate * channels * bits / 8u);
    append_wav_u16(bytes, channels * bits / 8u);
    append_wav_u16(bytes, bits);
    chunk("data");
    append_wav_u32(bytes, dataBytes);
    for (std::uint32_t index = 0; index < sampleCount; ++index) {
        const auto section = index / 1000u;
        const auto sample = section % 2u == 0u ? 26000 : -26000;
        append_wav_u16(bytes, static_cast<std::uint16_t>(sample));
    }
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return file.good();
}

struct AudioFixtureCleanup final {
    std::filesystem::path root;
    ~AudioFixtureCleanup() {
        if (root.empty()) return;
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
};
}

int main(int argc, char** argv) {
    shinkou::EngineConfig config;
    config.enablePhysics = true;
    config.renderBackend = shinkou::render::BackendApi::Vulkan;
    bool recoverRequested = false;
#if defined(_WIN32)
    bool editorRequested = true;
#else
    bool editorRequested = false;
#endif
    shinkou::render::GraphicsSettings graphics;
    graphics.pipeline.sky.enabled = true;
    graphics.pipeline.exposureParameters.metering = shinkou::render::ExposureMetering::Histogram;
    bool graphicsRequested = false;
    bool framesRequested = false;
    bool explicitBackend = false;
    bool themeRequested = false;
    bool audioFixtureRequested = false;
    std::string editorTheme = "dark";
    shinkou::editor::EditorAssetView assetView = shinkou::editor::EditorAssetView::Tree;
    bool assetViewRequested = false;
    std::string projectRoot = SHINKOU_SAMPLE_PROJECT_ROOT;
    std::uint64_t requestedFrames = 3;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        recoverRequested |= argument == "recover";
        editorRequested |= argument == "--editor";
        if (argument == "--sample" || argument == "--no-editor") editorRequested = false;
        if (argument == "--graphics") {
            if (++i == argc) {
                std::cerr << "--graphics requires a JSON profile\n";
                return 2;
            }
            std::ifstream file(std::filesystem::u8path(argv[i]), std::ios::binary);
            std::string json(65537, '\0'), error;
            file.read(json.data(), static_cast<std::streamsize>(json.size()));
            json.resize(static_cast<std::size_t>(file.gcount()));
            if (!file.eof() || !shinkou::render::parse_graphics_settings(json, graphics, error)) {
                std::cerr << "Invalid graphics profile " << argv[i] << " "
                          << (error.empty() ? "unreadable or exceeds 64 KiB" : error) << '\n';
                return 2;
            }
            graphicsRequested = true;
            editorRequested = false;
        }
        if (argument == "--audio-fixture") audioFixtureRequested = true;
        if (argument == "--render-validation") config.enableRenderValidation = true;
        if (argument == "--project" && i + 1 < argc) projectRoot = argv[++i];
        if (argument == "--theme" && i + 1 < argc) { editorTheme = argv[++i]; themeRequested = true; }
        if (argument == "--asset-view" && i + 1 < argc) {
            const std::string value = argv[++i];
            assetViewRequested = true;
            if (value == "small") assetView = shinkou::editor::EditorAssetView::SmallList;
            else if (value == "large") assetView = shinkou::editor::EditorAssetView::LargeIcons;
            else if (value == "tree") assetView = shinkou::editor::EditorAssetView::Tree;
        }
        if (argument == "dx11") {
            config.renderBackend = shinkou::render::BackendApi::DirectX11;
            explicitBackend = true;
        } else if (argument == "dx12") {
            config.renderBackend = shinkou::render::BackendApi::DirectX12;
            explicitBackend = true;
        } else if (argument == "vulkan") {
            config.renderBackend = shinkou::render::BackendApi::Vulkan;
            explicitBackend = true;
        }
    }
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--frames") {
            framesRequested = true;
            requestedFrames = std::strtoull(argv[i + 1], nullptr, 10);
        }
    }
    AudioFixtureCleanup audioFixtureCleanup;
    if (audioFixtureRequested) {
        editorRequested = true;
        const auto suffix = std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
        audioFixtureCleanup.root = std::filesystem::temp_directory_path() /
            ("shinkou-editor-audio-visual-" + suffix);
        std::error_code fixtureError;
        std::filesystem::create_directories(audioFixtureCleanup.root / "assets", fixtureError);
        if (fixtureError || !write_audio_fixture(audioFixtureCleanup.root / "assets/preview.wav")) {
            std::cerr << "audio visual fixture creation failed\n";
            return 2;
        }
        projectRoot = audioFixtureCleanup.root.string();
    }
    // The retained UIKit renderer currently has a native Windows compositor
    // only on D3D11. Keep the sample convenient: editor mode shows UI on a
    // normal double-click/"--editor" launch while explicit backend arguments
    // remain available for backend testing.
    if (editorRequested && !explicitBackend) config.renderBackend = shinkou::render::BackendApi::DirectX11;
    if (editorRequested) {
        if (projectRoot.empty()) projectRoot = std::filesystem::current_path().string();
        config.editorProjectRoot = projectRoot;
    }
    if (audioFixtureRequested) config.audio.startDevice = false;
    if (editorRequested && !framesRequested) requestedFrames = 0;
    config.editor = editorRequested;
    if (graphicsRequested) {
        if (editorRequested) {
            std::cerr << "--graphics is for the standard runtime pipeline\n";
            return 2;
        }
        config.window.width = graphics.pipeline.width;
        config.window.height = graphics.pipeline.height;
        config.vsync = graphics.vsync;
        config.targetFrameRate = graphics.frameLimit;
        config.requestHDR = graphics.hdr;
        config.enableDlss = graphics.requests_dlss();
        config.adapter = graphics.adapter;
        config.enableRayTracing = graphics.enableRayTracing;
    }
    // The native swapchain already paces presentation with vsync. A second
    // sleep_for limiter adds scheduler jitter and can miss the next refresh.
    if (editorRequested) config.targetFrameRate=0;
    config.window.maximized=editorRequested;
    if (config.editor) config.window.title = "ShinkouEngine Editor";
    shinkou::Engine engine(config);
    if (!engine.initialize()) return 1;
    if (editorRequested && themeRequested) engine.editor().set_theme(editorTheme);
    if (editorRequested && assetViewRequested) engine.editor().set_asset_view(assetView);

    if (audioFixtureRequested) {
        std::uint64_t fixtureAssetId = 0;
        for (const auto& entry : engine.assets().scan_sources()) {
            if (entry.key.type == "audio" && entry.sourcePath.filename() == "preview.wav") {
                fixtureAssetId = entry.id;
                break;
            }
        }
        if (fixtureAssetId == 0) {
            std::cerr << "audio visual fixture was not indexed\n";
            engine.shutdown();
            return 2;
        }
        engine.editor().execute_command(shinkou::editor::EditorCommand::CreateEmpty, {}, engine.world());
        auto* fixtureObject = engine.world().find_object(engine.editor().layout().selectedObject);
        auto* audioSource = fixtureObject
            ? fixtureObject->add_component<shinkou::components::AudioSourceComponent>() : nullptr;
        if (!fixtureObject || !audioSource) {
            std::cerr << "audio visual fixture object creation failed\n";
            engine.shutdown();
            return 2;
        }
        fixtureObject->set_name("Audio Source Fixture");
        audioSource->clipPath = "assets/preview.wav";
        audioSource->assetId = fixtureAssetId;
        audioSource->playOnStart = true;
        audioSource->loop = true;
        engine.editor().execute_command(
            shinkou::editor::EditorCommand::SaveScene, "AudioSourceFixture.scene", engine.world());
        std::cerr << "editor-audio-fixture=1 object=" << fixtureObject->id()
                  << " asset=" << fixtureAssetId << " path=assets/preview.wav\n";
    }

    engine.world().add_object<DemoObject>();
    // Seed the editor's World Outliner with a small real hierarchy so the
    // RenderView, selection model and Details panel have live engine data on
    // the first frame instead of an empty placeholder.
    auto& demoScene = engine.world().create_object("Demo Scene");
    auto& demoMesh=demoScene.create_child("Demo Mesh");
    auto entity = engine.world().ecs().create();
    engine.world().ecs().emplace<Velocity>(entity, Velocity{shinkou::math::Vec3{1, 0, 0}});
    engine.world().ecs().emplace<Position>(entity, Position{});
    engine.world().add_system([](shinkou::World& world, shinkou::Seconds dt) {
        world.ecs().each<Position, Velocity>([dt](shinkou::Entity, Position& position, const Velocity& velocity) {
            position.value = position.value + velocity.value * dt;
        });
    });
    if (auto* physics = engine.physics())
        physics->create_body({{0, 2, 0}, {0, 0, 0}, {0.5f, 0.5f, 0.5f}, 1, true});

    shinkou::render::BufferDesc uploadBuffer;
    uploadBuffer.size = 16;
    uploadBuffer.stride = 4;
    uploadBuffer.initialData = {0, 0, 0, 0};
    const auto persistentBuffer = engine.renderer().create_buffer(uploadBuffer);
    if (!engine.renderer().update_buffer({persistentBuffer, 0, {1, 2, 3, 4}})) {
        std::cerr << "buffer update failed: " << engine.renderer().last_error() << '\n';
        return 3;
    }
    engine.renderer().destroy_resource(persistentBuffer);

    shinkou::render::TextureDesc uploadTexture;
    uploadTexture.width = 2;
    uploadTexture.height = 2;
    uploadTexture.format = "rgba8";
    const auto persistentTexture = engine.renderer().create_texture(uploadTexture);
    shinkou::render::BindlessTableHandle bindlessTable{};
    if (!engine.renderer().update_texture({persistentTexture, 0, 0, 2, 2, 0,
        {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255}})) {
        std::cerr << "texture upload failed: " << engine.renderer().last_error() << '\n';
        return 4;
    }
    if (engine.renderer().capabilities().supportsBindless) {
        bindlessTable = engine.renderer().create_bindless_table({4, true, shinkou::render::DescriptorType::Texture});
        if (!bindlessTable || !engine.renderer().update_bindless(bindlessTable, 0, persistentTexture)) {
            std::cerr << "bindless texture table update failed: " << engine.renderer().last_error() << '\n';
            return 6;
        }
    }

    const auto api = engine.renderer().capabilities().api;
    if (api == shinkou::render::BackendApi::DirectX11 || api == shinkou::render::BackendApi::DirectX12 || api == shinkou::render::BackendApi::Vulkan) {
        shinkou::render::TextureDesc mipTexture;
        mipTexture.width = 4;
        mipTexture.height = 4;
        mipTexture.mipLevels = 3;
        mipTexture.generateMips = true;
        const auto mipHandle = engine.renderer().create_texture(mipTexture);
        if (!engine.renderer().update_texture({mipHandle, 0, 0, 4, 4, 0, std::vector<std::uint8_t>(64, 128)}) ||
            !engine.renderer().generate_mips(mipHandle)) {
            std::cerr << "mipmap generation failed: " << engine.renderer().last_error() << '\n';
            return 5;
        }
        engine.renderer().destroy_resource(mipHandle);
    }

    shinkou::render::TextureDesc colorDesc{engine.window().width(), engine.window().height(), 1, 1, editorRequested?"bgra8":"rgba16f", true, false, {}};
    colorDesc.hdr=!editorRequested;
    shinkou::render::TextureDesc depthDesc{engine.window().width(), engine.window().height(), 1, 1, "d24s8", false, false, {}};
    depthDesc.depthStencil = true;
    shinkou::render::TextureDesc spriteDesc{256, 256, 1, 1, "rgba8", false, false, {}};
    // Keep the sample scene visibly non-empty on every backend. An
    // uninitialized shader-readable texture is not a valid editor preview
    // asset and can appear as a black viewport even when the draw succeeds.
    spriteDesc.initialData.resize(256u * 256u * 4u);
    for (std::uint32_t y = 0; y < 256u; ++y) {
        for (std::uint32_t x = 0; x < 256u; ++x) {
            const bool checker = ((x / 32u) + (y / 32u)) % 2u == 0u;
            const auto offset = static_cast<std::size_t>((y * 256u + x) * 4u);
            spriteDesc.initialData[offset + 0] = checker ? 245u : 48u;
            spriteDesc.initialData[offset + 1] = checker ? 148u : 196u;
            spriteDesc.initialData[offset + 2] = checker ? 66u : 232u;
            spriteDesc.initialData[offset + 3] = 255u;
        }
    }
    const float triangleVertices[] = {-0.6f, -0.5f, 0.0f, 0.0f, 0.6f, 0.0f, 0.6f, -0.5f, 0.0f};
    const std::uint32_t triangleIndices[] = {0, 1, 2};
    std::vector<std::uint8_t> vertexData(sizeof(triangleVertices));
    std::memcpy(vertexData.data(), triangleVertices, vertexData.size());
    std::vector<std::uint8_t> indexData(sizeof(triangleIndices));
    std::memcpy(indexData.data(), triangleIndices, indexData.size());
    shinkou::render::BufferDesc vertexDesc{sizeof(triangleVertices), sizeof(float) * 3, true, false, vertexData};
    if (!editorRequested) {
        const shinkou::render::PbrMeshVertex pbrVertices[]{
            {{-0.6f,-0.5f,0},{0,1},{0,0,-1}},{{0,0.6f,0},{0.5f,0},{0,0,-1}},{{0.6f,-0.5f,0},{1,1},{0,0,-1}}};
        vertexDesc.size=sizeof(pbrVertices);vertexDesc.stride=sizeof(shinkou::render::PbrMeshVertex);
        vertexDesc.initialData.resize(sizeof(pbrVertices));std::memcpy(vertexDesc.initialData.data(),pbrVertices,sizeof(pbrVertices));
    }
    const shinkou::render::BufferDesc indexDesc{sizeof(triangleIndices), sizeof(std::uint32_t), false, true, indexData};
    const auto color = engine.renderer().create_texture(colorDesc);
    const auto depth = engine.renderer().create_depth_stencil(depthDesc);
    const auto spriteTexture = engine.renderer().create_texture(spriteDesc);
    const auto spriteSampler = engine.renderer().create_sampler({"linear", "repeat", "repeat", "repeat", 1.0f, false});
    const auto vertexBuffer = engine.renderer().create_buffer(vertexDesc);
    const auto indexBuffer = engine.renderer().create_buffer(indexDesc);
    shinkou::render::ShaderDesc vertexShaderDesc;
    vertexShaderDesc.stage = shinkou::render::ShaderStage::Vertex;
    vertexShaderDesc.name = "sample_vs";
    vertexShaderDesc.entryPoint = "VSMain";
    shinkou::render::ShaderDesc fragmentShaderDesc;
    fragmentShaderDesc.stage = shinkou::render::ShaderStage::Fragment;
    fragmentShaderDesc.name = "sample_ps";
    fragmentShaderDesc.entryPoint = "PSMain";
    if (api == shinkou::render::BackendApi::Vulkan) {
        vertexShaderDesc.sourceKind = shinkou::render::ShaderSourceKind::SpirV;
        fragmentShaderDesc.sourceKind = shinkou::render::ShaderSourceKind::SpirV;
        vertexShaderDesc.bytecode = load_binary_shader("sample_vs.spv");
        fragmentShaderDesc.bytecode = load_binary_shader("sample_ps.spv");
    } else if (api == shinkou::render::BackendApi::DirectX12) {
        vertexShaderDesc.sourceKind = shinkou::render::ShaderSourceKind::Dxil;
        fragmentShaderDesc.sourceKind = shinkou::render::ShaderSourceKind::Dxil;
        vertexShaderDesc.bytecode = load_binary_shader("sample_vs.dxil");
        fragmentShaderDesc.bytecode = load_binary_shader("sample_ps.dxil");
    } else if (api == shinkou::render::BackendApi::DirectX11) {
        vertexShaderDesc.entryPoint = "main";
        fragmentShaderDesc.entryPoint = "main";
        vertexShaderDesc.profile = "vs_5_0";
        fragmentShaderDesc.profile = "ps_5_0";
        vertexShaderDesc.source = R"(cbuffer SceneFrame : register(b2) { float4x4 viewProjection; float4 cameraPositionAndFlags; }; cbuffer ObjectFrame : register(b3) { float4x4 model; }; struct O { float4 p : SV_Position; }; O main(uint id : SV_VertexID) { float2 p[6] = { float2(-1,-1), float2(-1,1), float2(1,1), float2(-1,-1), float2(1,1), float2(1,-1) }; float4 localPosition=float4(p[id],0,1); float4 worldPosition=mul(localPosition,model); O o; o.p=cameraPositionAndFlags.w>1.5 ? localPosition : mul(worldPosition,viewProjection); return o; })";
        fragmentShaderDesc.source = R"(Texture2D gTexture : register(t0); SamplerState gSampler : register(s1); cbuffer SceneFrame : register(b2) { float4x4 viewProjection; float4 cameraPositionAndFlags; }; float4 main(float4 position : SV_Position) : SV_Target { float2 uv = position.xy / float2(1280.0,720.0); float sceneTint = 0.9 + 0.1 * (0.5 + 0.5 * sin(cameraPositionAndFlags.z)); return gTexture.Sample(gSampler, uv) * sceneTint; })";
    }
    const auto vertexShader = engine.renderer().create_shader(vertexShaderDesc);
    auto meshVertexShaderDesc = vertexShaderDesc;
    meshVertexShaderDesc.name = "sample_mesh_vs";
    if (api == shinkou::render::BackendApi::Vulkan) meshVertexShaderDesc.bytecode = load_binary_shader("sample_mesh_vs.spv");
    else if (api == shinkou::render::BackendApi::DirectX12) meshVertexShaderDesc.bytecode = load_binary_shader("sample_mesh_vs.dxil");
    else if (api == shinkou::render::BackendApi::DirectX11) meshVertexShaderDesc.source = R"(cbuffer SceneFrame : register(b2) { float4x4 viewProjection; float4 cameraPositionAndFlags; }; cbuffer ObjectFrame : register(b3) { float4x4 model; }; struct O { float4 p : SV_Position; }; O main(float3 position : POSITION) { O o; o.p=mul(mul(float4(position,1),model),viewProjection); return o; })";
    const auto meshVertexShader = engine.renderer().create_shader(meshVertexShaderDesc);
    const auto fragmentShader = engine.renderer().create_shader(fragmentShaderDesc);
    shinkou::render::StandardRenderPipeline standardPipeline;
    if (!editorRequested) {
        auto description = graphics.pipeline;
        description.width=colorDesc.width;description.height=colorDesc.height;
        if (!standardPipeline.initialize(engine.renderer(),description)) {
            std::cerr<<standardPipeline.last_error()<<'\n';return 10;
        }
        const auto caps = engine.renderer().capabilities();
        const auto &hw=caps.hardware;
        const auto &aa=standardPipeline.anti_aliasing();
        std::cout << "gpu=" << hw.adapter.name << " vendor=" << to_string(hw.adapter.vendor())
                  << " device=" << hw.adapter.deviceId << " luid=" << hw.adapter.luid
                  << " msaa-mask=" << (hw.colorSamples & hw.depthSamples)
                  << " dxr-tier=" << hw.dxrTier << " ray-query=" << hw.inlineRayQuery
                  << " rt-enabled=" << caps.supportsRayTracing
                  << " aa=" << to_string(aa.active) << " samples=" << aa.samples
                  << " fallback=" << aa.reason << '\n';
        std::cout << "display=" << (caps.displayEncoding == shinkou::render::DisplayEncoding::ScRGB
                                     ? "scRGB" : caps.displayEncoding == shinkou::render::DisplayEncoding::HDR10
                                     ? "HDR10" : "SDR")
                  << " hdr-requested=" << config.requestHDR
                  << " dlss-requested=" << config.enableDlss
                  << " dlss-active=" << standardPipeline.dlss_active()
                  << " render=" << standardPipeline.render_width() << "x" << standardPipeline.render_height()
                  << " output=" << description.width << "x" << description.height << '\n';
        if (config.enableDlss && !standardPipeline.dlss_active())
            std::cerr << "DLSS unavailable, using " << (description.taa ? "TAA" : "spatial scaling") << '\n';
    }
    shinkou::render::PipelineDesc pipelineDescription{"sample_pipeline", vertexShader.id, fragmentShader.id, 0, false, false, false, false};
    pipelineDescription.colorFormat = colorDesc.format;
    // External scene materials share the forward pass sample count. The
    // presentation material still draws to a single-sample swapchain.
    pipelineDescription.sampleCount = standardPipeline.anti_aliasing().samples;
    const auto pipeline = engine.renderer().create_pipeline(pipelineDescription);
    shinkou::render::PipelineDesc meshPipelineDescription{"sample_mesh_pipeline", meshVertexShader.id, fragmentShader.id, 0, false, false, false, true};
    meshPipelineDescription.colorFormat = colorDesc.format;
    const auto meshPipeline = engine.renderer().create_pipeline(meshPipelineDescription);
    const auto material = engine.renderer().create_material({"sample_material", pipeline, {{"albedo", spriteTexture, shinkou::render::DescriptorType::Texture, 0, 0}, {"sampler", spriteSampler, shinkou::render::DescriptorType::Sampler, 1, 0}}, false});
    auto displayPipelineDescription=pipelineDescription;
    displayPipelineDescription.sampleCount=1;
    displayPipelineDescription.name="sample_present_pipeline";displayPipelineDescription.colorFormat="bgra8";
    const auto displayPipeline=engine.renderer().create_pipeline(displayPipelineDescription);
    const auto presentMaterial = engine.renderer().create_material({"present_material", displayPipeline, {{"color", color, shinkou::render::DescriptorType::Texture, 0, 0}, {"sampler", spriteSampler, shinkou::render::DescriptorType::Sampler, 1, 0}}, false});

    auto meshMaterial = engine.renderer().create_material({"mesh_material", meshPipeline, {{"albedo", spriteTexture, shinkou::render::DescriptorType::Texture, 0, 0}, {"sampler", spriteSampler, shinkou::render::DescriptorType::Sampler, 1, 0}}, false});
    if (!editorRequested) {
        shinkou::render::PbrMaterialDesc pbr;
        pbr.name="sample_pbr_material";pbr.baseColorFactor={0.2f,0.5f,0.9f,1};pbr.metallic=0.25f;pbr.roughness=0.4f;pbr.doubleSided=true;
        engine.renderer().destroy_resource(meshMaterial);
        meshMaterial=standardPipeline.create_material(engine.renderer(),pbr);
        if (!meshMaterial) {std::cerr<<standardPipeline.last_error()<<'\n';return 10;}
        const auto lightEntity=engine.world().ecs().create();
        engine.world().ecs().emplace<shinkou::render::TransformComponent>(lightEntity,shinkou::render::TransformComponent{});
        shinkou::render::LightComponent light;light.intensity=3;light.castsShadow=true;
        engine.world().ecs().emplace<shinkou::render::LightComponent>(lightEntity,light);
    }
    if (!editorRequested) {
        const auto meshEntity=engine.world().ecs().create();
        engine.world().ecs().emplace<shinkou::render::TransformComponent>(meshEntity,shinkou::render::TransformComponent{});
        engine.world().ecs().emplace<shinkou::render::MeshRendererComponent>(meshEntity,
            shinkou::render::MeshRendererComponent{vertexBuffer,indexBuffer,meshMaterial,3,true});
    } else {
        const auto attach=[](shinkou::GameObject& object,shinkou::math::Vec3 position,shinkou::math::Vec3 scale,shinkou::math::Vec3 color) {
            object.get_component<shinkou::components::TransformComponent>()->set_position(position);
            object.get_component<shinkou::components::TransformComponent>()->set_scale(scale);
            object.add_component<shinkou::components::PrimitiveMeshComponent>()->set_color(color);
        };
        attach(demoMesh,{-1.0f,0.7f,0},{1,1,1},{0.32f,0.56f,0.82f});
        auto& second=demoScene.create_child("Companion Mesh");attach(second,{1.1f,0.5f,0.7f},{0.7f,0.7f,0.7f},{0.8f,0.36f,0.13f});
        auto& floor=demoScene.create_child("Ground");attach(floor,{0,-0.12f,2},{6,0.12f,6},{0.26f,0.28f,0.31f});
    }
    auto spriteEntity = engine.world().ecs().create();
    shinkou::render::TransformComponent spriteTransform;
    spriteTransform.local.position = {320.0f, 180.0f, 0.0f};
    engine.world().ecs().emplace<shinkou::render::TransformComponent>(spriteEntity, spriteTransform);
    engine.world().ecs().emplace<shinkou::render::SpriteRendererComponent>(spriteEntity,
        shinkou::render::SpriteRendererComponent{spriteTexture, material, {128.0f, 128.0f}, 0.0f, true});
    if (editorRequested) engine.world().ecs().get<shinkou::render::SpriteRendererComponent>(spriteEntity).visible=false;
    auto cameraEntity = engine.world().ecs().create();
    shinkou::render::TransformComponent cameraTransform;
    cameraTransform.local.position = {0.0f, 0.0f, -5.0f};
    if (editorRequested) {
        cameraTransform.local.position={3,2.4f,-6};
        cameraTransform.local.rotation=shinkou::math::FromAxisAngle({0,1,0},-.42f)*shinkou::math::FromAxisAngle({1,0,0},.25f);
    }
    engine.world().ecs().emplace<shinkou::render::TransformComponent>(cameraEntity, cameraTransform);
    engine.world().ecs().emplace<shinkou::render::CameraComponent>(cameraEntity, shinkou::render::CameraComponent{});

    shinkou::render::RenderScene renderScene;
    shinkou::render::ForwardRenderer forwardRenderer;
    const shinkou::render::MaterialDesc presentDescription{"present_material", displayPipeline,
        {{"color", color, shinkou::render::DescriptorType::Texture, 0, 0}, {"sampler", spriteSampler, shinkou::render::DescriptorType::Sampler, 1, 0}}, false};
    shinkou::render::SceneFrameData editorPresentFrame;
    editorPresentFrame.cameraPositionAndFlags[3] = 2.0f;
    std::vector<std::uint8_t> editorPresentSceneBytes(sizeof(editorPresentFrame));
    std::memcpy(editorPresentSceneBytes.data(), &editorPresentFrame, editorPresentSceneBytes.size());
    shinkou::render::BufferDesc editorPresentSceneDescription{
        sizeof(editorPresentFrame), sizeof(float) * 4, false, false, editorPresentSceneBytes};
    editorPresentSceneDescription.uniformBuffer = true;
    const auto editorPresentScene = engine.renderer().create_buffer(editorPresentSceneDescription);
    shinkou::render::ObjectFrameData editorPresentObjectFrame;
    std::vector<std::uint8_t> editorPresentObjectBytes(sizeof(editorPresentObjectFrame));
    std::memcpy(editorPresentObjectBytes.data(), &editorPresentObjectFrame, editorPresentObjectBytes.size());
    shinkou::render::BufferDesc editorPresentObjectDescription{
        sizeof(editorPresentObjectFrame), sizeof(float) * 4, false, false, editorPresentObjectBytes};
    editorPresentObjectDescription.uniformBuffer = true;
    const auto editorPresentObject = engine.renderer().create_buffer(editorPresentObjectDescription);
    bool temporalSubmitted=false;
    std::string pipelineError;
    engine.set_render_callback([&, color, colorDesc, depth, depthDesc, presentMaterial, presentDescription,
                                editorPresentScene, editorPresentSceneDescription,
                                editorPresentObject, editorPresentObjectDescription](
        shinkou::render::Renderer& renderer, shinkou::World& world, shinkou::Seconds frameSeconds, shinkou::FrameIndex) {
        if (editorRequested) {
            // Native editor viewports render the current World into their own
            // pixel-sized targets. Retained fallback keeps the legacy seam.
            if (renderer.capabilities().supportsImGui) return;
            // Editor mode still renders the world, but the Renderer will apply
            // the EditorLayer-provided RenderView viewport/scissor before
            // executing these passes. The rest of the swapchain remains owned
            // by the editor shell and retained editor overlay.
            float sceneAspect = static_cast<float>(colorDesc.width) /
                static_cast<float>(std::max<std::uint32_t>(1u, colorDesc.height));
            const auto& editorViewport = renderer.editor_viewport();
            if (editorViewport.enabled && editorViewport.viewport.width > 1.0f &&
                editorViewport.viewport.height > 1.0f) {
                sceneAspect = editorViewport.viewport.width / editorViewport.viewport.height;
            }
            renderScene.extract(world, renderer,
                sceneAspect);
            forwardRenderer.build(renderer, renderScene, color, colorDesc, depth, depthDesc);
            auto& graph = renderer.graph();
            graph.import_resource(presentMaterial, presentDescription);
            graph.import_resource(editorPresentScene, editorPresentSceneDescription);
            graph.import_resource(editorPresentObject, editorPresentObjectDescription);
            graph.add_pass("editor_scene_present", {
                {color, shinkou::render::ResourceUsage::ShaderRead},
                {presentMaterial, shinkou::render::ResourceUsage::ShaderRead},
                {editorPresentScene, shinkou::render::ResourceUsage::UniformBuffer},
                {editorPresentObject, shinkou::render::ResourceUsage::UniformBuffer}
            }, [color, presentMaterial, editorPresentScene, editorPresentObject,
                width = static_cast<float>(colorDesc.width), height = static_cast<float>(colorDesc.height)](
                auto& backend, const auto&) {
                if (!backend.bind_editor_render_target({}, {}, false)) return;
                backend.bind_material(presentMaterial);
                backend.bind_uniform_buffer(editorPresentScene, 2, 0);
                backend.bind_uniform_buffer(editorPresentObject, 3, 0);
                backend.draw_sprite({color, {0.0f, 0.0f}, {width, height}, 0.0f});
            }, shinkou::render::RenderQueue::Graphics, true, false);
            return;
        }
        if (temporalSubmitted) standardPipeline.complete_frame(renderer.last_error().empty());
        const auto width = engine.window().width(), height = engine.window().height();
        temporalSubmitted = false;
        if (!width || !height)
            return;
        if (!standardPipeline.resize(renderer, width, height)) {
            pipelineError = standardPipeline.last_error();
            return;
        }
        temporalSubmitted = standardPipeline.build_world(renderer, world, {}, frameSeconds);
        if (!temporalSubmitted) pipelineError=standardPipeline.last_error();
        return;
    });

    if (!engine.run(requestedFrames)) {
        std::cerr << "engine run loop failed\n";
        return 8;
    }
    if (!editorRequested && graphics.pipeline.dynamicResolution.enabled) {
        const auto sample = engine.renderer().gpu_time_sample();
        std::cout << "dynamic-resolution scale=" << standardPipeline.anti_aliasing().scale
                  << " render=" << standardPipeline.render_width() << "x" << standardPipeline.render_height()
                  << " target-gpu-ms=" << graphics.pipeline.dynamicResolution.targetGpuMs;
        if (sample.nanoseconds)
            std::cout << " gpu-pass-sum-ms=" << sample.nanoseconds * 1e-6;
        else
            std::cout << " gpu-pass-sum-ms=unavailable";
        std::cout << '\n';
    }
    const auto &lightingStats = standardPipeline.ray_lighting_stats();
    if (lightingStats.primary)
        std::cout << "traced=" << lightingStats.primary << " hits=" << lightingStats.hits
                  << " reflection=" << lightingStats.reflections << " indirect=" << lightingStats.indirect
                  << " denoise=" << lightingStats.filtered << " execution=" << int(lightingStats.execution)
                  << " diagnostic=" << lightingStats.diagnostic << '\n';
    if (!pipelineError.empty()) {std::cerr<<pipelineError<<'\n';return 10;}
    if (!engine.renderer().last_error().empty()) {
        std::cerr << "renderer submission reported an error: " << engine.renderer().last_error() << '\n';
        return 9;
    }
    if (editorRequested) {
        const auto viewport = engine.editor().ui_viewport_rect();
        std::cerr << "editor-ui-commands=" << engine.editor().ui_command_count()
                  << " editor-ui-labeled-controls=" << engine.editor().ui_labeled_control_count()
                  << " editor-ui-assets=" << engine.editor().ui_asset_file_count()
                  << " editor-ui-visible-assets=" << engine.editor().ui_visible_asset_file_count()
                  << " editor-ui-asset-dir=" << engine.editor().ui_asset_directory()
                  << " editor-ui-first-asset=" << engine.editor().ui_first_asset_path()
                  << " editor-ui-viewport=" << viewport.x << ',' << viewport.y << ','
                  << viewport.width << ',' << viewport.height
                  << " editor-ui-theme=" << engine.editor().layout().theme
                  << " editor-ui-dpi=" << engine.editor().ui_dpi_scale() << '\n';
    }
    if (recoverRequested) {
        if (!engine.renderer().recover()) {
            std::cerr << "renderer recovery failed: " << engine.renderer().last_error() << '\n';
            return 7;
        }
        if (engine.running() && !engine.run(1)) {
            std::cerr << "engine recovery frame failed\n";
            return 8;
        }
    }
    if (bindlessTable) engine.renderer().destroy_bindless_table(bindlessTable);
    engine.renderer().destroy_resource(presentMaterial);
    engine.renderer().destroy_resource(material);
    engine.renderer().destroy_resource(persistentTexture);
    engine.renderer().destroy_resource(displayPipeline);
    engine.renderer().destroy_resource(meshMaterial);
    engine.renderer().destroy_resource(meshPipeline);
    engine.renderer().destroy_resource(meshVertexShader);
    engine.renderer().destroy_resource(pipeline);
    engine.renderer().destroy_resource(fragmentShader);
    engine.renderer().destroy_resource(vertexShader);
    engine.renderer().destroy_resource(indexBuffer);
    engine.renderer().destroy_resource(vertexBuffer);
    engine.renderer().destroy_resource(spriteTexture);
    engine.renderer().destroy_resource(spriteSampler);
    engine.renderer().destroy_resource(editorPresentObject);
    engine.renderer().destroy_resource(editorPresentScene);
    engine.renderer().destroy_resource(depth);
    engine.renderer().destroy_resource(color);
    const auto capabilities = engine.renderer().capabilities();
    const auto stats = engine.renderer().stats();
    std::cout << "device-ready=" << capabilities.deviceReady
              << " bindless=" << capabilities.supportsBindless
              << " imgui=" << capabilities.supportsImGui
              << " viewport-scissor=" << capabilities.supportsEditorViewportScissor
              << " frames=" << stats.frames
              << " passes=" << stats.passes
              << " draws=" << stats.drawCalls << "\n";

    const auto& renderGraph = engine.renderer().graph();
    const auto& diagnostics = renderGraph.diagnostics();
    if(!engine.renderer().last_error().empty())std::cerr<<"renderer-error="<<engine.renderer().last_error()<<'\n';
    if(!diagnostics.lastError.empty())std::cerr<<"graph-error="<<diagnostics.lastError<<'\n';
    std::cout << "render-graph passes=" << diagnostics.passCount
              << " resources=" << diagnostics.resourceCount
              << " physical-textures=" << diagnostics.physicalTextureCount
              << " aliased-textures=" << diagnostics.aliasedTextureCount
              << " transitions=" << diagnostics.plannedTransitionCount
              << " cross-queue=" << diagnostics.crossQueueDependencyCount
              << " culled=" << diagnostics.culledPassCount
              << " hdr-passes=" << diagnostics.hdrPassCount
              << " compile-ns=" << diagnostics.compileNanoseconds
              << " execute-ns=" << diagnostics.executeNanoseconds
              << " recorded-passes=" << diagnostics.recordedPassCount
              << " recorded-commands=" << diagnostics.recordedCommandCount
              << " texture-reuses=" << stats.transientTextureReuses
              << " gpu-timing-delayed=" << (diagnostics.gpuTimingDelayed ? "true" : "false") << '\n';
    for (const auto& timing : renderGraph.pass_timings()) {
        std::cout << "pass " << timing.name
                  << " cpu-ns=" << timing.cpuNanoseconds
                  << " gpu-ns=" << timing.gpuNanoseconds
              << " draws=" << timing.drawCalls
                  << " barriers=" << timing.barriers
                  << " reads=" << timing.resourceReads
                  << " writes=" << timing.resourceWrites << '\n';
    }
    std::cout << "indirect-draws=" << stats.indirectDrawCalls
              << " dispatches=" << stats.dispatchCalls
              << " barriers=" << stats.barriers << '\n';
    std::cout << "ShinkouEngine sample initialized with OOP, ECS, physics and render graph support.\n";
    standardPipeline.complete_frame(engine.renderer().last_error().empty());
    standardPipeline.release(engine.renderer());
    engine.shutdown();
    return 0;
}
