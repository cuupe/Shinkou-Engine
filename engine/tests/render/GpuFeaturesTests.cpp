#include "shinkou/render/GraphicsSettings.h"
#include "shinkou/render/StaticMeshPage.h"
#include "shinkou/render/WindowsGpu.h"
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>

using namespace shinkou::render;
void check(bool ok, const std::string &msg) {
    if (!ok)
        throw std::runtime_error(msg);
}
int main(int argc, char **argv) try {
    const std::string name = argc > 1 ? argv[1] : "dx12";
    auto api = name == "vulkan" ? BackendApi::Vulkan
               : name == "dx11" ? BackendApi::DirectX11
                                : BackendApi::DirectX12;
    RenderBackendConfig config;
    config.enableValidation = true;
    config.enableRayTracing = true;
    const bool raysOnly = argc>2 && std::string(argv[2])=="--rays-only";
    if (argc > 2 && !raysOnly)
        config.adapter.luid = std::stoull(argv[2]);
    Renderer renderer(api, config);
    if (!renderer.initialize()) {
        std::cerr << renderer.last_error() << '\n';
        return 77;
    }
    const auto caps = renderer.capabilities();
    const auto &hw = caps.hardware;
    std::cout << hw.adapter.name << " luid=" << hw.adapter.luid
              << " vendor=" << to_string(hw.adapter.vendor()) << " msaa=" << hw.colorSamples << "/"
              << hw.depthSamples << " ray=" << hw.inlineRayQuery << " dxr=" << hw.dxrTier
              << " sm=" << hw.shaderModel << " rt=" << caps.supportsRayTracing << std::endl;
    for (auto &ad : enumerate_windows_adapters())
        std::cout << "adapter " << ad.name << " luid=" << ad.luid << " device=" << ad.deviceId
                  << std::endl;
    if (raysOnly) check(caps.supportsRayTracing, "hardware RT unavailable: "+hw.rayDiagnostic);
    if (argc > 2 && !raysOnly)
        check(config.adapter.luid == hw.adapter.luid, "wrong physical adapter");
    const auto budget = query_gpu_memory_budget(windows_gpu_diagnostics(hw.adapter), api);
    if (budget.valid) {
        check(!budget.heaps.empty() && !budget.estimated, "missing DXGI heaps");
        for (const auto &heap : budget.heaps)
            std::cout << heap.name << " budget=" << heap.budgetBytes << " usage=" << heap.usageBytes
                      << std::endl;
    }
    RayScene geometry;
    std::string error;
    std::vector<RayTriangle> triangles;
    for (int i = 0; i < 9; ++i) {
        const auto z = float(10 - i);
        triangles.push_back({{-1, -1, z}, {1, -1, z}, {0, 1, z}});
    }
    check(geometry.build(triangles, error), error);
    std::vector<TraceRay> rays(129);
    rays[1].origin[0] = 3;
    rays[2].direction[2] = -1;
    rays[3].tMax = 1;
    rays[4].tMin = 2.5f;
    // Exercise non-centred barycentrics, negative directions and non-axis-aligned rays.
    for (size_t i = 5; i < 128; ++i) {
        const float x = (int(i % 13) - 6) / 8.f;
        const float y = (int(i % 9) - 4) / 6.f;
        rays[i].origin = {x + 0.013f, y, (i & 1) ? 12.f : 0.f};
        rays[i].direction = {0.047f, -0.019f, (i & 1) ? -1.f : 1.f};
    }
    rays[128].direction[2] = 2;
    auto cpu = renderer.trace_rays(geometry, rays, RayPolicy::Cpu);
    check(cpu && cpu.hits[0].triangle == 8 && cpu.hits[0].t == 2 && !cpu.hits[1].hit() &&
              !cpu.hits[2].hit() && !cpu.hits[3].hit() && cpu.hits[4].t == 3 &&
              cpu.hits.back().t == 1,
          "CPU BVH");
    check(!renderer.trace_rays(geometry, {{{}, 0, {0, 0, 0}, 1}}, RayPolicy::PreferHardware),
          "zero ray");
    if (hw.inlineRayQuery && hw.rayShaderAvailable)
        check(caps.supportsRayTracing, "ray backend initialization");
    for (int i = 0; i < 3; ++i) {
        if (i == 2) {
            triangles.pop_back();
            check(geometry.build(triangles, error), error);
            cpu = renderer.trace_rays(geometry, rays, RayPolicy::Cpu);
        }
        auto result = renderer.trace_rays(geometry, rays);
        if (caps.supportsRayTracing) {
            const auto expected =
                api == BackendApi::Vulkan ? RayExecution::VulkanRayQuery : RayExecution::DXR11;
            check(result.execution == expected, "incorrect RT backend: " + result.diagnostic);
        } else {
            check(!result && !result.diagnostic.empty(), "strict ray request silently downgraded");
            result = renderer.trace_rays(geometry, rays, RayPolicy::PreferHardware);
            check(result.execution == RayExecution::Cpu, "CPU fallback unavailable");
        }
        check(result && result.hits.size() == rays.size(), "RT query: " + result.diagnostic);
        for (size_t j = 0; j < rays.size(); ++j) {
            const auto &a = cpu.hits[j], &b = result.hits[j];
            check(a.triangle == b.triangle && std::abs(a.t - b.t) < 1e-5f &&
                      std::abs(a.u - b.u) < 1e-5f && std::abs(a.v - b.v) < 1e-5f,
                  "unexpected ray hit " + std::to_string(j));
        }
        std::cout << "trace=" << int(result.execution) << " t=" << result.hits[0].t << std::endl;
    }
    using Mode = AntiAliasing;
    AntiAliasingSettings options;
    options.mode = Mode::MSAA;
    options.samples = 8;
    HardwareFeatures synthetic;
    synthetic.colorSamples = 15;
    synthetic.depthSamples = 5;
    AntiAliasingSelection choice;
    check(select_anti_aliasing(options, synthetic, false, 1, choice) && choice.samples == 4 &&
              !choice.reason.empty(),
          "format intersection");
    options.allowFallback = false;
    check(!select_anti_aliasing(options, synthetic, false, 1, choice), "strict MSAA");
    options.samples = 1;
    check(!select_anti_aliasing(options, synthetic, false, 1, choice), "invalid 1x MSAA");
    for (auto mode : {Mode::Off, Mode::FXAA, Mode::SMAA, Mode::TAA}) {
        options.mode = mode;
        check(select_anti_aliasing(options, synthetic, false, 1, choice) &&
                  choice.samples == 1 && choice.active == mode, "single-sample AA rejected");
    }
    options.mode = Mode::DLAA;
    check(!select_anti_aliasing(options, synthetic, false, 1, choice), "strict DLAA");
    check(gpu_vendor(0x1002) == GpuVendor::AMD && gpu_vendor(0x10de) == GpuVendor::Nvidia &&
              !AdapterFilter{GpuVendor::AMD}.matches(0x10de, 1, 2),
          "vendor selection");
    GraphicsSettings settings;
    check(!parse_graphics_settings(R"({"msaaSamples":3})", settings, error), "invalid MSAA count");
    check(!parse_graphics_settings(R"({"antiAliasing":"msaa","msaaSamples":1})", settings, error),
          "contradictory MSAA count");
    check(parse_graphics_settings(
              R"({"antiAliasing":"smaa","msaaSamples":1,"halfResolutionFog":true})", settings, error) &&
              settings.pipeline.antiAliasing.samples == 1 && settings.pipeline.halfResolutionFog,
          "single-sample graphics settings");
    check(parse_graphics_settings(
              R"({"gpuVendor":"amd","antiAliasing":"smaa","enableRayTracing":true})", settings,
              error) &&
              settings.enableRayTracing && settings.adapter.vendor == GpuVendor::AMD &&
              settings.pipeline.antiAliasing.mode == Mode::SMAA,
          error);
    check(parse_graphics_settings(R"({"gpuLuid":"18446744073709551615"})", settings, error) &&
              settings.adapter.luid == UINT64_MAX,
          "64-bit LUID precision");
    check(!parse_graphics_settings(R"({"gpuLuid":"-1"})", settings, error), "negative LUID");
    check(!parse_graphics_settings(R"({"antiAliasing":"fxaa","dlss":"quality"})", settings, error),
          "AA conflict");
    check(
        parse_graphics_settings(
            R"({"antiAliasing":"fsr","upscaleQuality":"nativeAA","rayGI":true,"rayPolicy":"cpu"})",
            settings, error) &&
            settings.pipeline.antiAliasing.mode == Mode::FSR &&
            settings.pipeline.antiAliasing.quality == UpscaleQuality::NativeAA &&
            settings.pipeline.rayLighting.globalIllumination,
        "FSR + GI config");
    check(!parse_graphics_settings(R"({"raySamples":0})", settings, error), "invalid ray budget");
    check(parse_graphics_settings(
        R"({"enableRayTracing":true,"realtimeDxr":true,"rayReflections":true,"rayMaxDimension":2560})",
        settings,error) && settings.pipeline.rayLighting.maxDimension==2560, "native QHD DXR budget");
    check(parse_graphics_settings(
        R"({"enableRayTracing":true,"realtimeHardware":true,"rayGI":true,"rayMaxDimension":2560})",
        settings,error) && settings.pipeline.rayLighting.uses_realtime(), "native hardware lighting");
    check(!parse_graphics_settings(
        R"({"enableRayTracing":true,"realtimeHardware":true,"realtimeDxr":false,"rayGI":true})",
        settings,error), "contradictory hardware lighting settings");
    check(!parse_graphics_settings(R"({"rayMaxDimension":1025})",settings,error),
          "reference ray budget remains bounded");
    check(!parse_graphics_settings(
        R"({"enableRayTracing":true,"realtimeDxr":true,"rayReflections":true,"rayMaxDimension":2561})",
        settings,error), "oversize DXR budget");
    check(!parse_graphics_settings(R"({"rayReflections":true})", settings, error),
          "missing hardware opt-in");
    check(!parse_graphics_settings(R"({"rayBias":1,"rayDistance":1})", settings, error),
          "ray interval");
    for (auto provider : {Mode::FSR, Mode::XeSS}) {
        options.mode = provider;
        options.allowFallback = false;
        check(!select_anti_aliasing(options, synthetic, false, 1, choice),
              "missing SDK in strict mode");
        options.allowFallback = true;
        check(select_anti_aliasing(options, synthetic, false, 1, choice) &&
                  choice.active == Mode::TAA && !choice.reason.empty(),
              "missing SDK fallback");
    }
    // Leave padding on both sides of the draw. The DXR stream compactor
    // must adjust nonzero indices even for differently transformed instances.
    const PbrMeshVertex vertices[]{{}, {{-.75f, -.65f, 0}, {0, 1}, {0, 0, -1}},
                                   {{-.43f, .74f, 0}, {0, 0}, {0, 0, -1}},
                                   {{.83f, .21f, 0}, {1, 0}, {0, 0, -1}}, {}};
    const std::uint32_t indices[]{1, 2, 3};
    auto bytes = [](const auto &v) {
        auto p = reinterpret_cast<const std::uint8_t *>(&v);
        return std::vector<std::uint8_t>(p, p + sizeof(v));
    };
    const auto vb = renderer.create_buffer(
        {sizeof(vertices), sizeof(PbrMeshVertex), true, false, bytes(vertices)});
    const auto ib = renderer.create_buffer({sizeof(indices), 4, false, true, bytes(indices)});
    unsigned samples = 2;
    // Read back the same physical scene with the individual lighting passes.
    unsigned unlit = 0;
    for (unsigned pass = 0; pass < 4; ++pass) {
        auto d = quality_preset(QualityPreset::Low);
        d.width = 128;
        d.height = 96;
        d.renderScale = 1;
        d.exposure = false;
        d.antiAliasing.mode = Mode::Off;
        d.presentationFormat = "rgba8";
        auto &rt = d.rayLighting;
        rt.policy = caps.supportsRayTracing ? RayPolicy::RequireHardware : RayPolicy::Cpu;
        rt.maxDimension = 64;
        rt.reflections = pass & 1;
        rt.globalIllumination = pass & 2;
        rt.denoise = pass == 3;
        if (!pass) d.shadows={256,1,20.f,.00065f,true,{},3.f};
        rt.samples = 2;
        rt.environment = {1, 1, 1};
        StandardRenderPipeline pipeline;
        check(pipeline.initialize(renderer, d), pipeline.last_error());
        PbrMaterialDesc mat;
        mat.name = "diffuse";
        mat.doubleSided = true;
        mat.roughness = .2f;
        auto surface = pipeline.create_material(renderer, mat);
        check(bool(surface), pipeline.last_error());
        shinkou::World world;
        auto object = world.ecs().create();
        world.ecs().emplace<TransformComponent>(object, TransformComponent{});
        world.ecs().emplace<MeshRendererComponent>(object,
                                                   MeshRendererComponent{vb, ib, surface, 3});
        CameraComponent camera;
        camera.orthographic = true;
        camera.orthographicSize = 2;
        camera.farPlane = 20;
        shinkou::math::Transform transform;
        transform.position = {0, 0, -5};
        auto view = make_render_view(camera, transform, 4.f / 3);
        RenderScene scene;
        scene.extract(world, renderer, 4.f / 3, &view);
        TextureDesc target;
        target.width = d.width;
        target.height = d.height;
        target.renderTarget = true;
        auto output = renderer.create_texture(target);
        renderer.begin_graph();
        check(pipeline.build(renderer, scene, output), pipeline.last_error());
        check(renderer.execute_graph(renderer.graph(), &error), error);
        pipeline.complete_frame(true);
        renderer.wait_idle();
        const auto &stats = pipeline.ray_lighting_stats();
        if (pass) {
            check(stats.hits > 20 && stats.primary == 64 * 48 && stats.filtered == rt.denoise &&
                      stats.reflections == (rt.reflections ? 2 * stats.hits : 0) &&
                      stats.indirect == (rt.globalIllumination ? 2 * stats.hits : 0),
                  "ray lighting counts");
        }
        if (caps.supportsTextureReadback) {
            TextureReadback data;
            check(renderer.read_texture({output}, data), renderer.last_error());
            unsigned center = data.data[48 * data.rowPitch + 64 * 4], corner = data.data[0];
            std::cout << "lighting " << pass << " center=" << center << " corner=" << corner
                      << std::endl;
            if (!pass)
                unlit = center;
            else
                check(center > unlit + 3 && corner < 3,
                      "ray composite missing or leaking to background");
        }
        if (!pass && !raysOnly && caps.supportsTextureReadback) {
            // A lateral blocker crosses only the light path. The camera's
            // centre ray always reaches the same receiver.
            auto lightEntity=world.ecs().create();
            TransformComponent source;
            source.local.position={2.4f,0,-2.4f};
            source.local.rotation=shinkou::math::FromAxisAngle({0,1,0},-.25f*shinkou::math::Pi);
            LightComponent spot;
            spot.type=LightType::Spot;
            spot.castsShadow=true;
            spot.range=8;
            spot.innerCone=.08f;
            spot.outerCone=.15f;
            spot.intensity=24;
            world.ecs().emplace<TransformComponent>(lightEntity,source);
            world.ecs().emplace<LightComponent>(lightEntity,spot);
            auto blocker=world.ecs().create();
            world.ecs().emplace<TransformComponent>(blocker,TransformComponent{});
            world.ecs().emplace<MeshRendererComponent>(blocker,MeshRendererComponent{vb,ib,surface,3});
            auto sample=[&](float x,float density, StandardRenderPipeline *half=nullptr) {
                auto &active = half ? *half : pipeline;
                world.ecs().get<TransformComponent>(blocker).local.position={x,0,-1.2f};
                view.fog={density,0};
                scene.extract(world,renderer,4.f/3,&view);
                renderer.begin_graph();
                check(active.build(renderer,scene,output),active.last_error());
                const bool fog = density>0 &&
                    world.ecs().get<LightComponent>(lightEntity).type!=LightType::Directional;
                int grids=0, composites=0, full=0;
                for (const auto &pass : renderer.graph().passes()) {
                    full+=pass.name=="fog_full";
                    grids+=pass.name=="fog_integrate";
                    composites+=pass.name=="fog_resolve";
                }
                check(full==(fog && !half) && grids==(fog && half) && composites==grids,
                      "unexpected volume passes");
                check(renderer.execute_graph(renderer.graph(),&error),error);
                active.complete_frame(true);
                renderer.wait_idle();
                TextureReadback data;
                check(renderer.read_texture({output},data),renderer.last_error());
                return int(data.data[48*data.rowPitch+64*4]);
            };
            const int open=sample(4,0), shadow=sample(1.2f,0);
            // A black, unlit surface isolates the in-scattering term.
            PbrMaterialDesc black;
            black.name="volume receiver";
            black.metallic=1.f; // Zero albedo also gives a black specular F0.
            black.castsShadow=false;
            black.doubleSided=true;
            black.baseColorFactor={0,0,0,1};
            const auto receiver=pipeline.create_material(renderer,black);
            check(bool(receiver),pipeline.last_error());
            world.ecs().get<MeshRendererComponent>(object).material=receiver;
            const int fogOpen=sample(4,.08f), fogShadow=sample(1.2f,.08f);
            std::cout<<"spot receiver "<<open<<" -> "<<shadow<<" with fog "<<fogOpen<<" -> "<<fogShadow<<std::endl;
            check(open>shadow+20 && shadow<=int(unlit)+3,"spot shadows leaked through blocker");
            check(fogOpen>fogShadow+8 && fogShadow<fogOpen/2,"fog leaked through blocker");

            // Native and half resolution sample exactly the same point at the
            // even centre pixel. Use independent material libraries.
            StandardRenderPipeline half;
            auto reduced = d;
            reduced.halfResolutionFog = true;
            check(half.initialize(renderer,reduced),half.last_error());
            const auto halfBlocker=half.create_material(renderer,mat);
            const auto halfReceiver=half.create_material(renderer,black);
            check(halfBlocker && halfReceiver,half.last_error());
            world.ecs().get<MeshRendererComponent>(blocker).material=halfBlocker;
            world.ecs().get<MeshRendererComponent>(object).material=halfReceiver;
            const int halfOpen=sample(4,.08f,&half), halfShadow=sample(1.2f,.08f,&half);
            std::cout<<"half fog "<<halfOpen<<" -> "<<halfShadow<<std::endl;
            check(std::abs(fogOpen-halfOpen)<=1 && std::abs(fogShadow-halfShadow)<=1,
                  "inconsistent full and half fog visibility");
            world.ecs().get<MeshRendererComponent>(blocker).material=surface;
            half.release(renderer);

            // Sweep a shadow edge across one pixel, then dolly an ortho
            // camera with a stationary subject. Its visibility must not swim.
            world.ecs().get<MeshRendererComponent>(object).material=surface;
            auto &sun=world.ecs().get<LightComponent>(lightEntity);
            sun.type=LightType::Directional;
            sun.intensity=2;
            const int dark=sample(1.2f,0), lit=sample(4,0);
            check(lit>dark+30,"directional shadow missing");
            check(sample(4,.08f)==lit,"directional-only scene should skip local fog");
            int partial=0, drift=0;
            for (int i=0;i<=24;++i) {
                const float x=1.70f+.01f*i;
                const int value=sample(x,0);
                if (value<=dark+3 || value>=lit-3) continue;
                if (++partial==1) {
                    const auto initial=view;
                    for (float dz : {.1f,.5f,1.f}) {
                        auto offset=transform;
                        offset.position.z+=dz;
                        view=make_render_view(camera,offset,4.f/3);
                        drift=std::max(drift,std::abs(value-sample(x,0)));
                    }
                    view=initial;
                }
            }
            std::cout<<"directional shadow range="<<dark<<".."<<lit<<" partial="<<partial
                     <<" camera_drift="<<drift<<std::endl;
            check(partial>=2 && drift<=1,"unstable directional shadow edge");
        }
        if (pass == 1) {
            // A bright triangle behind the camera is invisible to rasterization but must be
            // visible in a perfect mirror. A zero environment rules out an environment-only result.
            PbrMaterialDesc emitter;
            emitter.name = "offscreen";
            emitter.emissiveFactor = {8, 0, 0};
            auto red = pipeline.create_material(renderer, emitter);
            check(bool(red), pipeline.last_error());
            auto behind = world.ecs().create();
            TransformComponent back;
            back.local.position.z = -7;
            back.local.scale = {6, 6, 1};
            world.ecs().emplace<TransformComponent>(behind, back);
            world.ecs().emplace<MeshRendererComponent>(behind,
                                                       MeshRendererComponent{vb, ib, red, 3});
            scene.extract(world, renderer, 4.f / 3, &view);
            RayLighting integrator;
            mat.roughness = 0;
            integrator.set_material(surface, mat);
            integrator.set_material(red, emitter);
            rt.environment = {0, 0, 0};
            TextureDesc image;
            check(integrator.render(renderer, scene, view, rt, 64, 48, 0, image, error), error);
            const size_t pixel = (24 * 64 + 32) * 8;
            check(image.initialData.size() == 64 * 48 * 8 && image.initialData[pixel + 1] > 0 &&
                      image.initialData[pixel + 3] == 0,
                  "offscreen reflected emitter");
            const auto split_world = [&](shinkou::World &split, ResourceHandle receiver,
                                         ResourceHandle source) {
                auto &ecs = split.ecs();
                const auto face = ecs.create();
                ecs.emplace<TransformComponent>(face, TransformComponent{});
                ecs.emplace<MeshRendererComponent>(face, MeshRendererComponent{vb, ib, receiver, 3});
                StaticMeshPageComponent page;
                page.detail = StaticMeshPage::build({{ecs.create(), {vb, ib, source, 3},
                    shinkou::math::TransformMatrix(back.local)}});
                ecs.emplace<StaticMeshPageComponent>(ecs.create(), page);
            };
            {
                shinkou::World split;
                split_world(split, surface, red);
                RenderScene raster, rays;
                RasterExtraction extraction{};
                extraction.shadows.enabled = false;
                extraction.rayScene = &rays;
                for (unsigned step = 0; step < 2; ++step) {
                    raster.extract_raster(split, renderer, extraction, &view);
                    check(raster.meshes().size() == 1 && raster.stats().rejectedPages == 1 &&
                          raster.shadow_meshes().empty() && rays.shadow_meshes().size() == 2,
                          "reference rays widened raster extraction");
                    TextureDesc splitImage;
                    check(integrator.render(renderer, rays, view, rt, 64, 48, 0, splitImage, error), error);
                    check(splitImage.initialData == image.initialData &&
                          integrator.stats().reusedGeometry == (step != 0),
                          "split reference reflection or geometry reuse mismatch");
                }
            }
            if ((api == BackendApi::DirectX12 || api == BackendApi::Vulkan) && caps.supportsRayTracing) {
                const auto nativeApi=api==BackendApi::Vulkan ? RayExecution::VulkanRayQuery : RayExecution::DXR11;
                // A conventional game scene: a mirror and a moving emissive
                // object behind the camera. No example assets or animation API.
                auto active = rt;
                active.realtimeDxr = true;
                active.localSpecularStrength = 0;
                active.samples = 1;
                check(integrator.render(renderer,scene,view,active,64,48,0,image,error),error);
                const auto &rays = integrator.stats();
                check(rays.execution==nativeApi && rays.primary==64*48 &&
                      rays.hits>20 && rays.reflections==rays.hits &&
                      image.initialData.at(pixel+1)>0 && image.initialData.at(pixel+3)==0,
                      "real-time DXR offscreen reflection missing");
                world.ecs().get<TransformComponent>(behind).local.position.x=40;
                scene.extract(world,renderer,4.f/3,&view);
                check(integrator.render(renderer,scene,view,active,64,48,1,image,error),error);
                check(image.initialData.at(pixel+1)==0,"stale DXR reflection after emitter movement");
                world.ecs().get<TransformComponent>(behind).local=back.local;
                scene.extract(world,renderer,4.f/3,&view);
                // A rough, nonmetallic receiver with the mirror path off
                // can only see this offscreen emitter through diffuse GI.
                mat.roughness=1;
                integrator.set_material(surface,mat);
                active.reflections=false;
                active.globalIllumination=true;
                check(integrator.render(renderer,scene,view,active,64,48,2,image,error),error);
                check(integrator.stats().indirect>0 && !integrator.stats().reflections &&
                      image.initialData.at(pixel+1)>0 && image.initialData.at(pixel+3)==0,
                      "offscreen diffuse red bounce missing");
                const auto diffuse = image.initialData;
                check(!integrator.stats().reusedIrradiance, "first probe build was skipped");
                check(integrator.render(renderer,scene,view,active,64,48,3,image,error),error);
                check(integrator.stats().reusedIrradiance && !integrator.stats().indirect &&
                      integrator.stats().primary==64*48 && image.initialData==diffuse,
                      "static lighting did not reuse the exact world-space irradiance");
                auto movedTransform = transform;
                movedTransform.position.x += .2f;
                const auto movedView = make_render_view(camera, movedTransform, 4.f/3);
                check(integrator.render(renderer,scene,movedView,active,64,48,4,image,error),error);
                check(integrator.stats().reusedIrradiance && !integrator.stats().indirect &&
                      image.initialData != diffuse, "moving camera reused screen pixels or rebuilt probes");
                emitter.emissiveFactor={0,0,8};
                integrator.set_material(red,emitter);
                check(integrator.render(renderer,scene,view,active,64,48,3,image,error),error);
                check(!integrator.stats().reusedIrradiance && integrator.stats().indirect>0 &&
                      image.initialData.at(pixel+1)==0 && image.initialData.at(pixel+5)>0,
                      "diffuse probes retained old light color");
                active.indirectStrength=0;
                check(integrator.render(renderer,scene,view,active,64,48,4,image,error),error);
                check(!integrator.stats().indirect && image.initialData.at(pixel+5)==0,
                      "disabled diffuse probes still lit the scene");
                // Cutout traversal must consult the candidate material before committing.
                active.reflections=true;
                active.globalIllumination=false;
                mat.roughness=0;
                integrator.set_material(surface,mat);
                emitter.alphaTest=true;
                emitter.alphaCutoff=.5f;
                emitter.baseColorFactor.w=0;
                integrator.set_material(red,emitter);
                check(integrator.render(renderer,scene,view,active,63,47,5,image,error),error);
                const size_t center=(23*63+31)*8;
                check(image.initialData.size()==63*47*8 && image.initialData.at(center+5)==0,
                      "transparent offscreen surface incorrectly occluded ray");
                emitter.baseColorFactor.w=1;
                integrator.set_material(red,emitter);
                check(integrator.render(renderer,scene,view,active,63,47,6,image,error),error);
                check(image.initialData.at(center+5)>0,"candidate alpha change not visible");
                // Force a fragmented BLAS. The mirror and emitter move to a
                // later geometry with a nonzero triangle base and mixed opacity.
                {
                    const auto reference = image.initialData;
                    shinkou::World fragmented;
                    auto &objects = fragmented.ecs();
                    for (unsigned i=0;i<4096;++i) {
                        const auto dummy=objects.create();
                        TransformComponent off;
                        off.local.position={1000.f+float(i)*4,0,0};
                        objects.emplace<TransformComponent>(dummy,off);
                        objects.emplace<MeshRendererComponent>(dummy,MeshRendererComponent{vb,ib,i%2?red:surface,3});
                    }
                    for (auto src : {object,behind}) {
                        const auto dst=objects.create();
                        objects.emplace<TransformComponent>(dst,world.ecs().get<TransformComponent>(src));
                        objects.emplace<MeshRendererComponent>(dst,world.ecs().get<MeshRendererComponent>(src));
                    }
                    RenderScene mixed;
                    mixed.extract(fragmented,renderer,4.f/3,&view);
                    check(integrator.render(renderer,mixed,view,active,63,47,7,image,error),error);
                    check(integrator.stats().triangles==4098 && image.initialData==reference,
                          "fragmented geometry changed opaque or cutout hit");
                    emitter.baseColorFactor.w=0;
                    integrator.set_material(red,emitter);
                    check(integrator.render(renderer,mixed,view,active,63,47,8,image,error),error);
                    check(image.initialData.at(center+5)==0,"fragmented material ignored alpha change");
                    emitter.baseColorFactor.w=1;
                    integrator.set_material(red,emitter);
                }
                std::cout << "Native mirror, dynamic geometry, GI, cutout and row pitch verified" << std::endl;

                // A 63-pixel row in the producer occupies 64 uint2 elements.
                // Only pixels are visible to the graph, not counters or probes.
                auto nativeDesc=d;
                nativeDesc.rayLighting=active;
                nativeDesc.rayLighting.realtimeDxr=false;
                nativeDesc.rayLighting.realtimeHardware=true;
                nativeDesc.rayLighting.maxDimension=63;
                nativeDesc.ssr = true;
                RenderFeatureGraphExecutor screenReflection;
                screenReflection.stage = RenderFeatureGraphStage::SSR;
                screenReflection.name = "ssr";
                screenReflection.sceneRequirement = SceneRequirement::Full;
                screenReflection.record = [](auto &, const auto &) {};
                nativeDesc.executors.push_back(screenReflection);
                StandardRenderPipeline native;
                check(native.initialize(renderer,nativeDesc),native.last_error());
                auto mirror=native.create_material(renderer,mat);
                auto light=native.create_material(renderer,emitter);
                check(mirror && light,native.last_error());
                world.ecs().get<MeshRendererComponent>(object).material=mirror;
                world.ecs().get<MeshRendererComponent>(behind).material=light;
                int litBlue=-1;
                for (unsigned step=0; step<3; ++step) {
                    world.ecs().get<TransformComponent>(behind).local.position.x=step==1 ? 40.f : 0.f;
                    scene.extract(world,renderer,4.f/3,&view);
                    renderer.begin_graph();
                    check(native.build(renderer,scene,output),native.last_error());
                    unsigned views = 0;
                    for (const auto &node : renderer.graph().resources()) {
                        if (!node.createView) continue;
                        const auto &buffer = std::get<BufferDesc>(node.description);
                        check(buffer.structuredBuffer && buffer.stride == 8 &&
                              buffer.size == 64 * 47 * 8 && buffer.initialData.empty(),
                              "invalid native HDR view range");
                        ++views;
                    }
                    check(views == 1, "missing direct HDR view");
                    for (const auto &pass : renderer.graph().passes())
                        check(pass.name != "ray_lighting_transfer", "unexpected HDR texture copy");
                    check(renderer.execute_graph(renderer.graph(),&error),error);
                    native.complete_frame(true);
                    const auto &actual=native.ray_lighting_stats();
                    check(actual.gpuTransfer && actual.execution==nativeApi &&
                          actual.primary==63*47 && actual.hits>20 && actual.reflections>0,
                          "missing native GPU lighting transfer");
                    if (caps.supportsTextureReadback) {
                        TextureReadback pixels;
                        check(renderer.read_texture({output},pixels),renderer.last_error());
                        int blue=pixels.data.at(48*pixels.rowPitch+64*4+2);
                        std::cout<<"GPU ray graph step="<<step<<" blue="<<blue<<std::endl;
                        if (!step) litBlue=blue;
                        else if (step==1) check(blue+4<litBlue,"stale or missing GPU reflection");
                        else check(blue==litBlue,"non-deterministic GPU reflection");
                    }
                }
                {
                    shinkou::World split;
                    split_world(split, mirror, light);
                    for (unsigned step = 0; step < 3; ++step) {
                        renderer.begin_graph();
                        check(native.build_world(renderer, split, output, 1.f / 60, &view),
                              native.last_error());
                        const auto &visible = native.world_scene();
                        check(visible.meshes().size() == 1 && visible.shadow_meshes().empty() &&
                              visible.stats().rejectedPages == 1 && visible.stats().rayMeshes == 2 &&
                              visible.stats().rayPagesReused == unsigned(step != 0),
                              "offscreen emitter was lost or entered the raster set");
                        check(renderer.execute_graph(renderer.graph(), &error), error);
                        native.complete_frame(true);
                        const auto &actual = native.ray_lighting_stats();
                        check(actual.execution == nativeApi && actual.gpuTransfer &&
                              actual.triangles == 2 && actual.reusedGeometry == (step != 0),
                              "native ray geometry reuse mismatch");
                        if (caps.supportsTextureReadback) {
                            TextureReadback pixels;
                            check(renderer.read_texture({output}, pixels), renderer.last_error());
                            check(pixels.data.at(48 * pixels.rowPitch + 64 * 4 + 2) == litBlue,
                                  "split native reflection differs from full extraction");
                        }
                    }
                    // Turning ray reflections off restores the SSR override and
                    // its Full requirement. Discard and retry with rays enabled.
                    for (bool activeRays : {false, true}) {
                        native.set_ray_lighting_active(activeRays);
                        renderer.begin_graph();
                        check(native.build_world(renderer, split, output, 1.f / 60, &view),
                              native.last_error());
                        const auto &extracted = native.world_scene();
                        check(extracted.stats().rayMeshes == (activeRays ? 2u : 0u) &&
                              extracted.stats().rejectedPages == unsigned(activeRays) &&
                              extracted.shadow_meshes().size() == (activeRays ? 0u : 2u),
                              "ray switch did not restore SSR extraction scope");
                        native.complete_frame(false);
                    }
                }
                if (caps.supportsTextureReadback) {
                    // No counter reads, texture readbacks or idle waits between
                    // submissions. Equal neighbours also exercise static reuse.
                    constexpr bool visible[]{false, true, false, true, true, false, false, true};
                    std::array<ResourceHandle, std::size(visible)> targets{};
                    for (auto &out : targets) {
                        out = renderer.create_texture(target);
                        check(bool(out), renderer.last_error());
                    }
                    shinkou::World animated;
                    auto add = [&](TransformComponent pose, ResourceHandle material) {
                        auto id = animated.ecs().create();
                        animated.ecs().emplace<TransformComponent>(id, pose);
                        animated.ecs().emplace<MeshRendererComponent>(
                            id, MeshRendererComponent{vb, ib, material, 3});
                        return id;
                    };
                    add({}, mirror);
                    const auto moving = add(back, light);
                    constexpr unsigned extra = 32;
                    for (std::size_t i = 0; i < targets.size(); ++i) {
                        if (i == 2) {
                            // Grow the shared geometry, BLAS and scratch while
                            // the preceding submission can still use them.
                            for (unsigned j = 0; j < extra; ++j) {
                                TransformComponent distant;
                                distant.local.position.x = 100.f + 2.f * j;
                                add(distant, mirror);
                            }
                        }
                        animated.ecs().get<TransformComponent>(moving).local.position.x =
                            visible[i] ? 0.f : 40.f;
                        scene.extract(animated, renderer, 4.f / 3, &view);
                        renderer.begin_graph();
                        check(native.build(renderer, scene, targets[i]), native.last_error());
                        check(renderer.execute_graph(renderer.graph(), &error), error);
                        native.complete_frame(true);
                    }
                    const auto &last = native.ray_lighting_stats();
                    check(last.gpuTransfer && last.execution == nativeApi &&
                              last.triangles == 2 + extra && last.primary == 63 * 47 &&
                              last.hits > 20 && last.reflections > 0,
                          "lighting counters do not describe the final submission");
                    for (std::size_t i = 0; i < targets.size(); ++i) {
                        TextureReadback pixels;
                        check(renderer.read_texture({targets[i]}, pixels), renderer.last_error());
                        const int blue = pixels.data.at(48 * pixels.rowPitch + 64 * 4 + 2);
                        check(visible[i] ? blue == litBlue : blue + 4 < litBlue,
                              "stale in-flight ray result at frame " + std::to_string(i));
                        renderer.destroy_resource(targets[i]);
                    }
                    std::cout << name << " lighting frame reuse and geometry growth verified\n";
                }
                renderer.wait_idle();
                native.release(renderer);
                // The camera cannot see the receiving surface or the obstruction.
                // A lateral point light reaches the mirror only via the reflected hit.
                shinkou::World reflectedWorld;
                auto spawn=[&](TransformComponent t, ResourceHandle m) {
                    auto id=reflectedWorld.ecs().create();
                    reflectedWorld.ecs().emplace<TransformComponent>(id,t);
                    reflectedWorld.ecs().emplace<MeshRendererComponent>(id,MeshRendererComponent{vb,ib,m,3});
                    return id;
                };
                spawn({},surface);
                spawn(back,red);
                TransformComponent side;
                side.local.position={1,0,-6};
                side.local.scale={.5f,.5f,1};
                auto obstruction=spawn(side,surface);
                auto point=reflectedWorld.ecs().create();
                LightComponent lamp;
                lamp.type=LightType::Point;
                lamp.intensity=32;
                lamp.range=8;
                TransformComponent location;
                location.local.position={2,0,-5};
                reflectedWorld.ecs().emplace<TransformComponent>(point,location);
                reflectedWorld.ecs().emplace<LightComponent>(point,lamp);
                auto receiverMaterial=emitter;
                receiverMaterial.emissiveFactor={};
                receiverMaterial.alphaTest=false;
                integrator.set_material(red,receiverMaterial);
                auto reflected=[&](float x,bool shadow) {
                    reflectedWorld.ecs().get<TransformComponent>(obstruction).local.position.x=x;
                    reflectedWorld.ecs().get<LightComponent>(point).castsShadow=shadow;
                    scene.extract(reflectedWorld,renderer,4.f/3,&view);
                    check(integrator.render(renderer,scene,view,active,63,47,0,image,error),error);
                    if (shadow) check(integrator.stats().visibility>0,"reflection visibility ray missing");
                    return unsigned(image.initialData.at(center+1)) * 256 + image.initialData.at(center);
                };
                const auto open=reflected(4,true), blocked=reflected(1,true), disabled=reflected(1,false);
                check(blocked<open && open==disabled,"reflected point light leaked through blocker");
                std::cout<<"Reflected light (FP16 bits) "<<open<<" -> "<<blocked<<" -> "<<disabled<<std::endl;
                integrator.set_material(red,emitter);
                world.ecs().get<MeshRendererComponent>(object).material=surface;
                world.ecs().get<MeshRendererComponent>(behind).material=red;
                scene.extract(world,renderer,4.f/3,&view);
            }
            rt.reflections = false;
            rt.globalIllumination = true;
            rt.samples = 1;
            check(integrator.render(renderer, scene, view, rt, 64, 48, 1, image, error), error);
            auto noisy = image.initialData;
            rt.denoise = true;
            check(integrator.render(renderer, scene, view, rt, 64, 48, 1, image, error), error);
            check(image.initialData != noisy && image.initialData[1] == 0,
                  "bilateral filter ignored or leaked across depth");
        }
        if (pass == 3 && argc > 3 && std::string(argv[3]) == "bench") {
            RayLighting lighting;
            lighting.set_material(surface, mat);
            TextureDesc image;
            rt.maxDimension = 160;
            const auto start = std::chrono::steady_clock::now();
            unsigned count = 0;
            for (unsigned i = 0; i < 12; ++i) {
                check(lighting.render(renderer, scene, view, rt, 160, 90, i, image, error), error);
                auto &batch = lighting.stats();
                count += batch.primary + batch.reflections + batch.indirect;
            }
            auto seconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            std::cout << "ray-lighting rays/sec=" << count / seconds
                      << " ms/frame=" << seconds * 1000 / 12 << std::endl;
        }
        pipeline.release(renderer);
        renderer.destroy_resource(output);
    }
    if (raysOnly) {
        const auto stats=renderer.stats();
        std::cout << "pipeline_cache_hits=" << stats.pipelineCacheHits << '\n';
        std::cout<<"validation="<<caps.supportsValidation<<" messages="<<stats.validationMessages<<std::endl;
        for (const auto &message:stats.validationDiagnostics) {
            check(message.rfind("error:",0)!=0,message);
            std::cout<<message<<std::endl;
        }
        return 0;
    }
    if (hw.supports_msaa(4) && caps.supportsTextureReadback) {
        // The eighth, dark light switches on the MSAA prepass without changing
        // illumination. A half-covered foreground must still reveal the back.
        auto settings = quality_preset(QualityPreset::Low);
        settings.width = settings.height = 1024;
        settings.renderScale = 1;
        settings.presentationFormat = "rgba8";
        settings.depthPrepass = true;
        settings.exposure = false;
        settings.antiAliasing.mode = Mode::MSAA;
        settings.antiAliasing.samples = 4;
        StandardRenderPipeline pipeline;
        check(pipeline.initialize(renderer, settings), pipeline.last_error());
        const auto output = renderer.create_texture({1024, 1024, 1, 1, "rgba8", true});
        shinkou::World world;
        auto &ecs = world.ecs();
        const auto add = [&](float z) {
            const auto id = ecs.create();
            TransformComponent t;
            t.local.position.z = z;
            ecs.emplace<TransformComponent>(id, t);
            return id;
        };
        CameraComponent projection;
        projection.orthographic = true;
        projection.orthographicSize = 2;
        ecs.emplace<CameraComponent>(add(-5), projection);
        PbrMaterialDesc mat;
        mat.doubleSided = true;
        mat.baseColorFactor = {0, 0, 0, 1};
        mat.emissiveFactor = {0, 1, 0};
        const auto back = pipeline.create_material(renderer, mat);
        mat.alphaTest = true;
        mat.baseColorFactor.w = mat.alphaCutoff;
        mat.emissiveFactor = {1, 0, 0};
        const auto front = pipeline.create_material(renderer, mat);
        check(back && front && output, pipeline.last_error());
        const auto rear = add(1);
        ecs.emplace<MeshRendererComponent>(rear, MeshRendererComponent{vb, ib, back, 3});
        ecs.emplace<MeshRendererComponent>(add(0), MeshRendererComponent{vb, ib, front, 3});
        LightComponent dark;
        dark.intensity = 0;
        dark.castsShadow = false;
        for (unsigned i = 0; i < 7; ++i)
            ecs.emplace<LightComponent>(add(0), dark);
        RenderScene scene;
        const auto frame = [&](unsigned expected) {
            scene.extract(world, renderer, 1);
            renderer.begin_graph();
            check(pipeline.build(renderer, scene, output), pipeline.last_error());
            check(renderer.execute_graph(renderer.graph(), &error), error);
            pipeline.complete_frame(true);
            unsigned passes = 0;
            for (const auto &pass : renderer.graph().pass_timings())
                if (pass.name == "msaa_depth_prepass") {
                    check(pass.drawCalls == 1, "alpha coverage leaked into MSAA depth");
                    ++passes;
                }
            check(passes == expected, "unexpected MSAA depth prepass count");
            TextureReadback image;
            check(renderer.read_texture({output}, image), renderer.last_error());
            return image;
        };
        const auto original = frame(0);
        ecs.emplace<LightComponent>(add(0), dark);
        const auto optimized = frame(1);
        const auto center = 512 * optimized.rowPitch + 512 * 4;
        check(optimized.data[center] > 10 && optimized.data[center + 1] > 10 &&
              original.data == optimized.data, "MSAA prepass changed partial coverage");
        ecs.get<TransformComponent>(rear).visible = false;
        frame(0);
        pipeline.release(renderer);
        renderer.destroy_resource(output);
    }
    unsigned msaaEdges=0;
    for (auto mode : {Mode::Off, Mode::FXAA, Mode::SMAA, Mode::TAA, Mode::TAAU, Mode::SSAA,
                      Mode::MSAA, Mode::MSAA, Mode::MSAA, Mode::MSAA}) {
        auto d = quality_preset(QualityPreset::Low);
        d.width = 128;
        d.height = 96;
        d.renderScale = mode == Mode::TAAU ? .625f : 1;
        d.exposure = false;
        d.antiAliasing.mode = mode;
        d.antiAliasing.samples = 1;
        if (mode == Mode::MSAA) {
            d.fxaaAfterMsaa = samples>8;
            d.antiAliasing.samples = d.fxaaAfterMsaa ? 4 : samples;
            samples *= 2;
        }
        d.sky.enabled = true;
        d.sky.horizon = d.sky.ground = d.sky.zenith = {0, 0, 0};
        d.display.sharpness = 0;
        d.presentationFormat = "rgba8";
        StandardRenderPipeline p;
        std::cout << "starting " << to_string(mode) << std::endl;
        check(p.initialize(renderer, d), p.last_error());
        if (mode == Mode::MSAA && hw.supports_msaa(d.antiAliasing.samples))
            check(p.anti_aliasing().samples == d.antiAliasing.samples, "MSAA mismatch");
        if (mode == Mode::TAAU)
            check(p.render_width() == 80 && p.render_height() == 60, "TAAU scale");
        TextureDesc target;
        target.width = d.width;
        target.height = d.height;
        target.renderTarget = true;
        auto output = renderer.create_texture(target);
        shinkou::World world;
        PbrMaterialDesc mat;
        mat.name = "edge";
        mat.emissiveFactor = {1, 1, 1};
        mat.doubleSided = true;
        auto surface = p.create_material(renderer, mat);
        check(bool(surface), p.last_error());
        const auto camera = world.ecs().create(), object = world.ecs().create();
        TransformComponent pose;
        pose.local.position = {0, 0, -5};
        world.ecs().emplace<TransformComponent>(camera, pose);
        CameraComponent projection;
        projection.orthographic = true;
        projection.orthographicSize = 2;
        projection.nearPlane = .1f;
        projection.farPlane = 20;
        world.ecs().emplace<CameraComponent>(camera, projection);
        world.ecs().emplace<TransformComponent>(object, TransformComponent{});
        world.ecs().emplace<MeshRendererComponent>(object,
                                                   MeshRendererComponent{vb, ib, surface, 3});
        RenderScene scene;
        scene.extract(world, renderer, 4.f / 3);
        for (int i = 0; i < 2; ++i) {
            renderer.begin_graph();
            check(p.build(renderer, scene, output), p.last_error());
            std::string error;
            check(renderer.execute_graph(renderer.graph(), &error), error);
            p.complete_frame(true);
        }
        std::cout << to_string(p.anti_aliasing().active) << " " << p.render_width()
                  << " samples=" << p.anti_aliasing().samples << std::endl;
        renderer.wait_idle();
        if (caps.supportsTextureReadback) {
            TextureReadback data;
            check(renderer.read_texture({output}, data), renderer.last_error());
            if (mode==Mode::TAA || mode==Mode::TAAU) {
                // History alpha is the reprojectable depth, stored as binary16.
                // A flat orthographic triangle and background have two depths
                // even along jittered edges, including at non-native resolution.
                const auto &graph = renderer.graph();
                ResourceHandle history;
                for (const auto &pass : graph.passes())
                    for (const auto &access : pass.accesses)
                        if (access.usage==ResourceUsage::ColorAttachment1)
                            history=graph.physical_resource(access.resource);
                TextureReadback pixels;
                check(history && renderer.read_texture({history},pixels),renderer.last_error());
                check(pixels.width==d.width && pixels.height==d.height && pixels.rowPitch>=d.width*8,
                      "unexpected history layout");
                const auto depthBits = [&](unsigned x,unsigned y) {
                    const auto offset=y*pixels.rowPitch+8*x+6;
                    return int(pixels.data[offset]) | (int(pixels.data[offset+1])<<8);
                };
                const auto plane=depthBits(64,48), sky=depthBits(0,0);
                check(plane>0 && plane<sky && sky==0x3c00,"expected distinct plane and sky depth");
                unsigned mixed=0;
                for (unsigned y=0;y<d.height;++y)
                    for (unsigned x=0;x<d.width;++x) {
                        const int z=depthBits(x,y);
                        if (z!=sky && std::abs(z-plane)>1) ++mixed;
                    }
                std::cout<<to_string(mode)<<" mixed depth pixels="<<mixed<<std::endl;
                check(!mixed,"jitter blended the foreground and background depths");
            }
            unsigned edges = 0, solid = 0;
            for (unsigned y = 0; y < d.height; ++y)
                for (unsigned x = 0; x < d.width; ++x) {
                    auto red = data.data[data.rowPitch * y + x * 4];
                    if (red > 2 && red < 225)
                        ++edges;
                    if (red >= 225)
                        ++solid;
                }
            std::cout << "edges=" << edges << " solid=" << solid << std::endl;
            if (mode==Mode::MSAA && p.anti_aliasing().samples==4) {
                if (!d.fxaaAfterMsaa) {
                    msaaEdges=edges;
                    // Isolate alpha coverage from geometry coverage and post filters.
                    const int opaque=data.data[48*data.rowPitch+64*4];
                    mat.alphaTest=true;
                    mat.baseColorFactor.w=mat.alphaCutoff;
                    auto mask=p.create_material(renderer,mat);
                    check(bool(mask),p.last_error());
                    world.ecs().get<MeshRendererComponent>(object).material=mask;
                    scene.extract(world,renderer,4.f/3);
                    renderer.begin_graph();
                    check(p.build(renderer,scene,output),p.last_error());
                    check(renderer.execute_graph(renderer.graph(),&error),error);
                    p.complete_frame(true);
                    renderer.wait_idle();
                    check(renderer.read_texture({output},data),renderer.last_error());
                    const int partial=data.data[48*data.rowPitch+64*4];
                    std::cout<<"MSAA cutout="<<partial<<" opaque="<<opaque<<std::endl;
                    check(partial>10 && partial+4<opaque,"cutout failed to resolve partial coverage");
                } else check(edges>msaaEdges && msaaEdges>0,"post-resolve FXAA inactive");
            }
            check(solid > 100, "missing lit triangle");
            if (mode != Mode::Off)
                check(edges > 10, "no fractional edge pixels");
        }
        p.release(renderer);
        renderer.destroy_resource(output);
    }
    return 0;
} catch (const std::exception &e) {
    std::cerr << "failed: " << e.what() << std::endl;
    return 1;
}
