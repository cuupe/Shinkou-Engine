#include "../../src/render/ShadowAtlasCache.h"
#include "shinkou/render/MotionVectorRenderer.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/SkinningRenderer.h"
#include "shinkou/render/StandardRenderPipeline.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>

using namespace shinkou::render;

namespace {
bool layered_surfaces() {
    using shinkou::math::Vec4;
    for (const auto invalid : {-1.f, 1.1f, std::numeric_limits<float>::quiet_NaN(),
                               std::numeric_limits<float>::infinity()}) {
        PbrMaterialDesc m;
        m.sheen = invalid;
        if (validate_pbr_material(m).valid()) return false;
        m.sheen = 1;
        m.sheenColor.y = invalid;
        if (validate_pbr_material(m).valid()) return false;
        m.sheenColor.y = 1;
        m.sheenRoughness = invalid;
        if (validate_pbr_material(m).valid()) return false;
        m.sheenRoughness = 0;
        m.absorption.z = invalid;
        if (validate_pbr_material(m).valid() != (invalid > 0 && std::isfinite(invalid))) return false;
    }
    Renderer r(BackendApi::Null);
    PbrMaterialLibrary library;
    if (!r.initialize() || !library.initialize(r)) return false;
    const auto parameters = [&](const PbrMaterialDesc &m, Vec4 *extra, bool slab = false) {
        const auto handle = library.create_material(r, m);
        if (!handle) return false;
        const auto &draw = std::get<MaterialDesc>(*r.resource_description(handle));
        bool found = false, refracts = false;
        for (const auto &binding : draw.bindings) {
            if (binding.slot == 15 && binding.name == "SceneRefraction") refracts = true;
            if (binding.name != "MaterialParameters") continue;
            const auto &buffer = std::get<BufferDesc>(*r.resource_description(binding.resource));
            constexpr auto prefix = sizeof(ForwardMaterialParameters);
            const auto bytes = extra ? 12 * sizeof(Vec4) : 0;
            if (buffer.size != prefix + bytes || buffer.initialData.size() != buffer.size) return false;
            if (extra) std::memcpy(extra, buffer.initialData.data() + prefix, bytes);
            found = true;
        }
        return found && refracts == slab;
    };
    PbrMaterialDesc m;
    m.sheenColor = {1, .5f, .25f};
    m.absorption = {10, 2, .5f};
    if (!parameters(m, nullptr)) return false; // dormant options keep the original 80 bytes
    Vec4 extra[12]{};
    m.sheen = .5f;
    m.sheenRoughness = 1;
    if (!parameters(m, extra) || extra[8].w != .5f || extra[9].w != .25f ||
        extra[10].w != .125f || extra[11].w != .25f) return false;
    const auto atlas = r.create_texture({4,1,1,1,"rgba8",false,false,std::vector<std::uint8_t>(16,255)});
    if (!atlas) return false;
    m.ibl = {atlas, atlas, atlas};
    m.reflectionProbes.resize(4);
    m.reflectionProbes.back().halfSize = {3, 5, 7};
    m.lightmap = atlas;
    m.lightmapScaleOffset = {4, 5, 6, 7};
    m.clearCoat = .75f;
    if (!parameters(m, extra) || extra[0].x != .75f || extra[2].w != 4 || extra[3].z != 6 ||
        extra[11].x != 3 || extra[11].y != 5 || extra[11].z != 7 || extra[11].w != .25f) return false;
    m.lightmap = {};
    m.transmission = 1;
    m.blend = SurfaceBlend::Alpha;
    m.thickness = .375f;
    if (!parameters(m, extra, true) || extra[1].w != .375f || extra[2].y != 1.5f ||
        extra[3].x != 10 || extra[3].y != 2 || extra[3].z != .5f ||
        std::abs(extra[3].w - .04f) > 1e-6f) return false;
    library.release(r);
    r.destroy_resource(atlas);
    return true;
}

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

bool shared_forward_objects() {
    Renderer renderer(BackendApi::Null);
    PbrMaterialLibrary library;
    if (!renderer.initialize() || !library.initialize(renderer))
        return false;
    const TextureDesc color{16, 16, 1, 1, "rgba16f", true};
    const auto target = renderer.create_texture(color);
    const auto vb = renderer.create_buffer({3 * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex), true});
    const auto ib = renderer.create_buffer({12, 4, false, true});
    shinkou::World world;
    ForwardRenderer forward;
    RenderScene scene;
    const auto part = [&](const char *name) {
        PbrMaterialDesc desc;
        desc.name = name;
        const auto material = library.create_material(renderer, desc);
        const auto e = world.ecs().create();
        world.ecs().emplace<TransformComponent>(e, TransformComponent{});
        world.ecs().emplace<MeshRendererComponent>(e, MeshRendererComponent{vb, ib, material, 3});
        return e;
    };
    const auto first = part("first");
    const auto second = part("second");
    auto frame = [&](float x, float y) {
        world.ecs().get<TransformComponent>(first).local.position.x = x;
        world.ecs().get<TransformComponent>(second).local.position.x = y;
        renderer.begin_graph();
        scene.extract(world, renderer, 1);
        forward.build(renderer, scene, target, color);
        auto &graph = renderer.graph();
        if (!graph.compile() || scene.meshes().size() != 2)
            return false;
        if (graph.passes().size() != 1 || !graph.passes().front().clearAttachments)
            return false;
        const auto &pass = graph.passes().front();
        ResourceHandle objects[2]{};
        unsigned materials = 0;
        for (const auto &access : pass.accesses) {
            if (access.resource.kind == ResourceKind::Material)
                ++materials;
            if (access.usage != ResourceUsage::UniformBuffer)
                continue;
            const auto *resource = renderer.resource_description(access.resource);
            const auto *buffer = resource ? std::get_if<BufferDesc>(resource) : nullptr;
            if (!buffer || !buffer->uniformBuffer || buffer->initialData.size() != sizeof(ObjectFrameData))
                continue;
            for (unsigned i = 0; i < 2; ++i) {
                const auto &expected = scene.meshes()[i].transform;
                if (std::memcmp(buffer->initialData.data(), &expected, sizeof(expected)) == 0) {
                    if (!graph.contains_resource(access.resource) || objects[i])
                        return false;
                    objects[i] = access.resource;
                }
            }
        }
        const auto before = renderer.stats();
        return materials == 2 && objects[0] && objects[1] &&
               (objects[0].id == objects[1].id) == (x == y) &&
               renderer.execute_graph(graph) && renderer.stats().drawCalls == before.drawCalls + 2 &&
               renderer.stats().materialBinds == before.materialBinds + 2;
    };
    const auto twoBuilds = [&]() {
        // The first build draws B alone. In the next build B shares A's
        // binding, but the already recorded pass still refers to B's buffer.
        renderer.begin_graph();
        auto &graph = renderer.graph();
        auto &a = world.ecs().get<TransformComponent>(first);
        a.local.position.x = world.ecs().get<TransformComponent>(second).local.position.x;
        a.visible = false;
        scene.extract(world, renderer, 1);
        forward.build(renderer, scene, target, color);
        if (graph.passes().size() != 1)
            return false;
        a.visible = true;
        scene.extract(world, renderer, 1);
        forward.build(renderer, scene, target, color);
        if (graph.passes().size() != 2)
            return false;
        for (const auto &access : graph.passes().front().accesses)
            if (graph.is_external_resource(access.resource) &&
                !renderer.resource_description(access.resource))
                return false;
        return renderer.execute_graph(graph);
    };
    const bool ok = frame(1, 1) && frame(1, std::nextafter(1.f, 2.f)) &&
                    frame(2, 3) && frame(4, 4) && frame(5, 6) && twoBuilds();
    forward.release(renderer);
    library.release(renderer);
    return ok;
}

bool dependency_lifetime() {
    Renderer renderer;
    if (!renderer.initialize())
        return false;
    const auto pipeline = renderer.create_pipeline({"reference_counts", 1, 2});
    const auto a = renderer.create_texture({8, 8});
    const auto b = renderer.create_texture({8, 8});
    const auto unused = renderer.create_texture({8, 8});
    // Explicit arrays supersede the scalar field during validation and binding.
    MaterialDesc desc{"array", pipeline, {{"maps", unused, DescriptorType::Texture, 0, 0, 3,
                                           false, {a, a, b}}}};
    const auto first = renderer.create_material(desc);
    const auto second = renderer.create_material(desc);
    if (!first || !second)
        return false;
    renderer.destroy_resource(unused);
    renderer.destroy_resource(a);
    renderer.destroy_resource(pipeline);
    if (renderer.resource_description(unused) || !renderer.resource_description(a) ||
        !renderer.resource_description(pipeline))
        return false;
    desc.bindings.front().resource = b;
    desc.bindings.front().resources = {b, b};
    if (renderer.update_material(first, desc))
        return false;
    renderer.destroy_resource(second);
    renderer.destroy_resource(a);
    if (!renderer.resource_description(a))
        return false;
    desc.bindings.front().count = 2;
    if (!renderer.update_material(first, desc))
        return false;
    renderer.destroy_resource(a);
    renderer.destroy_resource(b);
    if (renderer.resource_description(a) || !renderer.resource_description(b) || !renderer.recover())
        return false;
    renderer.destroy_resource(first);
    renderer.destroy_resource(b);
    renderer.destroy_resource(pipeline);
    return !renderer.resource_description(b) && !renderer.resource_description(pipeline);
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
    // Offscreen RT needs the current pose even when shadows and off-camera
    // raster uploads are disabled. A failed submission must remain retryable.
    RasterExtraction extraction{};
    extraction.shadows.enabled = false;
    RenderScene rays;
    extraction.rayScene = &rays;
    for (float x : {6.f, 7.f, 8.f}) {
        renderer.begin_graph();
        if (!move(x) || !skin.extract(renderer, world, scene, 1, &view, false, &extraction) ||
            !scene.meshes().empty() || !scene.shadow_meshes().empty() ||
            rays.shadow_meshes().size() != 1 || !rays.geometry_revision() ||
            !checkVertices(rays.shadow_meshes()[0].vertexBuffer, x + 1))
            return false;
        skin.complete_frame(x != 7.f);
    }
    const auto sun = world.ecs().create();
    LightComponent light;
    light.castsShadow = true;
    world.ecs().emplace<TransformComponent>(sun, TransformComponent{});
    world.ecs().emplace<LightComponent>(sun, light);
    extraction.shadows.enabled = true;
    extraction.shadows.cascadeCount = 1;
    extraction.shadows.focusRadius = 6;
    for (float center : {0.f, 34.f}) {
        extraction.shadows.focusCenter = {center, 0, 0};
        renderer.begin_graph();
        if (!skin.extract(renderer, world, scene, 1, &view, true, &extraction) ||
            !scene.meshes().empty() || scene.shadow_meshes().size() != (center == 0 ? 0u : 1u) ||
            rays.shadow_meshes().size() != 1 || !checkVertices(rays.shadow_meshes()[0].vertexBuffer, 9))
            return false;
        skin.complete_frame(true);
    }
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

bool compact_motion_instances() {
    Renderer renderer(BackendApi::Null);
    MotionVectorRenderer motion;
    PbrMaterialLibrary library;
    if (!renderer.initialize() || !library.initialize(renderer) || !motion.initialize(renderer))
        return false;
    PbrMaterialDesc paint;
    paint.instanced = true;
    const auto material = library.create_material(renderer, paint);
    const auto vb = renderer.create_buffer({3 * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex), true});
    const auto ib = renderer.create_buffer({12, 4, false, true});
    if (!material || !vb || !ib) return false;
    shinkou::World world;
    auto &ecs = world.ecs();
    std::vector<shinkou::Entity> ids(1024);
    auto &layout = ecs.store().archetype<TransformComponent, MeshRendererComponent>();
    ecs.create_batch(layout, ids.data(), ids.size());
    for (unsigned i = 0; i < ids.size(); ++i) {
        ecs.get<TransformComponent>(ids[i]).local.position = {float(i) / 2048, -.25f, 5};
        ecs.get<MeshRendererComponent>(ids[i]) = {vb, ib, material, 3};
    }
    const auto view = make_render_view({}, {}, 1);
    RenderScene scene;
    scene.extract(world, renderer, 1, &view);
    const auto &meshes = scene.meshes();
    if (meshes.size() != ids.size()) return false;
    PreviousObjectTransforms poses;
    poses[meshes.front().entity] = shinkou::math::Translation({-37, 9, 11});
    poses[meshes.back().entity] = shinkou::math::Translation({1, 2, 3});
    const auto check = [&](bool history, std::size_t stride) {
        renderer.begin_graph();
        auto &graph = renderer.graph();
        const auto color = graph.create_texture({4, 4, 1, 1, "rgba16f", true});
        const auto depth = graph.create_depth_stencil({4, 4, 1, 1, "d24s8"});
        graph.add_pass("motion_test_clear", {{depth, ResourceUsage::DepthStencil}}, {});
        if (!motion.record(renderer, graph, scene, view, view.viewProjection, poses, history,
                           color, depth)) return false;
        bool found = false;
        for (const auto &node : graph.resources()) {
            const auto *data = std::get_if<BufferDesc>(&node.description);
            if (!data || !data->structuredBuffer) continue;
            if (found || data->stride != stride || data->initialData.size() != stride * ids.size())
                return false;
            found = true;
            for (std::size_t i = 0; i < meshes.size(); ++i) {
                const auto &item = meshes[i];
                const auto previous = poses.find(item.entity);
                const bool valid = history && previous != poses.end();
                const auto &old = valid ? previous->second : item.transform;
                const auto *bytes = data->initialData.data() + i * stride;
                const float flag = valid ? 1.f : 0.f;
                if (stride == 32) {
                    if (std::memcmp(bytes, item.transform.m + 12, 12) ||
                        std::memcmp(bytes + 12, &flag, 4) || std::memcmp(bytes + 16, old.m + 12, 12))
                        return false;
                } else if (std::memcmp(bytes, item.transform.m, 64) ||
                           std::memcmp(bytes + 64, old.m, 64) || std::memcmp(bytes + 128, &flag, 4))
                    return false;
            }
        }
        return found && renderer.execute_graph(graph);
    };
    if (!check(true, 32)) return false;
    // A late non-translation must repack the entire run. A camera cut
    // invalidates that history, allowing compact current translations again.
    poses[meshes.back().entity].m[0] = 1.125f;
    const bool ok = check(true, 144) && check(false, 32);
    motion.release(renderer);
    library.release(renderer);
    return ok;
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

bool shadow_caster_visibility() {
    Renderer renderer(BackendApi::Null);
    PbrMaterialLibrary library;
    if (!renderer.initialize() || !library.initialize(renderer))
        return false;
    const auto surface = library.create_material(renderer, PbrMaterialDesc{});
    const auto ib = renderer.create_buffer({12, 4, false, true});
    const TextureDesc depth{1024, 1024, 1, 1, "d24s8"};
    const auto atlas = renderer.create_depth_stencil(depth);
    if (!surface || !ib || !atlas)
        return false;
    shinkou::World world;
    auto &ecs = world.ecs();
    const auto light = [&](float x) {
        const auto entity = ecs.create();
        LightComponent source;
        source.type = x == 0 ? LightType::Directional : LightType::Spot;
        source.castsShadow = true;
        source.outerCone = .4f;
        source.range = 10;
        TransformComponent pose;
        pose.local.position.x = x;
        ecs.emplace<TransformComponent>(entity, pose);
        ecs.emplace<LightComponent>(entity, source);
    };
    light(0);
    light(100);
    light(200);
    light(100); // Nonadjacent tiles share identical geometry, but have different viewports.
    const auto caster = [&](float x, float z, float radius = .25f) {
        const auto entity = ecs.create();
        const auto vb = renderer.create_buffer({3 * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex), true});
        MeshRendererComponent mesh{vb, ib, surface, 3};
        mesh.boundsRadius = radius;
        TransformComponent pose;
        pose.local.position = {x, 0, z};
        ecs.emplace<TransformComponent>(entity, pose);
        ecs.emplace<MeshRendererComponent>(entity, mesh);
        return vb;
    };
    const auto nearMesh = caster(0, 3);
    const auto farMesh = caster(0, 55);
    const auto firstSpot = caster(100, 3);
    const auto secondSpot = caster(200, 3);
    const auto grazing = caster(100, 10.125f); // Bounds cross the far plane.
    const auto missing = caster(1000, 3, 0);
    const auto invalid = caster(1000, 4, std::numeric_limits<float>::infinity());
    const auto hidden = caster(-1000, 4);
    const auto behind = caster(200, -5);
    CameraComponent camera;
    camera.orthographic = true;
    camera.orthographicSize = 4;
    camera.nearPlane = 1;
    camera.farPlane = 64;
    const auto view = make_render_view(camera, {}, 1);
    RenderScene scene;
    scene.extract(world, renderer, 1, &view);
    ForwardRenderer forward;
    RenderGraph graph;
    forward.build_shadows(renderer, scene, {1024, 2, 64}, library.shadow_pipeline(), atlas,
                          depth, &graph, &library);
    if (scene.shadow_meshes().size() != 9 || graph.passes().size() != 5 ||
        graph.contains_resource(hidden) || graph.contains_resource(behind) ||
        !renderer.execute_graph(graph) || graph.pass_timings().size() != 5)
        return false;
    for (unsigned i = 0; i < 5; ++i) {
        const auto &pass = graph.passes()[i];
        const auto uses = [&](ResourceHandle vb) {
            return std::any_of(pass.accesses.begin(), pass.accesses.end(), [&](const auto &access) {
                return access.usage == ResourceUsage::VertexBuffer && access.resource.id == vb.id;
            });
        };
        const bool a = i == 2 || i == 4;
        if (!uses(missing) || !uses(invalid) || uses(nearMesh) != (i < 2) ||
            uses(farMesh) != (i == 1) || uses(firstSpot) != a || uses(grazing) != a ||
            uses(secondSpot) != (i == 3) || pass.clearAttachments != (i == 0) ||
            graph.pass_timings()[i].drawCalls != (i == 1 || a ? 4u : 3u))
            return false;
    }
    forward.release(renderer);
    library.release(renderer);
    return true;
}

bool instanced_depth_ranges() {
    Renderer renderer(BackendApi::Null);
    PbrMaterialLibrary library;
    if (!renderer.initialize() || !library.initialize(renderer, "rgba16f", 1, 4))
        return false;
    TextureDesc tex;
    tex.initialData = {255, 255, 255, 128};
    const auto mask = renderer.create_texture(tex);
    PbrMaterialDesc desc;
    const auto single = library.create_material(renderer, desc);
    desc.instanced = true;
    const auto opaque = library.create_material(renderer, desc);
    desc.roughness = .17f;
    const auto otherOpaque = library.create_material(renderer, desc);
    desc.castsShadow = false;
    desc.doubleSided = true;
    const auto nonCaster = library.create_material(renderer, desc);
    desc.castsShadow = true;
    desc.alphaTest = true;
    desc.baseColorTexture = mask;
    const auto cutout = library.create_material(renderer, desc);
    const auto vb = renderer.create_buffer({3 * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex), true});
    const auto ib = renderer.create_buffer({24, 4, false, true});
    const TextureDesc depth{512, 512, 1, 1, "d24s8"};
    const auto atlas = renderer.create_depth_stencil(depth);
    if (!mask || !opaque || !single || !cutout || !vb || !ib || !atlas ||
        library.instanced_depth_pipeline(single) || !nonCaster ||
        library.instanced_depth_pipeline(nonCaster) ||
        !library.instanced_prepass_pipeline(nonCaster, 1) ||
        !library.instanced_prepass_pipeline(nonCaster, 4) ||
        library.instanced_prepass_pipeline(single, 4) ||
        library.instanced_prepass_pipeline(opaque, 2) ||
        library.instanced_prepass_pipeline(cutout, 4))
        return false;

    // The first 65,537 share their range. A range change, an alpha-tested
    // surface and an ordinary draw must each end the current instance batch.
    constexpr unsigned limit = 65536;
    constexpr unsigned batches[]{limit, 1, 2, 2, 1, 2};
    const ResourceHandle surfaces[]{opaque, opaque, opaque, cutout, single, cutout};
    shinkou::World world;
    auto &ecs = world.ecs();
    std::vector<shinkou::Entity> entities(limit + 8);
    auto &layout = ecs.store().archetype<TransformComponent, MeshRendererComponent>();
    ecs.create_batch(layout, entities.data(), entities.size());
    for (unsigned i = 0; i < entities.size(); ++i) {
        auto &pose = ecs.get<TransformComponent>(entities[i]).local;
        pose.position = {float(i) / limit - .5f, 0, 1};
        auto &mesh = ecs.get<MeshRendererComponent>(entities[i]);
        const auto surface = i <= limit + 2 ? ((i / 32) % 2 ? otherOpaque : opaque)
                                              : i == limit + 5 ? single : cutout;
        mesh = {vb, ib, surface, 3};
        mesh.firstIndex = i > limit ? 3 : 0;
    }
    const auto sun = ecs.create();
    LightComponent light;
    light.castsShadow = true;
    ecs.emplace<TransformComponent>(sun, TransformComponent{});
    ecs.emplace<LightComponent>(sun, light);
    RenderScene scene;
    scene.extract(world, renderer, 1);
    RenderGraph graph;
    ForwardRenderer forward;
    forward.build_shadows(renderer, scene, {512, 2, 64}, library.shadow_pipeline(), atlas,
                          depth, &graph, &library);
    if (scene.shadow_meshes().size() != entities.size() || graph.passes().size() != 2)
        return false;
    const auto check = [&](const RenderGraph &source, const auto &pass, bool prepass, unsigned samples) {
        unsigned batch = 0, first = 0;
        const auto skipCoverage = [&] {
            while (samples > 1 && batch < std::size(batches) && surfaces[batch].id == cutout.id)
                first += batches[batch++];
        };
        for (const auto &access : pass.accesses) {
            if (access.resource.kind != ResourceKind::Material)
                continue;
            skipCoverage();
            if (batch >= std::size(batches))
                return false;
            const auto &material = std::get<MaterialDesc>(source.find_resource(access.resource)->description);
            const auto surface = surfaces[batch];
            const bool instanced = surface.id != single.id && (!prepass || batches[batch] > 1);
            const bool masked = surface.id == cutout.id;
            bool alpha = false;
            const auto plain = samples == 1 ? library.depth_pipeline(surface, alpha)
                                            : library.msaa_depth_pipeline(surface, samples);
            auto expectedPipeline = !instanced ? plain : prepass
                ? library.instanced_prepass_pipeline(surface, samples)
                : library.instanced_depth_pipeline(surface);
            const bool translated = prepass && batches[batch] == limit;
            if (translated) expectedPipeline = library.translated_pipeline(expectedPipeline);
            const auto *state = renderer.resource_description(material.pipeline);
            const auto *pipeline = state ? std::get_if<PipelineDesc>(state) : nullptr;
            const auto *baseState = renderer.resource_description(plain);
            const auto *base = baseState ? std::get_if<PipelineDesc>(baseState) : nullptr;
            if (!pipeline || !base || material.pipeline.id != expectedPipeline.id ||
                pipeline->sampleCount != samples || pipeline->cullMode != (masked ? "none" : "back") ||
                pipeline->fragmentShader != base->fragmentShader ||
                (pipeline->vertexShader != base->vertexShader) != instanced)
                return false;
            bool hasMask = false;
            const BufferDesc *models = nullptr;
            for (const auto &binding : material.bindings) {
                if (binding.slot == 0 && binding.resource.id == mask.id)
                    hasMask = true;
                if (binding.slot != 3 && binding.slot != 15)
                    continue;
                if (models || (instanced ? binding.slot != 15 || binding.name != "pbrInstances" ||
                                           binding.type != DescriptorType::StructuredBuffer
                                         : binding.slot != 3 || binding.type != DescriptorType::UniformBuffer))
                    return false;
                const auto *node = source.find_resource(binding.resource);
                if (!node || !(models = std::get_if<BufferDesc>(&node->description)))
                    return false;
            }
            const auto stride = translated ? sizeof(shinkou::math::Vec4) : sizeof(shinkou::math::Mat4);
            if (!models || hasMask != masked || models->structuredBuffer != instanced ||
                (instanced && models->stride != stride) || models->size != batches[batch] * stride ||
                models->initialData.size() != models->size)
                return false;
            for (unsigned i = 0; i < batches[batch]; ++i) {
                const auto &pose = ecs.get<TransformComponent>(entities[first + i]).local;
                const auto expected = shinkou::math::TransformMatrix(pose);
                if (std::memcmp(models->initialData.data() + i * stride, expected.m + (translated ? 12 : 0), stride))
                    return false;
            }
            first += batches[batch++];
        }
        skipCoverage();
        return batch == std::size(batches) && first == entities.size();
    };
    for (const auto &pass : graph.passes())
        if (!check(graph, pass, false, 1))
            return false;
    if (!renderer.execute_graph(graph) || graph.pass_timings().size() != 2)
        return false;
    for (const auto &pass : graph.pass_timings())
        if (pass.drawCalls != std::size(batches))
            return false;
    // A moving large atlas must redraw. Do not certify a hit after merely
    // remembering a changed projection, even if it is stationary next frame.
    shinkou::render::detail::ShadowAtlasCache cache;
    auto cascades = forward.shadow_cascades();
    const auto snapshot = [&](bool cacheable) {
        cache.begin_frame();
        RenderGraph fresh;
        const bool hit = cache.prepare(renderer, fresh, scene, cascades, atlas, library.shadow_pipeline(),
                                       library, [](std::size_t) { return 3u; });
        cache.complete(false);
        return !hit && cache.stats().cacheable == cacheable;
    };
    if (cascades.empty() || !snapshot(true)) return false;
    cascades[0].viewProjection.m[12] += .01f;
    if (!snapshot(false) || !snapshot(true)) return false;
    // The prepass keeps the one-element remainder on b3 and cuts out both
    // alpha-to-coverage batches on the MSAA target only.
    for (const auto samples : {1u, 4u}) {
        auto desc = depth;
        desc.depthStencil = true;
        desc.sampleCount = samples;
        const auto target = renderer.create_depth_stencil(desc);
        RenderGraph prepass;
        forward.build_depth(renderer, prepass, scene, scene.view(), library.shadow_pipeline(),
                            target, desc, &library);
        if (!target || prepass.passes().size() != 1 || !check(prepass, prepass.passes()[0], true, samples) ||
            !renderer.execute_graph(prepass) || prepass.pass_timings().size() != 1 ||
            prepass.pass_timings()[0].drawCalls != (samples == 1 ? 6u : 4u))
            return false;
    }
    auto baseDepth = depth;
    baseDepth.depthStencil = true;
    auto msDepth = baseDepth;
    msDepth.sampleCount = 4;
    const auto msTarget = renderer.create_depth_stencil(msDepth);
    // Different coverage must still produce exactly the independent passes.
    RenderGraph mixed;
    forward.build_depth(renderer, mixed, scene, scene.view(), library.shadow_pipeline(), atlas,
                        baseDepth, &library, 0, msTarget, &msDepth);
    if (!msTarget || mixed.passes().size() != 2 || !check(mixed, mixed.passes()[0], true, 1) ||
        !check(mixed, mixed.passes()[1], true, 4) || !renderer.execute_graph(mixed))
        return false;
    // A compatible opaque run spanning different color materials must
    // bind one immutable model buffer in both passes.
    // Keep the singleton. It must not force the entire instanced pass
    // to repeat its upload.
    for (unsigned i = limit + 1; i < entities.size(); ++i)
        ecs.get<MeshRendererComponent>(entities[i]).visible = false;
    scene.extract(world, renderer, 1);
    RenderGraph paired;
    forward.build_depth(renderer, paired, scene, scene.view(), library.shadow_pipeline(), atlas,
                        baseDepth, &library, 0, msTarget, &msDepth);
    if (paired.passes().size() != 2) return false;
    ResourceHandle shared;
    for (const auto &pass : paired.passes()) {
        unsigned streams = 0;
        for (const auto &access : pass.accesses) {
            if (access.resource.kind != ResourceKind::Material) continue;
            const auto &mat = std::get<MaterialDesc>(paired.find_resource(access.resource)->description);
            for (const auto &binding : mat.bindings) {
                if (binding.name != "pbrInstances") continue;
                if (shared && shared.id != binding.resource.id) return false;
                shared = binding.resource;
                ++streams;
            }
        }
        if (streams != 1) return false;
    }
    if (!shared || !renderer.execute_graph(paired)) return false;
    for (const auto &timing : paired.pass_timings())
        if (timing.drawCalls != 2) return false;
    // A non-identity basis late in the run must restore the entire matrix stream.
    ecs.get<TransformComponent>(entities[limit - 1]).local.scale.x = 1.0001f;
    scene.extract(world, renderer, 1);
    RenderGraph scaled;
    forward.build_depth(renderer, scaled, scene, scene.view(), library.shadow_pipeline(), atlas,
                        baseDepth, &library, 0, msTarget, &msDepth);
    if (scaled.passes().size() != 2) return false;
    for (const auto &pass : scaled.passes()) {
        unsigned streams = 0;
        for (const auto &access : pass.accesses) {
            if (access.resource.kind != ResourceKind::Material) continue;
            const auto &mat = std::get<MaterialDesc>(scaled.find_resource(access.resource)->description);
            for (const auto &binding : mat.bindings) {
                if (binding.name != "pbrInstances") continue;
                const auto &data = std::get<BufferDesc>(scaled.find_resource(binding.resource)->description);
                const auto expected = shinkou::math::TransformMatrix(ecs.get<TransformComponent>(entities[limit-1]).local);
                if (data.stride != sizeof(expected) || data.initialData.size() != limit * sizeof(expected) ||
                    std::memcmp(data.initialData.data() + (limit-1)*sizeof(expected), &expected, sizeof(expected)))
                    return false;
                ++streams;
            }
        }
        if (streams != 1) return false;
    }
    if (!renderer.execute_graph(scaled)) return false;
    forward.release(renderer);
    library.release(renderer);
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
    tex.initialData.back() = 255;
    const auto otherMask = renderer.create_texture(tex);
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
    const auto addPart = [&](ResourceHandle surface, float x = 0) {
        const auto entity = world.ecs().create();
        TransformComponent transform;
        transform.local.position.x = x;
        world.ecs().emplace<TransformComponent>(entity, transform);
        // Identical index ranges must remain separate draws, even in shadow tiles.
        world.ecs().emplace<MeshRendererComponent>(entity, MeshRendererComponent{vb, ib, surface, 3});
    };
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
            if (!masked && !twoSided)
                addPart(surface, 1);
            addPart(surface);
            if (!twoSided) {
                // Same pipeline and transform, different surface. Only opaque
                // parts may reuse a material across this boundary.
                desc.baseColorTexture = otherMask;
                addPart(library.create_material(renderer, desc));
                if (masked)
                    addPart(surface); // Return to the first mask without a third descriptor.
            }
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
    for (std::size_t i = 0; i < graph.passes().size(); ++i) {
        const auto &pass = graph.passes()[i];
        const auto reads = [&](ResourceHandle handle) {
            return std::any_of(pass.accesses.begin(), pass.accesses.end(), [&](const auto &access) {
                return access.resource.id == handle.id && access.usage == ResourceUsage::ShaderRead;
            });
        };
        if (!reads(mask) || !reads(otherMask))
            return false;
        // Geometry is shared between shadow views. Verify that their b2
        // descriptors still reference the correct camera in every material.
        const auto &matrix = i ? tiles[i - 1].viewProjection : scene.view().viewProjection;
        unsigned bindings = 0;
        for (const auto &access : pass.accesses) {
            if (access.resource.kind != ResourceKind::Material)
                continue;
            const auto &material = std::get<MaterialDesc>(graph.find_resource(access.resource)->description);
            for (const auto &binding : material.bindings) {
                if (binding.type != DescriptorType::UniformBuffer || binding.slot != 2)
                    continue;
                const auto *frame = graph.find_resource(binding.resource);
                const auto *buffer = frame ? std::get_if<BufferDesc>(&frame->description) : nullptr;
                if (!buffer || buffer->initialData.size() != sizeof(SceneFrameData))
                    return false;
                SceneFrameData data;
                std::memcpy(&data, buffer->initialData.data(), sizeof(data));
                if (std::memcmp(&data.viewProjection, &matrix, sizeof(matrix)) != 0)
                    return false;
                ++bindings;
            }
        }
        if (bindings != 6)
            return false;
    }
    unsigned masked = 0, alternate = 0, opaque = 0, doubleSided = 0, objectUniforms = 0;
    for (const auto &node : graph.resources()) {
        if (node.external)
            continue;
        const auto *buffer = std::get_if<BufferDesc>(&node.description);
        if (buffer && buffer->uniformBuffer && buffer->size == sizeof(ObjectFrameData))
            ++objectUniforms;
        const auto *material = std::get_if<MaterialDesc>(&node.description);
        if (!material)
            continue;
        const auto *pipeline = graph.find_resource(material->pipeline);
        if (!pipeline)
            return false;
        if (std::get<PipelineDesc>(pipeline->description).cullMode == "none")
            ++doubleSided;
        if (material->bindings.size() == 2)
            ++opaque;
        if (material->bindings.size() == 5)
            for (const auto &binding : material->bindings) {
                if (binding.slot != 0)
                    continue;
                if (binding.resource.id == mask.id)
                    ++masked;
                if (binding.resource.id == otherMask.id)
                    ++alternate;
            }
    }
    const auto before = renderer.stats();
    if (!renderer.execute_graph(graph) || graph.pass_timings().size() != 3)
        return false;
    for (const auto &timing : graph.pass_timings())
        if (timing.drawCalls != 8)
            return false;
    // Rebinding a prior mask needs another bind but no new material.
    const auto binds = renderer.stats().materialBinds - before.materialBinds;
    library.release(renderer);
    return objectUniforms == 4 && opaque == 9 && masked == 6 && alternate == 3 &&
           doubleSided == 6 && binds == 21 && renderer.resource_description(mask) &&
           renderer.resource_description(otherMask);
}
} // namespace

int main() {
    if (!layered_surfaces()) {
        std::cerr << "layered surface parameters failed\n";
        return 10;
    }
    if (!dependency_lifetime()) {
        std::cerr << "persistent dependency lifetime failed\n";
        return 8;
    }
    if (!shared_forward_objects()) {
        std::cerr << "forward object uniform reuse failed\n";
        return 7;
    }
    if (!shared_program_lifetime()) {
        std::cerr << "shared shader and pipeline lifetime failed\n";
        return 6;
    }
    if (!local_fog_frames()) {
        std::cerr << "forward fog parameters failed\n";
        return 4;
    }
    if (!compact_motion_instances()) {
        std::cerr << "compact motion history or matrix fallback failed\n";
        return 11;
    }
    if (!motion_discontinuities())
        return 3;
    if (!stable_shadow_tiles()) {
        std::cerr << "shadow stability or atlas overlap failed\n";
        return 5;
    }
    if (!shadow_caster_visibility()) {
        std::cerr << "shadow tile caster visibility failed\n";
        return 9;
    }
    if (!instanced_depth_ranges()) {
        std::cerr << "instanced shadow or depth prepass range or upload order failed\n";
        return 10;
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
