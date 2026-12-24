#include "shinkou/render/MotionVectorRenderer.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/SkinningRenderer.h"
#include "shinkou/render/StandardRenderPipeline.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>

using namespace shinkou::render;

namespace {
bool shared_program_lifetime() {
    Renderer renderer(BackendApi::Null);
    if (!renderer.initialize()) return false;
    const PipelineDesc desc{"lifetime",1,2};
    const auto cached = renderer.create_pipeline(desc);
    const auto alias = renderer.create_pipeline(desc);
    const auto first = renderer.acquire_pipeline(desc);
    const auto second = renderer.acquire_pipeline(desc);
    if (!cached || cached.id != alias.id || first.id != cached.id || second.id != first.id)
        return false;
    // Legacy handles alias one creation. Each pipeline owner is independent.
    renderer.destroy_resource(cached);
    renderer.release_resource(first);
    if (!renderer.resource_description(second)) return false;
    renderer.release_resource(second);
    if (renderer.resource_description(alias)) return false;

    PbrMaterialLibrary a, b;
    if (!a.initialize(renderer) || !b.initialize(renderer)) return false;
    const auto shadow = a.shadow_pipeline();
    if (!shadow || shadow.id != b.shadow_pipeline().id) return false;
    const auto shader = ResourceHandle{
        std::get<PipelineDesc>(*renderer.resource_description(shadow)).vertexShader,
        ResourceKind::Shader};
    const auto keep = renderer.create_shader(std::get<ShaderDesc>(*renderer.resource_description(shader)));
    if (keep.id != shader.id) return false;
    // Multiple material creations per library can share the same color pipeline.
    const auto material = a.create_material(renderer, {});
    if (!material || !a.create_material(renderer, {}) || !b.create_material(renderer, {}))
        return false;
    const auto color = std::get<MaterialDesc>(*renderer.resource_description(material)).pipeline;
    a.release(renderer);
    if (!renderer.resource_description(shadow) || !renderer.resource_description(color)) return false;
    b.release(renderer);
    if (renderer.resource_description(shadow) || renderer.resource_description(color) ||
        !renderer.resource_description(keep)) return false;
    renderer.destroy_resource(keep);
    return !renderer.resource_description(keep);
}

bool local_fog_frames() {
    Renderer renderer(BackendApi::Null);
    if (!renderer.initialize())
        return false;
    ForwardRenderer forward;
    shinkou::World world;
    RenderScene scene;
    const TextureDesc color{16,16,1,1,"rgba16f",true};
    const auto target = renderer.create_texture(color);
    const auto frame = [&](RenderView view, float density, float time) {
        renderer.begin_graph();
        scene.extract(world, renderer, 1, &view);
        forward.build(renderer, scene, target, color, {}, {}, {}, nullptr, nullptr, false, -.25f);
        const auto *desc = renderer.resource_description(forward.scene_buffer());
        const auto *buffer = desc ? std::get_if<BufferDesc>(desc) : nullptr;
        SceneFrameData frame{};
        if (!buffer || buffer->initialData.size() != sizeof(frame))
            return false;
        std::memcpy(&frame,buffer->initialData.data(),sizeof(frame));
        return frame.lightingParameters[1] == -.25f && frame.lightingParameters[2] == density &&
               frame.lightingParameters[3] == time;
    };
    auto view = make_render_view({}, {}, 1);
    if (!frame(view,0,0)) return false;
    view.fog = {.016f,22.f};
    if (!frame(view,.016f,22.f)) return false;
    view.fog.timeSeconds = std::numeric_limits<float>::quiet_NaN();
    if (!frame(view,.016f,0)) return false;
    for (auto value : {0.f,-.1f,std::numeric_limits<float>::infinity()}) {
        view.fog = {value,3};
        if (!frame(view,0,0)) return false;
    }
    RenderView missingCamera;
    missingCamera.fog = {.02f,5};
    const bool ok = frame(missingCamera,0,0);
    forward.release(renderer);
    return ok;
}

bool skinning_frames() {
    using namespace shinkou::animation;
    Renderer renderer(BackendApi::Null);
    MotionVectorRenderer motion;
    SkinningRenderer skin;
    if (!renderer.initialize() || !motion.initialize(renderer))
        return false;

    const PbrMeshVertex vertices[] = {{{1, 0, 0}, {.25f, .75f}, {0, 1, 0}},
                                      {{0, 1, 0}, {}, {0, 1, 0}},
                                      {{0, 0, 1}, {}, {0, 1, 0}}};
    BufferDesc source{sizeof(vertices), sizeof(PbrMeshVertex), true};
    source.initialData.resize(source.size);
    std::memcpy(source.initialData.data(), vertices, sizeof(vertices));
    const auto vb = renderer.create_buffer(source);
    const auto ib = renderer.create_buffer({12, 4, false, true});
    const auto program = renderer.create_pipeline({"skin_source", 1, 2});
    const auto material = renderer.create_material({"skin_source", program, {}});
    shinkou::World world;
    const auto mesh = world.ecs().create();
    world.ecs().emplace<TransformComponent>(mesh, TransformComponent{});
    world.ecs().emplace<MeshRendererComponent>(mesh, MeshRendererComponent{vb, ib, material, 3});

    Skeleton skeleton;
    skeleton.parents = {InvalidBone};
    skeleton.inverseBindMatrices = {shinkou::math::Mat4::Identity()};
    SkinWeights weight;
    weight.count = 1;
    weight.weights[0] = 1;
    auto binding = std::make_shared<SkinBinding>();
    if (!binding->bind(skeleton, {{0}}, {weight, weight, {}}) ||
        !skin.bind(renderer, mesh, vb, binding) || skin.uses_compute(mesh))
        return false;

    Pose pose;
    pose.reset_to_bind_pose(skeleton);
    const auto move = [&](float x) {
        pose.local[0].position.x = x;
        return update_model_matrices(skeleton, pose) && skin.set_pose(mesh, pose);
    };
    const auto checkVertices = [&](ResourceHandle handle, float x) {
        const auto *desc = renderer.resource_description(handle);
        const auto *buffer = desc ? std::get_if<BufferDesc>(desc) : nullptr;
        if (!buffer || buffer->initialData.size() != sizeof(vertices))
            return false;
        PbrMeshVertex result[3];
        std::memcpy(result, buffer->initialData.data(), sizeof(result));
        return result[0].position.x == x && result[0].uv.x == .25f &&
               result[0].normal.y == 1 && result[2].position.x == 0 && result[2].position.z == 1;
    };
    RenderScene scene;
    const auto extract = [&] {
        renderer.begin_graph();
        return skin.extract(renderer, world, scene, 1) && scene.meshes().size() == 1 &&
               scene.meshes()[0].skinned && scene.shadow_meshes().size() == 1 &&
               scene.shadow_meshes()[0].vertexBuffer.id == scene.meshes()[0].vertexBuffer.id;
    };
    const auto submitMotion = [&](std::size_t streams, std::size_t distinctBuffers) {
        auto &graph = renderer.graph();
        const auto target = graph.create_texture({4, 4, 1, 1, "rgba16f", true});
        const auto depth = graph.create_depth_stencil({4, 4, 1, 1, "d24s8"});
        graph.add_pass("skin_test_clear", {{depth, ResourceUsage::DepthStencil}}, {});
        // Even if the entity already existed, a new skin has no previous geometry.
        const PreviousObjectTransforms previous{{mesh, scene.meshes()[0].transform}};
        bool valid = motion.record(renderer, graph, scene, scene.view(), scene.view().viewProjection,
                                   previous, true, target, depth);
        if (valid) {
            const auto &accesses = graph.passes().back().accesses;
            const auto count = std::count_if(accesses.begin(), accesses.end(), [](const auto &a) {
                return a.usage == ResourceUsage::VertexBuffer;
            });
            valid = static_cast<std::size_t>(count) == distinctBuffers;
            bool found = false;
            for (const auto &node : graph.resources()) {
                const auto *desc = std::get_if<MaterialDesc>(&node.description);
                if (!desc || desc->name != "motion_object")
                    continue;
                const auto *pipeline = graph.find_resource(desc->pipeline);
                if (!pipeline || std::get<PipelineDesc>(pipeline->description)
                                     .vertexLayout.bindings.size() != streams)
                    continue;
                for (const auto &slot : desc->bindings) {
                    if (slot.name != "MotionObject")
                        continue;
                    const auto *object = graph.find_resource(slot.resource);
                    const auto *buffer =
                        object ? std::get_if<BufferDesc>(&object->description) : nullptr;
                    constexpr auto offset = 2 * sizeof(shinkou::math::Mat4);
                    if (!buffer || buffer->initialData.size() < offset + sizeof(float))
                        continue;
                    float history;
                    std::memcpy(&history, buffer->initialData.data() + offset, sizeof(history));
                    found = history == (streams == 2 ? 1.f : 0.f);
                }
            }
            valid = valid && found && renderer.execute_graph(graph);
        }
        skin.complete_frame(valid);
        return valid;
    };

    if (!move(1) || !extract())
        return false;
    const auto first = scene.meshes()[0].vertexBuffer;
    if (first.id == vb.id || scene.meshes()[0].previousVertexBuffer ||
        !checkVertices(first, 2) || !submitMotion(1, 1))
        return false;
    // A rejected rebind preserves history. An unchanged pose uses one buffer at both slots.
    const Pose incomplete;
    if (skin.bind(renderer, mesh, vb, binding, SkinningMode::Automatic, &incomplete) ||
        skin.bind(renderer, mesh, vb, binding, SkinningMode::Compute) ||
        !move(1) || !extract() || scene.meshes()[0].vertexBuffer.id != first.id ||
        scene.meshes()[0].previousVertexBuffer.id != first.id || !submitMotion(2, 1))
        return false;
    if (!move(2) || !extract())
        return false;
    const auto second = scene.meshes()[0].vertexBuffer;
    if (first.id == second.id || scene.meshes()[0].previousVertexBuffer.id != first.id ||
        !checkVertices(first, 2) || !checkVertices(second, 3) || !submitMotion(2, 2))
        return false;
    if (!move(3) || !extract())
        return false;
    skin.complete_frame(false);
    if (!extract() || scene.meshes()[0].previousVertexBuffer ||
        !checkVertices(scene.meshes()[0].vertexBuffer, 4) || !submitMotion(1, 1))
        return false;
    if (!skin.bind(renderer, mesh, vb, binding, SkinningMode::Cpu, &pose) ||
        renderer.resource_description(first) || renderer.resource_description(second) ||
        !extract() || scene.meshes()[0].previousVertexBuffer ||
        !checkVertices(scene.meshes()[0].vertexBuffer, 4))
        return false;
    const auto rebound = scene.meshes()[0].vertexBuffer;
    skin.complete_frame(false);
    // A distant actor is still a shadow caster. Without any offscreen consumer
    // we can skip its pose upload, then pick up the newest pose on re-entry.
    CameraComponent lens;
    lens.orthographic = true;
    lens.orthographicSize = 2;
    shinkou::math::Transform camera;
    camera.position.z = -5;
    const auto view = make_render_view(lens, camera, 1);
    world.ecs().get<TransformComponent>(mesh).local.position.x = 30;
    renderer.begin_graph();
    if (!move(4) || !skin.extract(renderer, world, scene, 1, &view) ||
        !scene.meshes().empty() || scene.shadow_meshes().size() != 1 ||
        !checkVertices(scene.shadow_meshes()[0].vertexBuffer, 5))
        return false;
    skin.complete_frame(true);
    renderer.begin_graph();
    if (!move(5) || !skin.extract(renderer, world, scene, 1, &view, false) ||
        !scene.meshes().empty() || !checkVertices(rebound, 5))
        return false;
    skin.complete_frame(true);
    renderer.begin_graph();
    if (!move(-30) || !skin.extract(renderer, world, scene, 1, &view, false) ||
        scene.meshes().size() != 1 || scene.meshes()[0].previousVertexBuffer ||
        !checkVertices(scene.meshes()[0].vertexBuffer, -29))
        return false;
    const auto &item = scene.meshes()[0];
    for (const auto point : {shinkou::math::Vec3{-29, 0, 0}, shinkou::math::Vec3{-30, 1, 0},
                             shinkou::math::Vec3{0, 0, 1}})
        if (shinkou::math::Length(point - item.boundsCenter) > item.boundsRadius)
            return false;
    skin.complete_frame(true);
    shinkou::World unrelated;
    renderer.begin_graph();
    if (skin.extract(renderer, unrelated, scene, 1))
        return false;
    if (!skin.unbind(renderer, mesh) || renderer.resource_description(rebound) || !checkVertices(vb, 1))
        return false;
    motion.release(renderer);
    skin.release(renderer);
    return true;
}

bool motion_discontinuities() {
    Renderer renderer(BackendApi::Null);
    StandardRenderPipeline pipeline;
    StandardRenderPipelineDesc settings;
    settings.width = settings.height = 16;
    settings.presentationFormat = "rgba8";
    settings.shadows.enabled = settings.ssao = settings.ssr = settings.bloom = settings.exposure = false;
    settings.temporalJitter = false;
    if (!renderer.initialize() || !pipeline.initialize(renderer, settings)) {
        std::cerr << "motion test initialization: " << pipeline.last_error() << '\n';
        return false;
    }
    const auto target = renderer.create_texture({16, 16, 1, 1, "rgba8", true});
    const auto vb = renderer.create_buffer({4 * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex), true});
    const auto ib = renderer.create_buffer({24, 4, false, true});
    PbrMaterialDesc material;
    material.name = "motion_test";
    const auto surface = pipeline.create_material(renderer, material);
    if (!target || !vb || !ib || !surface) {
        std::cerr << "motion test resources: " << pipeline.last_error() << renderer.last_error() << '\n';
        return false;
    }

    shinkou::World a, b;
    MeshRendererComponent source{vb, ib, surface, 3};
    const auto populate = [&](shinkou::World &world) {
        const auto mesh = world.ecs().create();
        TransformComponent pose;
        pose.local.position.z = 5;
        world.ecs().emplace<TransformComponent>(mesh, pose);
        world.ecs().emplace<MeshRendererComponent>(mesh, source);
        return mesh;
    };
    const auto object = populate(a);
    if (populate(b) != object || a.instance_id() == b.instance_id()) {
        std::cerr << "motion test world identity failure\n";
        return false;
    }
    RenderView view = make_render_view({}, {}, 1, {11, 1});
    RenderScene scene;
    unsigned frameNumber = 0;
    const auto frame = [&](shinkou::World &world, bool cameraValid, bool objectValid,
                           bool cutDuringFrame = false) {
        ++frameNumber;
        renderer.begin_graph();
        scene.extract(world, renderer, 1, &view);
        if (!pipeline.build(renderer, scene, target)) {
            std::cerr << "motion test build: " << pipeline.last_error() << '\n';
            return false;
        }
        auto &graph = renderer.graph();
        bool cameraMatched = false, objectMatched = false;
        for (const auto &node : graph.resources()) {
            const auto *draw = std::get_if<MaterialDesc>(&node.description);
            if (!draw || draw->name != "motion_object")
                continue;
            for (const auto &slot : draw->bindings) {
                const bool camera = slot.name == "MotionCamera";
                if (!camera && slot.name != "MotionObject")
                    continue;
                const auto *uniform = graph.find_resource(slot.resource);
                const auto *buffer = uniform ? std::get_if<BufferDesc>(&uniform->description) : nullptr;
                const auto offset = camera ? 3 * sizeof(shinkou::math::Mat4) + sizeof(shinkou::math::Vec4)
                                           : 2 * sizeof(shinkou::math::Mat4);
                float flag = -1;
                if (buffer && buffer->initialData.size() >= offset + sizeof(flag))
                    std::memcpy(&flag, buffer->initialData.data() + offset, sizeof(flag));
                if (camera)
                    cameraMatched = flag == (cameraValid ? 1.f : 0.f);
                else
                    objectMatched = flag == (objectValid ? 1.f : 0.f);
            }
        }
        if (cutDuringFrame)
            pipeline.invalidate_history();
        std::string error;
        const bool submitted = renderer.execute_graph(graph, &error);
        pipeline.complete_frame(submitted);
        if (!submitted || !cameraMatched || !objectMatched) {
            std::cerr << "motion history mismatch on frame " << frameNumber << ": " << error << '\n';
            return false;
        }
        return true;
    };
    if (!frame(a, false, false) || !frame(a, true, true))
        return false;
    auto &mesh = a.ecs().get<MeshRendererComponent>(object);
    mesh.firstIndex = 3;
    if (!frame(a, true, false) || !frame(a, true, true))
        return false;
    mesh.vertexOffset = 1;
    if (!frame(a, true, false))
        return false;
    mesh = source;
    if (!frame(a, true, false) || !frame(a, true, true, true) || !frame(a, false, false))
        return false;
    view.camera.generation++;
    if (!frame(a, false, false) || !frame(a, true, true) || !frame(b, false, false))
        return false;
    CameraComponent ortho;
    ortho.orthographic = true;
    view = make_render_view(ortho, {}, 1, view.camera);
    if (!frame(b, false, false) || !frame(b, true, true))
        return false;
    pipeline.release(renderer);
    return true;
}

bool stable_shadow_tiles() {
    Renderer renderer(BackendApi::Null);
    if (!renderer.initialize()) return false;
    shinkou::World world;
    for (unsigned i=0;i<7;++i) {
        const auto id=world.ecs().create();
        LightComponent light;
        light.type=i ? LightType::Spot : LightType::Directional;
        light.castsShadow=true;
        light.intensity=1;
        light.outerCone=.3f;
        light.range=20;
        world.ecs().emplace<LightComponent>(id,light);
        world.ecs().emplace<TransformComponent>(id,TransformComponent{});
    }
    const TextureDesc desc{1024,1024,1,1,"d24s8"};
    const auto atlas=renderer.create_depth_stencil(desc);
    const auto shadow=renderer.create_pipeline({"shadow_grid",1,2,0,true,true,false,true});
    if (!atlas || !shadow) return false;
    ShadowSettings settings{1024,1,80,.0002f,true};
    auto capture=[&](float x,float yaw) {
        shinkou::math::Transform pose;
        pose.position={x,0,0};
        pose.rotation=shinkou::math::FromAxisAngle({0,1,0},yaw);
        const auto view=make_render_view({},pose,1.7f);
        RenderScene scene;
        scene.extract(world,renderer,1.7f,&view);
        RenderGraph graph;
        ForwardRenderer forward;
        forward.build_shadows(renderer,scene,settings,shadow,atlas,desc,&graph);
        return forward.shadow_cascades();
    };
    const auto a=capture(0,0), b=capture(.001f,0);
    if (a.size()!=7 || b.size()!=7 ||
        a[0].viewProjection.m[12]!=b[0].viewProjection.m[12]) return false;
    settings.focusCenter={1,2,3};
    settings.focusRadius=15;
    const auto first=capture(0,0), second=capture(10,.3f);
    if (first.size()!=7 || second.size()!=7 || first[0].atlasSize!=512 ||
        std::memcmp(first[0].viewProjection.m,second[0].viewProjection.m,16*sizeof(float))) return false;
    for (unsigned i=0; i<first.size(); ++i) {
        const auto &tile=first[i];
        if (tile.atlasX+tile.atlasSize>desc.width || tile.atlasY+tile.atlasSize>desc.height)
            return false;
        for (unsigned j=0; j<i; ++j) {
            const auto &other=first[j];
            if (tile.atlasX<other.atlasX+other.atlasSize && other.atlasX<tile.atlasX+tile.atlasSize &&
                tile.atlasY<other.atlasY+other.atlasSize && other.atlasY<tile.atlasY+tile.atlasSize)
                return false;
        }
    }
    return true;
}

bool depth_variants() {
    Renderer renderer(BackendApi::Null);
    PbrMaterialLibrary library;
    if (!renderer.initialize() || !library.initialize(renderer))
        return false;
    TextureDesc tex;
    tex.initialData = {255, 255, 255, 0};
    const auto mask = renderer.create_texture(tex);
    const auto vb = renderer.create_buffer({3 * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex), true});
    const auto ib = renderer.create_buffer({12, 4, false, true});
    shinkou::World world;
    const auto sun = world.ecs().create();
    LightComponent light;
    light.castsShadow = true;
    world.ecs().emplace<LightComponent>(sun, light);
    world.ecs().emplace<TransformComponent>(sun, TransformComponent{});
    light.type = LightType::Spot;
    light.range = 10;
    light.outerCone = .4f;
    light.intensity = 1;
    const auto spot = world.ecs().create();
    world.ecs().emplace<LightComponent>(spot,light);
    world.ecs().emplace<TransformComponent>(spot,TransformComponent{});
    for (bool masked : {false, true}) {
        for (bool twoSided : {false, true}) {
            PbrMaterialDesc desc;
            desc.name = "coverage";
            desc.baseColorTexture = mask;
            desc.alphaTest = masked;
            desc.doubleSided = twoSided;
            const auto surface = library.create_material(renderer, desc);
            bool alpha = false;
            const auto variant = library.depth_pipeline(surface, alpha);
            const auto *layout = renderer.resource_description(variant);
            if (!surface || !layout || alpha != masked ||
                std::get<PipelineDesc>(*layout).cullMode != (twoSided ? "none" : "back"))
                return false;
            const auto entity = world.ecs().create();
            world.ecs().emplace<TransformComponent>(entity, TransformComponent{});
            world.ecs().emplace<MeshRendererComponent>(entity, MeshRendererComponent{vb, ib, surface, 3});
        }
    }
    RenderScene scene;
    scene.extract(world, renderer, 1);
    RenderGraph graph;
    ForwardRenderer forward;
    TextureDesc depth{32, 32, 1, 1, "d24s8"};
    const auto target = renderer.create_depth_stencil(depth);
    const auto atlas = renderer.create_depth_stencil(depth);
    forward.build_depth(renderer, graph, scene, scene.view(), library.shadow_pipeline(),
                        target, depth, &library, -0.5f);
    ShadowSettings settings;
    settings.cascadeCount = 1;
    forward.build_shadows(renderer, scene, settings, library.shadow_pipeline(), atlas,
                          depth, &graph, &library);
    const auto &tiles = forward.shadow_cascades();
    if (tiles.size()!=2 || tiles[0].atlasX==tiles[1].atlasX || tiles[1].farDistance!=10 ||
        graph.passes().size() != 3 || !graph.compile())
        return false;
    for (const auto &pass : graph.passes())
        if (std::none_of(pass.accesses.begin(), pass.accesses.end(),
                         [&](const auto &item) { return item.resource.id == mask.id; }))
            return false;
    unsigned masked = 0, opaque = 0, objectUniforms = 0;
    for (const auto &node : graph.resources()) {
        // Four separate surfaces with the same transform keep their own
        // materials but need just one model buffer per depth/shadow build.
        const auto *buffer = std::get_if<BufferDesc>(&node.description);
        if (buffer && buffer->uniformBuffer && buffer->size == sizeof(ObjectFrameData))
            ++objectUniforms;
        const auto *material = std::get_if<MaterialDesc>(&node.description);
        if (!material)
            continue;
        if (material->bindings.size() == 2)
            ++opaque;
        if (material->bindings.size() == 5 &&
            std::any_of(material->bindings.begin(), material->bindings.end(),
                        [&](const auto &b) { return b.slot == 0 && b.resource.id == mask.id; }))
            ++masked;
    }
    library.release(renderer);
    return objectUniforms == 2 && opaque == 6 && masked == 6 && renderer.resource_description(mask);
}
} // namespace

int main() {
    if (!shared_program_lifetime()) {
        std::cerr << "shared shader and pipeline lifetime failed\n";
        return 6;
    }
    if (!local_fog_frames()) {
        std::cerr << "forward fog parameters failed\n";
        return 4;
    }
    if (!motion_discontinuities())
        return 3;
    if (!stable_shadow_tiles()) {
        std::cerr << "shadow stability or atlas overlap failed\n";
        return 5;
    }
    if (!depth_variants()) {
        std::cerr << "depth coverage variants failed\n";
        return 1;
    }
    if (!skinning_frames()) {
        std::cerr << "skinning frame lifecycle failed\n";
        return 2;
    }
    PbrMaterialDesc material;
    material.metallic = 0.5f;
    material.roughness = 0.4f;
    assert(validate_pbr_material(material).valid());

    LightClusterDesc grid;
    grid.viewportWidth = 1920;
    grid.viewportHeight = 1080;
    const auto clusterGrid = make_light_cluster_grid(grid);
    assert(clusterGrid.tilesX == 120);
    assert(clusterGrid.tilesY == 68);
    assert(clusterGrid.slices == 24);
    assert(clusterGrid.clusterCount == 120ull * 68ull * 24ull);
    LightComponent invalidSpot;
    invalidSpot.type = LightType::Spot;
    invalidSpot.innerCone = 0.9f;
    invalidSpot.outerCone = 0.2f;
    assert(!validate_light_component(invalidSpot).valid());
    return 0;
}
