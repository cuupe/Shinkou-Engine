#include "shinkou/render/RenderGraph.h"
#include "shinkou/platform/Window.h"
#include "shinkou/render/RenderGraphScheduler.h"
#include "shinkou/render/PostProcess.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/RenderScene.h"
#include "shinkou/render/ShaderCompiler.h"
#include "shinkou/ecs/Registry.h"
#include "shinkou/ecs/Transform.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {
bool check_graph_recording(shinkou::render::Renderer &renderer) {
    using namespace shinkou::render;
    RenderGraph graph;
    BufferDesc source{64, 16, true, false, std::vector<std::uint8_t>(64, 7)};
    const auto *bytes = source.initialData.data();
    const auto buffer = graph.create_buffer(std::move(source));
    if (!buffer || std::get<BufferDesc>(graph.find_resource(buffer)->description)
                           .initialData.data() != bytes)
        return false;
    MaterialDesc material{"transient", {}, {DescriptorBinding{"input"}}};
    const auto *bindings = material.bindings.data();
    const auto handle = graph.create_material(std::move(material));
    if (!handle || std::get<MaterialDesc>(graph.find_resource(handle)->description)
                           .bindings.data() != bindings)
        return false;

    unsigned callbacks = 0;
    const auto callback = [&](auto &, const auto &) { ++callbacks; };
    graph.add_pass("callback", std::vector<ResourceAccess>{}, callback);
    const auto index = graph.add_pass("record", {{buffer, ResourceUsage::VertexBuffer}}, callback);
    const auto unused = graph.add_pass("culled", std::vector<ResourceAccess>{}, {},
                                       RenderQueue::Graphics, false);
    graph.set_command_recorder(unused, [](auto &, const auto &) {
        throw std::runtime_error("culled pass was recorded");
    });
    const auto submissionThread = std::this_thread::get_id();
    graph.set_command_recorder(index, [&](auto &commands, const auto &context) {
        if (std::this_thread::get_id() != submissionThread ||
            &context.accesses != &graph.passes()[index].accesses)
            throw std::runtime_error("single recorder spawned a worker or copied pass metadata");
        commands.set_viewport(0, 0, 16, 16);
    });
    if (!renderer.execute_graph(graph) || callbacks != 1 ||
        graph.diagnostics().recordedPassCount != 1 || graph.diagnostics().recordedCommandCount != 1)
        return false;
    // Public scheduling still owns full snapshots, including callback-only passes.
    const auto plan = RenderGraphScheduler{}.build(graph);
    const auto *task = plan.task_for_pass(index);
    if (!plan.valid || plan.tasks.size() != 2 || !task || task->accesses.size() != 1 ||
        task->accesses.data() == graph.passes()[index].accesses.data())
        return false;
    graph.set_command_recorder(index, {});
    return renderer.execute_graph(graph) && callbacks == 3 &&
           graph.diagnostics().recordedPassCount == 0;
}

bool check_recording_failure(shinkou::render::Renderer &renderer) {
    using namespace shinkou::render;
    RenderGraph graph;
    // Submission order is A, B, C. A and C record first, then B depends on A.
    const auto a = graph.add_pass("A", std::vector<ResourceAccess>{}, {});
    const auto b = graph.add_pass("B", std::vector<ResourceAccess>{}, {});
    const auto c = graph.add_pass("C", std::vector<ResourceAccess>{}, {});
    if (!graph.add_dependency(a, b))
        return false;
    const auto record = [](auto &commands, const auto &) { commands.set_viewport(0, 0, 16, 16); };
    graph.set_command_recorder(a, record);
    graph.set_command_recorder(b, record);
    graph.set_command_recorder(c, [](auto &commands, const auto &) {
        commands.set_viewport(0, 0, 32, 32);
        throw std::runtime_error("independent recorder failed");
    });
    std::string error;
    const auto &diagnostics = graph.diagnostics();
    if (renderer.execute_graph(graph, &error) || !diagnostics.executionFailed ||
        diagnostics.failedPassIndex != c ||
        error.find("independent recorder failed") == std::string::npos ||
        diagnostics.executedPassCount != 0 || diagnostics.recordedPassCount != 1 ||
        diagnostics.recordedCommandCount != 1)
        return false;

    // A retry must not inherit the cancelled task or C's partial command list.
    graph.set_command_recorder(c, record);
    return renderer.execute_graph(graph, &error) && error.empty() && !diagnostics.executionFailed &&
           diagnostics.executedPassCount == 3 && diagnostics.recordedPassCount == 3 &&
           diagnostics.recordedCommandCount == 3;
}

bool check_compact_recording(shinkou::render::Renderer &renderer) {
    using namespace shinkou::render;
    RenderGraph graph;
    std::atomic<unsigned> ready{0};
    unsigned callbacks = 0;
    auto base = renderer.stats().spriteCalls;
    const auto dependent = graph.add_pass("dependent", std::vector<ResourceAccess>{},
                                           [&](auto &,const auto &) { ++callbacks; });
    const auto producer = graph.add_pass("producer", std::vector<ResourceAccess>{}, {});
    const auto bridge = graph.add_pass("callback", std::vector<ResourceAccess>{},
        [&](auto &backend,const auto &) {
            if (backend.stats().spriteCalls != base + 1)
                throw std::runtime_error("recorded commands replayed out of order");
            // Recording for this execution is already complete. Change the
            // next execution without losing the current frame's replay slot.
            graph.set_command_recorder(dependent, {});
        });
    const auto peer = graph.add_pass("peer", std::vector<ResourceAccess>{}, {});
    if (!graph.add_dependency(producer,bridge) || !graph.add_dependency(bridge,dependent))
        return false;
    graph.set_command_recorder(producer, [&](auto &list, const auto &) {
        list.draw_sprite({});
        ++ready;
    });
    graph.set_command_recorder(peer, [&](auto &list, const auto &) {
        list.draw_sprite({});
        list.draw_sprite({});
        ++ready;
    });
    graph.set_command_recorder(dependent, [&](auto &list, const auto &) {
        if (ready.load() != 2)
            throw std::runtime_error("callback-only edge lost during recording");
        for (int i = 0; i < 3; ++i) list.draw_sprite({});
    });
    if (!renderer.execute_graph(graph) || callbacks || renderer.stats().spriteCalls != base + 6 ||
        graph.execution_order() != std::vector<std::size_t>{producer,bridge,dependent,peer} ||
        graph.diagnostics().recordedPassCount != 3 || graph.diagnostics().recordedCommandCount != 6)
        return false;
    base = renderer.stats().spriteCalls;
    ready = 0;
    return renderer.execute_graph(graph) && callbacks == 1 &&
           renderer.stats().spriteCalls == base + 3 && graph.diagnostics().recordedPassCount == 2;
}

bool check_large_pass(shinkou::render::Renderer &renderer) {
    using namespace shinkou::render;
    RenderGraph graph;
    BufferDesc page{256,16};
    page.uniformBuffer = true;
    BufferDesc storage{256,16};
    storage.storageBuffer = true;
    const auto dst = renderer.create_buffer(storage);
    const auto untouched = renderer.create_buffer(page);
    const TextureDesc image{16,16,1,1,"rgba8",true};
    const auto target = renderer.create_texture(image);
    graph.import_texture(target,image);
    graph.import_resource(untouched,page);
    graph.import_resource(dst,storage);
    const auto colorVersion = renderer.retained_data_revision(target);
    const auto dataVersion = renderer.retained_data_revision(dst);
    std::vector<ResourceAccess> accesses{{target,ResourceUsage::ColorAttachment}};
    for (unsigned i = 0; i < 97; ++i) {
        auto handle = i%2 ? graph.create_buffer(page) : renderer.create_buffer(page);
        if (!(i%2)) graph.import_resource(handle,page);
        accesses.push_back({handle,ResourceUsage::UniformBuffer});
        if (i == 48) accesses.push_back({dst,ResourceUsage::StorageWrite});
    }
    const auto graphics = graph.add_pass("wide",accesses,{});
    accesses.erase(accesses.begin());
    graph.add_pass("compute",accesses,{},RenderQueue::Compute);
    bool invalid = true;
    graph.set_command_recorder(graphics, [&](auto &list, const auto &ctx) {
        list.reserve(ctx.reads.size()+1);
        for (auto it = ctx.reads.rbegin(); it != ctx.reads.rend(); ++it)
            list.bind_uniform_buffer(*it,0);
        if (invalid) list.bind_uniform_buffer(untouched,0);
    });
    std::string error;
    if (renderer.execute_graph(graph,&error) || error.find("undeclared") == std::string::npos ||
        graph.diagnostics().failedPassIndex != graphics || graph.diagnostics().executedPassCount)
        return false;
    invalid = false;
    if (!renderer.execute_graph(graph,&error) || !error.empty() ||
        graph.diagnostics().recordedCommandCount != 97 || graph.queue_dependencies().size() != 1 ||
        graph.queue_dependencies().front().resource.id != dst.id ||
        !renderer.last_gpu_write(target) || renderer.retained_data_revision(target) != colorVersion ||
        renderer.retained_data_revision(dst) == dataVersion || renderer.last_gpu_write(untouched))
        return false;
    const auto last = renderer.last_gpu_write(dst);
    const auto &transitions = graph.transitions();
    return std::count_if(transitions.begin(),transitions.end(),[=](const auto &change) {
        return change.resource.id == dst.id && change.after == ResourceUsage::StorageWrite;
    }) == 2 && renderer.execute_graph(graph) && renderer.last_gpu_write(dst) != last;
}

bool check_object_page_bounds(shinkou::render::Renderer &renderer) {
    using namespace shinkou::render;
    RenderGraph graph;
    BufferDesc page{512, 16, false, false, std::vector<std::uint8_t>(512)};
    page.uniformBuffer = true;
    const auto handle = graph.create_buffer(std::move(page));
    const auto pass = graph.add_pass("object_page", {{handle, ResourceUsage::UniformBuffer}}, {});
    const auto record = [&](unsigned slot, unsigned offset, unsigned size) {
        graph.set_command_recorder(pass, [=](auto &commands, const auto &) {
            commands.bind_uniform_range(handle, 3, 0, 0, 256);
            commands.bind_uniform_range(handle, slot, 0, offset, size);
        });
        return renderer.execute_graph(graph);
    };
    const auto rejected = [&](unsigned slot, unsigned offset, unsigned size) {
        return !record(slot, offset, size) && graph.diagnostics().failedPassIndex == pass &&
               graph.diagnostics().recordedPassCount == 0 && graph.diagnostics().executedPassCount == 0;
    };
    return rejected(2, 0, 256) && rejected(3, 16, 256) && rejected(3, 512, 256) &&
           rejected(3, 0, 512) && rejected(3, 0xffffff00u, 256) && record(3, 256, 256);
}

bool check_graph_hazards() {
    using namespace shinkou::render;
    RenderGraph graph;
    const TextureDesc target{32, 32, 1, 1, "rgba8", true, false, {}};
    const auto a = graph.create_texture(target);
    const auto b = graph.create_texture(target);
    const ResourceAccess readA{a, ResourceUsage::ShaderRead}, readB{b, ResourceUsage::ShaderRead};
    const ResourceAccess writeA{a, ResourceUsage::ColorAttachment0};
    const ResourceAccess writeB{b, ResourceUsage::ColorAttachment1};
    graph.add_pass("initial", {writeA, writeB}, {});
    graph.add_pass("read_both", {readA, readB}, {}, RenderQueue::Compute);
    graph.add_pass("read_a", {readA}, {});
    graph.add_pass("read_b", {readB}, {}, RenderQueue::Compute);
    graph.add_pass("overwrite", {writeB, writeA}, {});
    graph.add_pass("read_new", {readB, readA}, {});
    graph.add_pass("overwrite_again", {writeA, writeB}, {});
    // An explicit edge can duplicate an implicit edge other than the last one.
    if (!graph.add_dependency(0, 1))
        return false;
    const std::vector<CommandRecordingDependency> expected{
        {0, 1}, {0, 2}, {0, 3}, {0, 4}, {1, 4}, {2, 4}, {3, 4}, {4, 5}, {4, 6}, {5, 6}};
    for (int repeat = 0; repeat < 2; ++repeat) {
        if (!graph.compile())
            return false;
        const auto plan = RenderGraphScheduler{}.build(graph);
        if (!plan.valid || plan.dependencies.size() != expected.size())
            return false;
        for (std::size_t i = 0; i < expected.size(); ++i)
            if (plan.dependencies[i].producerPass != expected[i].producerPass ||
                plan.dependencies[i].consumerPass != expected[i].consumerPass)
                return false;
    }
    graph.add_pass("gap", {writeB}, {});
    std::string error;
    if (graph.compile(&error) || error.find("sparse color attachment") == std::string::npos)
        return false;

    return true;
}

bool check_vertex_stream(shinkou::render::Renderer &renderer) {
    using namespace shinkou::render;
    BufferDesc desc{96, 16, true, false, std::vector<std::uint8_t>(96, 7)};
    const auto handle = renderer.create_buffer(desc);
    if (!handle || !renderer.initialize())
        return false;
    BufferUpdate data{handle, 0, desc.initialData};
    for (unsigned i = 0; i < 6; ++i) {
        if (i == 2 && !renderer.resize(160, 96))
            return false;
        if (i == 4 && !renderer.recover())
            return false;
        const auto *current = renderer.resource_description(handle);
        if (!current ||
            std::get<BufferDesc>(*current).initialData != desc.initialData ||
            !renderer.update_buffer({handle, 1, {5}}))
            return false;
        desc.initialData[1] = 5;
        data.data[0] = static_cast<std::uint8_t>(i);
        data.data[1] = 7;
        if (!renderer.update_buffer_and_swap(data) || data.data != desc.initialData)
            return false;
        desc.initialData[0] = static_cast<std::uint8_t>(i);
        desc.initialData[1] = 7;
        renderer.begin_graph();
        renderer.graph().import_resource(handle, desc);
        renderer.graph().add_pass("stream", {{handle, ResourceUsage::VertexBuffer}}, {});
        renderer.submit();
        if (!renderer.last_error().empty())
            return false;
    }
    renderer.wait_idle();
    return true;
}

bool check_buffer_exchange() {
    using namespace shinkou::render;
    using Bytes = std::vector<std::uint8_t>;
    Renderer renderer(BackendApi::Null);
    BufferDesc desc{64, 16, true, false, Bytes(64, 7)};
    const auto handle = renderer.create_buffer(desc);
    desc.retainCpuCopy = false;
    const auto unretained = renderer.create_buffer(desc);
    const auto empty = renderer.create_buffer({64, 16, true, false, {}});
    if (!handle || !unretained || !empty)
        return false;
    const auto mirror = [&](ResourceHandle h) -> const Bytes & {
        return std::get<BufferDesc>(*renderer.resource_description(h)).initialData;
    };
    // Stage before device initialization, then exchange again on a live backend.
    BufferUpdate frame{handle, 0, Bytes(64, 9)};
    const auto *original = mirror(handle).data();
    const auto *replacement = frame.data.data();
    if (!renderer.update_buffer_and_swap(frame) || frame.data.data() != original ||
        mirror(handle).data() != replacement || frame.data != desc.initialData ||
        !renderer.initialize() || mirror(handle) != Bytes(64, 9))
        return false;

    const auto rejects = [&](BufferUpdate invalid) {
        const auto *before = invalid.data.data();
        const auto copy = invalid.data;
        return !renderer.update_buffer_and_swap(invalid) && invalid.data.data() == before &&
               invalid.data == copy && mirror(handle).data() == replacement;
    };
    if (!rejects({handle, 0, Bytes(63)}) || !rejects({handle, 1, Bytes(63)}) ||
        !rejects({{handle.id, ResourceKind::Texture2D}, 0, Bytes(64)}) ||
        !rejects({unretained, 0, Bytes(64)}) || !rejects({empty, 0, Bytes(64)}) ||
        mirror(unretained) != desc.initialData || !mirror(empty).empty())
        return false;

    // The original partial upload path must keep the caller's storage and patch
    // the new recovery image rather than the vector returned to the streamer.
    BufferUpdate patch{handle, 16, {2, 3}};
    const auto *patchStorage = patch.data.data();
    if (!renderer.update_buffer(patch) || patch.data.data() != patchStorage ||
        patch.data != Bytes{2, 3} || frame.data != desc.initialData)
        return false;
    Bytes patched(64, 9);
    patched[16] = 2;
    patched[17] = 3;
    frame.data[0] = 5;
    if (!renderer.update_buffer_and_swap(frame) || frame.data.data() != replacement ||
        frame.data != patched || mirror(handle).data() != original || !renderer.recover())
        return false;
    desc.initialData[0] = 5;
    return mirror(handle) == desc.initialData;
}

int benchmark_buffer_exchange() {
    using namespace shinkou::render;
    Renderer renderer(BackendApi::Null);
    if (!renderer.initialize())
        return 1;
    // Isolate the CPU recovery copy from vertex generation and driver costs.
    constexpr std::size_t size = 65156 * 32, repeats = 240;
    const auto handle = renderer.create_buffer({size, 32, true, false, std::vector<std::uint8_t>(size)});
    BufferUpdate frame{handle, 0, std::vector<std::uint8_t>(size)};
    for (bool exchange : {false, true}) {
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < repeats; ++i) {
            frame.data.front() = static_cast<std::uint8_t>(i);
            if (!(exchange ? renderer.update_buffer_and_swap(frame) : renderer.update_buffer(frame)))
                return 1;
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (std::get<BufferDesc>(*renderer.resource_description(handle)).initialData.front() != repeats - 1)
            return 1;
        std::cout << "Null backend " << (exchange ? "swap" : "copy") << ", " << size
                  << " bytes x " << repeats << ", "
                  << std::chrono::duration<double, std::micro>(elapsed).count() / repeats
                  << " us/update\n";
    }
    return 0;
}

bool check_mesh_snapshots() {
    using namespace shinkou::render;
    Renderer renderer(BackendApi::Null);
    if (!renderer.initialize())
        return false;
    const auto vertices = renderer.create_buffer({96, 32, true, false, std::vector<std::uint8_t>(96)});
    const auto indices = renderer.create_buffer({6, 2, false, true, {0, 0, 1, 0, 2, 0}});
    const auto pipeline = renderer.create_pipeline({"shared", 1, 2, 0, true, true, false, true});
    const auto texture = renderer.create_texture({8, 8, 1, 1, "rgba8"});
    const auto replacement = renderer.create_texture({4, 4, 1, 1, "rgba8"});
    const auto a = renderer.create_material({"a", pipeline, {{"albedo", texture}}});
    const auto b = renderer.create_material({"b", pipeline, {}});
    if (!vertices || !indices || !a || !b || !replacement)
        return false;
    shinkou::World world;
    for (auto surface : {a, b, a, a}) {
        const auto entity = world.ecs().create();
        world.ecs().emplace<TransformComponent>(entity, TransformComponent{});
        world.ecs().emplace<MeshRendererComponent>(entity,
            MeshRendererComponent{vertices, indices, surface, 3});
    }
    RenderScene scene;
    scene.extract(world, renderer);
    if (scene.meshes().size() != 4)
        return false;
    const auto &first = scene.meshes().front();
    if (!first.vertexDescription || first.vertexDescription->size != 96 ||
        !first.vertexDescription->initialData.empty() || !first.indexDescription ||
        first.indexDescription->stride != 2 || !first.indexDescription->initialData.empty())
        return false;
    for (const auto &item : scene.meshes()) {
        const bool sameMaterial = item.material.id == first.material.id;
        if (item.vertexDescription != first.vertexDescription ||
            item.indexDescription != first.indexDescription || !item.materialDescription ||
            sameMaterial != (item.materialDescription == first.materialDescription))
            return false;
    }
    const auto frozen = scene;
    if (!renderer.update_material_binding(a, {"albedo", replacement}))
        return false;
    scene.extract(world, renderer);
    if (scene.meshes().size() != frozen.meshes().size())
        return false;
    for (std::size_t i = 0; i < frozen.meshes().size(); ++i) {
        const auto &old = frozen.meshes()[i];
        const auto &updated = scene.meshes()[i];
        if (old.material.id == a.id &&
            (old.materialDescription->bindings.at(0).resource.id != texture.id ||
             updated.materialDescription->bindings.at(0).resource.id != replacement.id))
            return false;
    }
    // No external copy of the current metadata. Stable frames can reuse these
    // allocations, and unloaded meshes must not stay in the pool forever.
    std::weak_ptr<const MaterialDesc> cached = scene.meshes().front().materialDescription;
    scene.extract(world, renderer);
    if (scene.meshes().empty() || cached.lock() != scene.meshes().front().materialDescription)
        return false;
    shinkou::World empty;
    scene.extract(empty, renderer);
    scene.extract(empty, renderer);
    return scene.meshes().empty() && cached.expired();
}

int benchmark_scene_extract() {
    using namespace shinkou::render;
    Renderer renderer(BackendApi::Null);
    if (!renderer.initialize())
        return 1;
    const auto vertices = renderer.create_buffer({64, 12, true, false, {}});
    const auto indices = renderer.create_buffer({12, 4, false, true, {}});
    const auto pipeline = renderer.create_pipeline({"extract", 1, 2, 0, true, true, false, true});
    const auto material = renderer.create_material({"extract", pipeline, {}, false});
    if (!vertices || !indices || !material)
        return 1;
    shinkou::World world;
    constexpr unsigned count = 4096, repeats = 8;
    for (unsigned i = 0; i < count; ++i) {
        const auto entity = world.ecs().create();
        TransformComponent transform;
        transform.local.position = {(i & 1u) ? 20.0f : 0.0f, static_cast<float>(i % 8), 4.0f};
        world.ecs().emplace<TransformComponent>(entity, transform);
        world.ecs().emplace<MeshRendererComponent>(
            entity, MeshRendererComponent{vertices, indices, material, 3});
    }
    CameraComponent camera;
    camera.orthographic = true;
    camera.orthographicSize = 16;
    const auto view = make_render_view(camera, {}, 1);
    RenderScene scene;
    scene.extract(world, renderer, 1, &view);
    unsigned visible = 0;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < repeats; ++i) {
        scene.extract(world, renderer, 1, &view);
        visible += static_cast<unsigned>(scene.meshes().size());
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
    std::cout << "RenderScene::extract " << count << " meshes x " << repeats << ", "
              << count * repeats / seconds.count() / 1e6 << " Mmeshes/s, visible checksum "
              << visible << ", " << sizeof(MeshRenderItem) << " bytes per mesh item\n";
    return visible == count * repeats / 2 ? 0 : 1;
}

bool check_scene_culling(const shinkou::render::Renderer &renderer,
                         shinkou::render::MeshRendererComponent mesh) {
    using namespace shinkou::render;
    namespace math = shinkou::math;
    shinkou::World world;
    const auto entity = world.ecs().create();
    world.ecs().emplace<TransformComponent>(entity, TransformComponent{});
    world.ecs().emplace<shinkou::ecs::LocalToWorld>(entity, shinkou::ecs::LocalToWorld{});
    world.ecs().emplace<MeshRendererComponent>(entity, mesh);
    RenderScene scene;
    CameraComponent camera;
    camera.nearPlane = 1;
    camera.farPlane = 10;
    camera.verticalFieldOfView = math::Pi * 0.5f;
    auto view = make_render_view(camera, {}, 1);
    const auto check = [&](math::Mat4 model, float radius, bool expected, math::Vec3 center = {}) {
        world.ecs().try_get<shinkou::ecs::LocalToWorld>(entity)->matrix = model;
        auto &bounds = *world.ecs().try_get<MeshRendererComponent>(entity);
        bounds.boundsCenter = center;
        bounds.boundsRadius = radius;
        scene.extract(world, renderer, 1, &view);
        if (!(radius > 0) || !math::IsFinite(radius) || !math::IsFinite(center.x)) {
            if (scene.meshes().empty() || scene.meshes().front().boundsRadius != 0 ||
                !math::IsFinite(scene.meshes().front().boundsCenter.x))
                return false;
        }
        return scene.meshes().size() == (expected ? 1u : 0u) &&
               scene.stats().culledMeshes == (expected ? 0u : 1u) &&
               scene.shadow_meshes().size() == 1;
    };
    // A corner near the far plane, an offset center, and a sphere spanning the camera.
    if (!check(math::Translation({9, 9, 9.5f}), .1f, true) ||
        !check(math::Translation({50, 0, 3}), .1f, true, {-50, 0, 0}) ||
        !check(math::Translation({0, 0, -.5f}), 2, true) ||
        !check(math::Translation({0, 0, .8f}), .1f, false) ||
        !check(math::Translation({0, 0, 11}), .1f, false) ||
        !check(math::Translation({0, 0, 11}) * math::Scale({1, 1, -3}), .5f, true))
        return false;
    camera.orthographic = true;
    camera.orthographicSize = 4;
    view = make_render_view(camera, {}, 2);
    auto shear = math::Translation({5.2f, 0, 3});
    shear(0, 1) = 1;
    shear(0, 2) = 1;
    const auto outside = math::Translation({5, 0, 3});
    if (!check(shear, .75f, true) || !check(outside, 1, true) ||
        !check(outside * math::Scale({.5f, 20, 1}), 1, false) ||
        !check(outside, -1, true) || !check(outside, 0, true) ||
        !check(outside, std::numeric_limits<float>::quiet_NaN(), true) ||
        !check(outside, 1, true, {std::numeric_limits<float>::infinity(), 0, 0}))
        return false;
    math::Transform pose;
    pose.rotation = math::FromAxisAngle({0, 1, 0}, math::Pi * .5f);
    view = make_render_view(camera, pose, 2);
    return check(math::Translation({4, 0, 0}), .1f, true) &&
           check(math::Translation({-4, 0, 0}), .1f, false);
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && std::strcmp(argv[1], "--bench-buffer-swap") == 0)
        return benchmark_buffer_exchange();
    if (argc == 2 && std::strcmp(argv[1], "--bench-scene-extract") == 0)
        return benchmark_scene_extract();
    if (argc == 2 && std::strcmp(argv[1], "--dx11-stream") == 0) {
        using namespace shinkou::render;
        shinkou::platform::Window window;
        if (!window.create({"DX11 vertex stream test", 128, 96, false, false, false}))
            return 77;
        Renderer native(BackendApi::DirectX11, {window.native_handle(), 128, 96, true});
        if (!check_vertex_stream(native)) {
            std::cerr << "DX11 stream or swapchain failure: " << native.last_error() << '\n';
            return 134;
        }
        return 0;
    }
    shinkou::render::Renderer streamRenderer(shinkou::render::BackendApi::Null);
    if (!check_mesh_snapshots()) {
        std::cerr << "shared mesh metadata or snapshot lifetime failed\n";
        return 143;
    }
    if (!check_vertex_stream(streamRenderer)) {
        std::cerr << "vertex stream replacement or recovery failed\n";
        return 134;
    }
    if (!check_graph_hazards()) {
        std::cerr << "render graph access ordering failed\n";
        return 133;
    }
    if (!check_graph_recording(streamRenderer)) {
        std::cerr << "render graph descriptor transfer or mixed command recording failed\n";
        return 135;
    }
    if (!check_recording_failure(streamRenderer)) {
        std::cerr << "render graph recording failure attribution or retry failed\n";
        return 136;
    }
    if (!check_compact_recording(streamRenderer) || !check_large_pass(streamRenderer)) {
        std::cerr << "render graph replay order, wide access validation or write tracking failed\n";
        return 144;
    }
    if (!check_object_page_bounds(streamRenderer)) {
        std::cerr << "object page validation or retry failed\n";
        return 137;
    }
    if (argc == 2 && std::strcmp(argv[1], "--cpu-replay") == 0)
        return 0;
    if (!check_buffer_exchange()) {
        std::cerr << "streamed buffer exchange or CPU copy recovery failed\n";
        return 131;
    }
    {
        shinkou::render::BufferDesc source{4096,16,true,false,std::vector<std::uint8_t>(4096,7)};
        source.structuredBuffer=true;source.storageBuffer=true;source.uniformBuffer=true;
        shinkou::render::RenderGraph imports;
        const shinkou::render::ResourceHandle buffer{0x40000001,shinkou::render::ResourceKind::Buffer};
        imports.import_resource(buffer,source);
        const auto& metadata=std::get<shinkou::render::BufferDesc>(imports.resources().front().description);
        if (!metadata.initialData.empty() || source.initialData.size()!=4096 || metadata.size!=source.size ||
            metadata.stride!=16 || !metadata.vertexBuffer || !metadata.structuredBuffer || !metadata.storageBuffer || !metadata.uniformBuffer) {
            std::cerr<<"External imports copied creation payloads or lost buffer metadata\n";return 80;
        }
    }
    shinkou::math::Transform transform;
    transform.position = {3.0f, 4.0f, 5.0f};
    transform.scale = {2.0f, 2.0f, 2.0f};
    const auto transformedOrigin = shinkou::math::TransformPoint(shinkou::math::TransformMatrix(transform), {});
    if (transformedOrigin.x != 3.0f || transformedOrigin.y != 4.0f || transformedOrigin.z != 5.0f) {
        std::cerr << "transform matrix conversion failed\n";
        return 14;
    }
    const auto projection = shinkou::math::Perspective(shinkou::math::Pi / 3.0f, 16.0f / 9.0f, 0.1f, 100.0f);
    if (projection.m[0] <= 0.0f || projection.m[5] <= 0.0f || projection.m[11] != 1.0f) {
        std::cerr << "perspective matrix construction failed\n";
        return 15;
    }

    struct Position { int value{0}; };
    struct Velocity { int value{0}; };
    shinkou::ecs::Registry registry;
    const auto moving = registry.create();
    const auto staticEntity = registry.create();
    registry.emplace<Position>(moving, Position{1});
    registry.emplace<Velocity>(moving, Velocity{2});
    registry.emplace<Position>(staticEntity, Position{4});
    if (!registry.has<Position>(moving) || registry.has<Velocity>(staticEntity) ||
        registry.get<Position>(moving).value != 1) {
        std::cerr << "ECS component access failed\n";
        return 12;
    }
    registry.emplace_or_replace<Position>(moving, Position{3});
    int queryCount = 0;
    registry.each<Position, Velocity>([&](shinkou::Entity, Position& position, Velocity& velocity) {
        position.value += velocity.value;
        ++queryCount;
    });
    if (queryCount != 1 || registry.get<Position>(moving).value != 5) {
        std::cerr << "ECS multi-component query failed\n";
        return 13;
    }

    shinkou::render::RenderGraph graph;
    const auto texture = graph.create_texture({64, 64, 1, 1, "rgba8", true});
    shinkou::render::RenderGraph implicitMipGraph;
    const auto implicitMipTexture = implicitMipGraph.create_texture({32, 16, 1, 0, "rgba8", true});
    if (!implicitMipTexture || std::get<shinkou::render::TextureDesc>(implicitMipGraph.resources().back().description).mipLevels != 6) {
        std::cerr << "zero mip count was not normalized by the render graph\n";
        return 108;
    }
    if (implicitMipGraph.create_texture({4, 4, 1, 4, "rgba8"}) ||
        implicitMipGraph.create_depth_stencil({4, 4, 1, 4, "d24s8"})) {
        std::cerr << "render graph accepted an invalid texture mip count\n";
        return 112;
    }
    graph.add_pass("producer", {}, {texture}, [](auto&, const auto&) {});
    graph.add_pass("consumer", {texture}, {}, [](auto&, const auto&) {});
    std::string error;
    if (!graph.compile(&error)) {
        std::cerr << "unexpected graph error: " << error << '\n';
        return 1;
    }
    if (graph.execution_order().size() != 2 || graph.execution_order()[0] != 0 || graph.execution_order()[1] != 1) {
        std::cerr << "write-after-read dependency was not scheduled" << '\n';
        return 2;
    }

    shinkou::render::RenderGraph invalid;
    invalid.add_pass("invalid", {{shinkou::render::ResourceHandle{999, shinkou::render::ResourceKind::Buffer}, shinkou::render::ResourceUsage::ShaderRead}}, [](auto&, const auto&) {});
    if (invalid.compile(&error) || error.find("unknown resource") == std::string::npos) {
        std::cerr << "unknown resource was not diagnosed" << '\n';
        return 3;
    }
    if (invalid.diagnostics().lastError.find("unknown resource") == std::string::npos) {
        std::cerr << "render graph diagnostic error was not retained" << '\n';
        return 24;
    }
    shinkou::render::RenderGraph wrongKind;
    const auto wrongKindTexture = wrongKind.create_texture({16, 16, 1, 1, "rgba8", true, false, {}});
    wrongKind.add_pass("wrong_kind", {shinkou::render::ResourceAccess{
        {wrongKindTexture.id, shinkou::render::ResourceKind::Buffer},
        shinkou::render::ResourceUsage::ShaderRead}}, [](auto&, const auto&) {});
    if (wrongKind.compile(&error) || error.find("wrong resource kind") == std::string::npos) {
        std::cerr << "resource kind mismatch was not diagnosed\n";
        return 87;
    }
    shinkou::render::RenderGraph importValidation;
    const shinkou::render::ResourceHandle importedBuffer{0x80000000u, shinkou::render::ResourceKind::Buffer};
    importValidation.import_resource(importedBuffer, shinkou::render::TextureDesc{16, 16, 1, 1, "rgba8", false, false, {}});
    if (importValidation.contains_resource(importedBuffer)) return 88;
    const auto invalidDepth = importValidation.create_depth_stencil({0, 16, 1, 1, "d24s8"});
    if (invalidDepth) return 89;
    const auto ownedTexture = importValidation.create_texture({8, 8, 1, 1, "rgba8", true, false, {}});
    importValidation.import_texture(ownedTexture, {16, 16, 1, 1, "rgba8", true, false, {}});
    if (!ownedTexture || importValidation.is_external_resource(ownedTexture) ||
        std::get<shinkou::render::TextureDesc>(importValidation.resources().back().description).width != 8) return 90;
    shinkou::render::RenderGraph invalidUsage;
    const auto invalidTexture = invalidUsage.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
    invalidUsage.add_pass("invalid_usage", {{invalidTexture, shinkou::render::ResourceUsage::VertexBuffer}},
        [](auto&, const auto&) {});
    if (invalidUsage.compile(&error) || error.find("incompatible usage") == std::string::npos) {
        std::cerr << "incompatible resource usage was not diagnosed\n";
        return 25;
    }
    shinkou::render::RenderGraph capabilityValidation;
    const auto nonTargetTexture = capabilityValidation.create_texture({16, 16, 1, 1, "rgba8", false, false, {}});
    capabilityValidation.add_pass("missing_target_capability", {{nonTargetTexture, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {});
    if (capabilityValidation.compile(&error) || error.find("renderTarget capability") == std::string::npos) {
        std::cerr << "render-target capability mismatch was not diagnosed\n";
        return 102;
    }
    shinkou::render::RenderGraph storageValidation;
    const auto nonStorageTexture = storageValidation.create_texture({16, 16, 1, 1, "rgba8", false, false, {}});
    storageValidation.add_pass("missing_storage_capability", {{nonStorageTexture, shinkou::render::ResourceUsage::StorageWrite}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Compute);
    if (storageValidation.compile(&error) || error.find("storage capability") == std::string::npos) {
        std::cerr << "storage capability mismatch was not diagnosed\n";
        return 103;
    }
    shinkou::render::RenderGraph duplicateAccess;
    const auto duplicateTexture = duplicateAccess.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
    duplicateAccess.add_pass("duplicate_access", {
        {duplicateTexture, shinkou::render::ResourceUsage::ShaderRead},
        {duplicateTexture, shinkou::render::ResourceUsage::ColorAttachment}}, [](auto&, const auto&) {});
    if (duplicateAccess.compile(&error) || error.find("more than once") == std::string::npos) {
        std::cerr << "duplicate resource access was not diagnosed\n";
        return 26;
    }
    shinkou::render::RenderGraph queueGraph;
    const auto queueBuffer = queueGraph.create_buffer({256, 16, false, false, {}});
    queueGraph.add_pass("copy_upload", {{queueBuffer, shinkou::render::ResourceUsage::CopyDestination}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Copy);
    queueGraph.add_pass("compute_read", {{queueBuffer, shinkou::render::ResourceUsage::StorageRead}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Compute);
    if (!queueGraph.compile(&error) || queueGraph.diagnostics().copyPassCount != 1 ||
        queueGraph.diagnostics().computePassCount != 1 || queueGraph.diagnostics().crossQueueDependencyCount != 1 ||
        queueGraph.queue_dependencies().size() != 1 || queueGraph.queue_batches().size() != 2 ||
        queueGraph.queue_batches()[1].waitBatches.size() != 1 || queueGraph.queue_batches()[1].waitBatches[0] != 0) {
        std::cerr << "render queue scheduling metadata was not compiled\n";
        return 27;
    }
    auto queueBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Null);
    queueBackend->initialize({});
    queueGraph.execute(*queueBackend, &error);
    if (queueBackend->stats().queueSubmissions != queueGraph.queue_batches().size()) {
        std::cerr << "render queue batch execution boundaries were not honored\n";
        return 55;
    }
    shinkou::render::RenderGraph computeOnlyGraph;
    const auto computeOnlyBuffer = computeOnlyGraph.create_buffer({256, 16, false, false, {}, false, false, true});
    computeOnlyGraph.add_pass("compute_only", {{computeOnlyBuffer, shinkou::render::ResourceUsage::StorageWrite}},
        [](auto& backend, const auto&) { backend.dispatch({1, 1, 1}); }, shinkou::render::RenderQueue::Compute);
    if (!computeOnlyGraph.compile(&error) || computeOnlyGraph.queue_batches().size() != 1 ||
        computeOnlyGraph.queue_batches().front().queue != shinkou::render::RenderQueue::Compute) {
        std::cerr << "compute-only render graph scheduling metadata was not compiled\n";
        return 64;
    }
    auto computeOnlyBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Null);
    computeOnlyBackend->initialize({});
    computeOnlyGraph.execute(*computeOnlyBackend, &error);
    if (computeOnlyBackend->stats().queueSubmissions != 1 || computeOnlyBackend->stats().dispatchCalls != 1) {
        std::cerr << "compute-only render graph execution contract failed\n";
        return 65;
    }
    shinkou::render::RenderGraph cullGraph;
    const auto cullTexture = cullGraph.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
    cullGraph.add_pass("dead_pass", {{cullTexture, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Graphics, false);
    if (!cullGraph.compile(&error) || cullGraph.diagnostics().culledPassCount != 1 ||
        cullGraph.diagnostics().physicalTextureCount != 0 || !cullGraph.execution_order().empty()) {
        std::cerr << "unused render pass was not culled\n";
        return 28;
    }
    {
        using namespace shinkou::render;
        auto probe = create_backend(BackendApi::Null);
        if (!probe || !probe->initialize({})) return 113;
        cullGraph.execute(*probe, &error);
        if (!error.empty() || probe->stats().resourceCreates || probe->stats().resourceDestroys) {
            std::cerr << "culled resources reached the backend\n";
            return 114;
        }

        // The graph references the material directly and its bindings indirectly.
        // Copying a compiled candidate and resetting the source must leave its
        // resource index and non-insertion-order dependencies intact.
        const auto a = cullGraph.create_texture({});
        const auto b = cullGraph.create_texture({});
        const auto sampler = cullGraph.create_sampler({});
        const auto shader = cullGraph.create_shader({});
        const auto pipeline = cullGraph.create_pipeline({"indexed", shader.id});
        const auto material = cullGraph.create_material(
            {"indexed", pipeline, {{"images", a, DescriptorType::Texture, 0, 0, 2, false, {a, b}},
                                   {"sampler", sampler, DescriptorType::Sampler, 1}}});
        const auto sink = cullGraph.add_pass("sink", {{material, ResourceUsage::ShaderRead}}, {});
        const auto middle = cullGraph.add_pass("middle", std::vector<ResourceAccess>{}, {},
                                               RenderQueue::Compute, false);
        const auto start = cullGraph.add_pass("start", std::vector<ResourceAccess>{}, {},
                                              RenderQueue::Graphics, false);
        if (!cullGraph.add_dependency(start, middle) || !cullGraph.add_dependency(middle, sink) ||
            !cullGraph.compile(&error)) return 115;
        auto candidate = cullGraph;
        cullGraph.reset();
        const auto recording = RenderGraphScheduler{}.build(candidate);
        if (!recording.valid || recording.levels.size() != 3 ||
            recording.submissionOrder != std::vector<std::size_t>{start, middle, sink} ||
            recording.dependencies.size() != 2 || candidate.queue_dependencies().size() != 2 ||
            cullGraph.contains_resource(material) || !candidate.contains_resource(material) ||
            candidate.contains_resource({material.id, ResourceKind::Buffer}) ||
            candidate.diagnostics().physicalTextureCount != 2) {
            std::cerr << "compiled graph copy lost live resources or dependencies\n";
            return 116;
        }
        candidate.execute(*probe, &error);
        if (!error.empty() || probe->stats().resourceCreates != 6 ||
            probe->stats().resourceDestroys != 6) {
            std::cerr << "incorrect transient descriptor dependency lifetime\n";
            return 117;
        }
        candidate.execute(*probe, nullptr, [](auto &) { throw 1; });
        if (!candidate.diagnostics().executionFailed || candidate.diagnostics().lastError.empty() ||
            probe->stats().resourceCreates != 12 || probe->stats().resourceDestroys != 12) {
            std::cerr << "presentation callback failure leaked live transients\n";
            return 122;
        }
        candidate.create_buffer({16});
        if (RenderGraphScheduler{}.build(candidate).valid) {
            std::cerr << "scheduler accepted a stale compiled graph\n";
            return 118;
        }
    }
    {
        using namespace shinkou::render;
        struct FailedAliasBackend final : IRenderBackend {
            std::vector<std::uint32_t> retired;
            unsigned aliases{0};
            bool reused{false};
            RenderCapabilities capabilities() const noexcept override { return {}; }
            bool initialize(const RenderBackendConfig &) override { return true; }
            bool create_resource(ResourceHandle, const ResourceDesc &) override { return true; }
            bool alias_resource(ResourceHandle, ResourceHandle) override { return ++aliases == 1; }
            void retire_transient_resource(ResourceHandle handle, bool reusable) override {
                retired.push_back(handle.id);
                reused |= reusable;
            }
            void destroy_resource(ResourceHandle) override {}
            void begin_frame() override {}
            void execute(const RenderPassContext &) override {}
            void bind_pipeline(std::string_view) override {}
            void bind_pipeline(ResourceHandle) override {}
            void draw_sprite(const SpriteDraw &) override {}
            void draw_mesh(const MeshDraw &) override {}
            void end_frame() override {}
            RenderStats stats() const noexcept override { return {}; }
        } probe;
        RenderGraph partial;
        const auto target = partial.create_texture({4, 4, 1, 1, "rgba8", true});
        const auto alias = partial.create_texture({4, 4, 1, 1, "rgba8", true});
        const auto failed = partial.create_texture({4, 4, 1, 1, "rgba8", true});
        for (const auto handle : {target, alias, failed})
            partial.add_pass("clear", {{handle, ResourceUsage::ColorAttachment}}, {});
        partial.execute(probe);
        if (!partial.diagnostics().executionFailed || probe.aliases != 2 || probe.reused ||
            probe.retired != std::vector<std::uint32_t>{alias.id, target.id}) {
            std::cerr << "failed alias creation did not roll back only the created prefix\n";
            return 119;
        }
    }
    {
        using namespace shinkou::render;
        auto backend = create_backend(BackendApi::Null);
        if (!backend || !backend->initialize({})) return 138;
        BufferDesc buffer;
        buffer.size = 384;
        buffer.stride = 8;
        buffer.structuredBuffer = true;
        unsigned calls = 0;
        const auto create = [&](auto &device, ResourceHandle handle, const auto &desc) {
            ++calls;
            return device.create_resource(handle, desc);
        };
        RenderGraph views;
        const auto dead = views.create_buffer_view(buffer, create);
        const auto live = views.create_buffer_view(buffer, create);
        const auto ordinary = views.create_buffer(buffer);
        views.add_pass("unused", {{dead, ResourceUsage::ShaderRead}}, {}, RenderQueue::Graphics, false);
        views.add_pass("view", {{live, ResourceUsage::ShaderRead}}, {});
        views.add_pass("ordinary", {{ordinary, ResourceUsage::ShaderRead}}, {});
        views.execute(*backend);
        if (views.diagnostics().executionFailed || calls != 1 || views.alias_plan().aliasCount ||
            backend->stats().resourceCreates != 2 || backend->stats().resourceDestroys != 2)
            return 139;
        for (bool compute : {true, false}) {
            RenderGraph invalid;
            const auto view = invalid.create_buffer_view(buffer, create);
            invalid.add_pass("wrong_access",
                             {{view, compute ? ResourceUsage::ShaderRead : ResourceUsage::CopyDestination}},
                             {}, compute ? RenderQueue::Compute : RenderQueue::Graphics);
            if (invalid.compile()) return 140;
        }
        const auto broken = views.create_buffer_view(buffer, [](auto &, auto, const auto &) -> bool {
            throw std::runtime_error("missing producer");
        });
        views.add_pass("failed_view", {{broken, ResourceUsage::ShaderRead}}, {});
        views.execute(*backend);
        if (!views.diagnostics().executionFailed || calls != 2 ||
            views.diagnostics().lastError.find("missing producer") == std::string::npos ||
            backend->stats().resourceDestroys != 4)
            return 141;
    }
    shinkou::render::RenderGraph dependencyCullGraph;
    const auto dependencyIntermediate = dependencyCullGraph.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
    const auto dependencyOutput = dependencyCullGraph.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
    dependencyCullGraph.add_pass("dependency_producer", {{dependencyIntermediate, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Graphics, false);
    dependencyCullGraph.add_pass("dependency_consumer", {
        {dependencyIntermediate, shinkou::render::ResourceUsage::ShaderRead},
        {dependencyOutput, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Graphics, true);
    if (!dependencyCullGraph.compile(&error) || dependencyCullGraph.diagnostics().culledPassCount != 0 ||
        dependencyCullGraph.execution_order().size() != 2) {
        std::cerr << "live pass dependency was incorrectly culled\n";
        return 29;
    }
    shinkou::render::RenderGraph indirectGraph;
    const auto indirectArgs = indirectGraph.create_buffer({sizeof(std::uint32_t) * 5, sizeof(std::uint32_t) * 5,
        false, false, {}, true});
    const auto indirectVertex = indirectGraph.create_buffer({64, 16, true, false, {}});
    const auto indirectIndex = indirectGraph.create_buffer({64, sizeof(std::uint32_t), false, true, {}});
    indirectGraph.add_pass("indirect_draw", {
        {indirectArgs, shinkou::render::ResourceUsage::IndirectArguments},
        {indirectVertex, shinkou::render::ResourceUsage::VertexBuffer},
        {indirectIndex, shinkou::render::ResourceUsage::IndexBuffer}}, [indirectVertex, indirectIndex, indirectArgs](auto& backend, const auto&) {
            backend.draw_mesh_indirect({indirectVertex, indirectIndex, indirectArgs, 1});
        });
    if (!indirectGraph.compile(&error) || indirectGraph.diagnostics().plannedTransitionCount != 3) {
        std::cerr << "indirect draw resource plan was not compiled\n";
        return 34;
    }

    shinkou::render::RenderGraph uniformAliasGraph;
    const auto uniformBuffer = uniformAliasGraph.create_buffer({256, 16, false, false, {}, false, false, false, true, true});
    const auto ordinaryBuffer = uniformAliasGraph.create_buffer({256, 16, false, false, {}, false, false, false, true, false});
    uniformAliasGraph.add_pass("uniform_write", {{uniformBuffer, shinkou::render::ResourceUsage::UniformBuffer}},
        [](auto&, const auto&) {});
    uniformAliasGraph.add_pass("ordinary_write", {{ordinaryBuffer, shinkou::render::ResourceUsage::CopyDestination}},
        [](auto&, const auto&) {});
    if (!uniformAliasGraph.compile(&error) || uniformAliasGraph.alias_plan().aliasCount != 0) {
        std::cerr << "uniform and ordinary transient buffers were incorrectly aliased\n";
        return 109;
    }

    auto backend = shinkou::render::create_backend(shinkou::render::BackendApi::Null);
    if (!backend || !backend->initialize({})) return 4;
    graph.execute(*backend, &error);
    if (graph.pass_timings().size() != 2 || backend->stats().passes != 2 ||
        graph.diagnostics().passCount != 2 || graph.diagnostics().resourceCount != 1 ||
        graph.diagnostics().compileNanoseconds == 0 || graph.diagnostics().executeNanoseconds == 0 ||
        graph.diagnostics().plannedTransitionCount != 2 || graph.transitions().size() != 2 ||
        graph.pass_timings()[0].resourceWrites != 1 || graph.pass_timings()[1].resourceReads != 1) {
        std::cerr << "render pass diagnostics were not recorded" << '\n';
        return 5;
    }
    if (backend->stats().debugMarkers != 2) {
        std::cerr << "render pass debug markers were not recorded\n";
        return 53;
    }
    if (backend->stats().resourceDestroys == 0) {
        std::cerr << "transient render graph resources were not retired\n";
        return 63;
    }
    const shinkou::render::ResourceHandle directBuffer{0x51000001u, shinkou::render::ResourceKind::Buffer};
    if (!backend->create_resource(directBuffer, shinkou::render::BufferDesc{16}) ||
        backend->update_buffer({{directBuffer.id, shinkou::render::ResourceKind::Texture2D}, 0, {1, 2, 3, 4}}) ||
        backend->transition_resource({directBuffer.id, shinkou::render::ResourceKind::Texture2D}, shinkou::render::ResourceUsage::ShaderRead) ||
        backend->alias_resource({0x51000002u, shinkou::render::ResourceKind::Texture2D}, directBuffer)) {
        std::cerr << "direct backend resource kind contract failed\n";
        return 106;
    }
    backend->destroy_resource({directBuffer.id, shinkou::render::ResourceKind::Texture2D});
    if (!backend->transition_resource(directBuffer, shinkou::render::ResourceUsage::ShaderRead)) {
        std::cerr << "wrong-kind destroy corrupted the direct backend resource\n";
        return 107;
    }
    backend->destroy_resource(directBuffer);
    shinkou::render::RenderGraph mrtGraph;
    const auto mrt0 = mrtGraph.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
    const auto mrt1 = mrtGraph.create_texture({32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"});
    const auto mrtDepth = mrtGraph.create_depth_stencil({32, 32, 1, 1, "d24s8", false, false, {}});
    mrtGraph.add_pass("mrt", {{mrt0, shinkou::render::ResourceUsage::ColorAttachment0},
        {mrt1, shinkou::render::ResourceUsage::ColorAttachment1},
        {mrtDepth, shinkou::render::ResourceUsage::DepthStencil}}, [](auto&, const auto&) {});
    if (!mrtGraph.compile(&error) || mrtGraph.diagnostics().plannedTransitionCount != 3) {
        std::cerr << "MRT render graph contract failed\n";
        return 60;
    }

    auto shaderCompiler = shinkou::render::create_shader_compiler();
    shinkou::render::ShaderDesc hlsl;
    hlsl.name = "reflection_hlsl";
    hlsl.source = "Texture2D albedo : register(t3, space2); SamplerState linearSampler : register(s1);";
    const auto hlslReflection = shaderCompiler->compile(hlsl, shinkou::render::BackendApi::Null);
    if (!hlslReflection.valid || hlslReflection.bindings.size() != 2 ||
        hlslReflection.bindings[0].name != "albedo" || hlslReflection.bindings[0].slot != 3 ||
        hlslReflection.bindings[0].space != 2 || hlslReflection.bindings[0].type != "texture" ||
        hlslReflection.bindings[1].type != "sampler") {
        std::cerr << "HLSL shader reflection failed\n";
        return 7;
    }
    shinkou::render::ShaderDesc arrayReflection;
    arrayReflection.name = "reflection_array";
    arrayReflection.source = "Texture2D atlas[4] : register(t2, space1);";
    const auto arrayResult = shaderCompiler->compile(arrayReflection, shinkou::render::BackendApi::Null);
    if (!arrayResult.valid || arrayResult.bindings.size() != 1 || arrayResult.bindings[0].count != 4 || arrayResult.bindings[0].unbounded) {
        std::cerr << "fixed-size shader array reflection failed\n";
        return 63;
    }
    shinkou::render::ShaderDesc conflictReflection = hlsl;
    conflictReflection.name = "reflection_conflict";
    conflictReflection.source = "Texture2D first : register(t0); SamplerState second : register(t0);";
    const auto conflictResult = shaderCompiler->compile(conflictReflection, shinkou::render::BackendApi::Null);
    if (conflictResult.valid || conflictResult.layoutValid || conflictResult.diagnostics.empty()) {
        std::cerr << "conflicting shader layout was accepted\n";
        return 64;
    }
    const auto asyncReflection = shaderCompiler->compile_async(hlsl, shinkou::render::BackendApi::Null).get();
    if (!asyncReflection.valid || asyncReflection.bindings.size() != hlslReflection.bindings.size()) {
        std::cerr << "asynchronous shader compilation failed\n";
        return 56;
    }
    const auto cachedReflection = shaderCompiler->compile(hlsl, shinkou::render::BackendApi::Null);
    if (!cachedReflection.valid || !cachedReflection.cacheHit) {
        std::cerr << "shader disk or memory cache did not report a hit\n";
        return 78;
    }
    shinkou::render::ShaderDesc cullingReflection;
    cullingReflection.name = "gpu_culling_reflection";
    cullingReflection.stage = shinkou::render::ShaderStage::Compute;
    cullingReflection.source = "StructuredBuffer<InstanceData> instances : register(t0); RWStructuredBuffer<DrawArguments> arguments : register(u1);";
    const auto cullingShaderReflection = shaderCompiler->compile(cullingReflection, shinkou::render::BackendApi::Null);
    if (!cullingShaderReflection.valid || cullingShaderReflection.bindings.size() != 2 ||
        cullingShaderReflection.bindings[0].type != "structured_buffer" ||
        cullingShaderReflection.bindings[1].type != "storage_buffer") {
        std::cerr << "GPU culling shader reflection failed\n";
        return 50;
    }

    shinkou::render::ShaderDesc glsl;
    glsl.name = "reflection_glsl";
    glsl.source = "layout(set=4, binding=2) uniform sampler2D atlas[];";
    const auto glslReflection = shaderCompiler->compile(glsl, shinkou::render::BackendApi::Null);
    if (!glslReflection.valid || glslReflection.bindings.size() != 1 ||
        glslReflection.bindings[0].name != "atlas" || glslReflection.bindings[0].slot != 2 ||
        glslReflection.bindings[0].space != 4 || glslReflection.bindings[0].type != "texture") {
        std::cerr << "GLSL shader reflection failed\n";
        return 8;
    }

    std::vector<std::uint32_t> spirv = {0x07230203u, 0x00010000u, 0, 64, 0};
    const auto addInstruction = [&](std::uint16_t opcode, std::initializer_list<std::uint32_t> operands) {
        spirv.push_back((static_cast<std::uint32_t>(operands.size()) + 1u) << 16 | opcode);
        spirv.insert(spirv.end(), operands.begin(), operands.end());
    };
    addInstruction(71, {20, 33, 0});
    addInstruction(71, {20, 34, 2});
    addInstruction(25, {30});
    addInstruction(27, {31, 30});
    addInstruction(29, {32, 31});
    addInstruction(32, {40, 0, 32});
    addInstruction(59, {40, 20, 0});
    const std::string spirvName = "atlas";
    const std::size_t nameWordCount = (spirvName.size() + 1 + 3) / 4;
    spirv.push_back(static_cast<std::uint32_t>((2 + nameWordCount) << 16) | 5u);
    spirv.push_back(20);
    spirv.resize(spirv.size() + nameWordCount, 0);
    for (std::size_t index = 0; index < spirvName.size(); ++index) {
        spirv[spirv.size() - nameWordCount + index / 4] |=
            static_cast<std::uint32_t>(static_cast<unsigned char>(spirvName[index])) << ((index % 4) * 8);
    }
    shinkou::render::ShaderDesc spirvShader;
    spirvShader.sourceKind = shinkou::render::ShaderSourceKind::SpirV;
    spirvShader.bytecode.resize(spirv.size() * sizeof(std::uint32_t));
    std::memcpy(spirvShader.bytecode.data(), spirv.data(), spirvShader.bytecode.size());
    const auto spirvReflection = shaderCompiler->compile(spirvShader, shinkou::render::BackendApi::Vulkan);
    if (!spirvReflection.valid || spirvReflection.bindings.size() != 1 ||
        spirvReflection.bindings[0].name != "atlas" || spirvReflection.bindings[0].slot != 0 ||
        spirvReflection.bindings[0].space != 2 || spirvReflection.bindings[0].type != "texture") {
        std::cerr << "SPIR-V shader reflection failed\n";
        return 11;
    }
    std::vector<std::uint32_t> arraySpirv = {0x07230203u, 0x00010000u, 0, 80, 0};
    const auto addArrayInstruction = [&](std::uint16_t opcode, std::initializer_list<std::uint32_t> operands) {
        arraySpirv.push_back((static_cast<std::uint32_t>(operands.size()) + 1u) << 16 | opcode);
        arraySpirv.insert(arraySpirv.end(), operands.begin(), operands.end());
    };
    addArrayInstruction(71, {50, 33, 3});
    addArrayInstruction(71, {50, 34, 1});
    addArrayInstruction(25, {60});
    addArrayInstruction(27, {61, 60});
    addArrayInstruction(43, {60, 62, 4});
    addArrayInstruction(28, {63, 61, 62});
    addArrayInstruction(32, {64, 0, 63});
    addArrayInstruction(59, {64, 50, 0});
    shinkou::render::ShaderDesc spirvArrayShader;
    spirvArrayShader.sourceKind = shinkou::render::ShaderSourceKind::SpirV;
    spirvArrayShader.bytecode.resize(arraySpirv.size() * sizeof(std::uint32_t));
    std::memcpy(spirvArrayShader.bytecode.data(), arraySpirv.data(), spirvArrayShader.bytecode.size());
    const auto spirvArrayReflection = shaderCompiler->compile(spirvArrayShader, shinkou::render::BackendApi::Vulkan);
    if (!spirvArrayReflection.valid || spirvArrayReflection.bindings.size() != 1 ||
        spirvArrayReflection.bindings[0].count != 4 || spirvArrayReflection.bindings[0].unbounded) {
        std::cerr << "SPIR-V fixed array reflection failed\n";
        return 66;
    }

    shinkou::render::Renderer renderer(shinkou::render::BackendApi::Null);
    if (!renderer.initialize() || !renderer.recover() || !renderer.capabilities().deviceReady) {
        std::cerr << "renderer recovery failed" << '\n';
        return 6;
    }
    renderer.begin_graph();
    renderer.begin_editor_frame();
    renderer.graph().add_pass("pending_before_recovery", {}, [](auto&, const auto&) {});
    if (!renderer.recover() || !renderer.graph().passes().empty() || renderer.editor_frame_active()) {
        std::cerr << "renderer recovery retained pending frame state\n";
        return 110;
    }
    if (renderer.resize(0, 720) || renderer.last_error().find("dimensions") == std::string::npos) {
        std::cerr << "zero-sized renderer resize was not rejected\n";
        return 101;
    }
    auto uploadBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Vulkan);
    if (uploadBackend && uploadBackend->initialize({nullptr, 1, 1, true, false})) {
        const std::vector<std::uint8_t> initialUpload(256, 7);
        const shinkou::render::ResourceHandle uploadBuffer{0x70000001u, shinkou::render::ResourceKind::Buffer};
        uploadBackend->create_resource(uploadBuffer, shinkou::render::BufferDesc{initialUpload.size(), 16, false, false, initialUpload});
        const std::vector<std::uint8_t> replacementUpload(32, 3);
        uploadBackend->begin_upload_batch();
        if (!uploadBackend->update_buffer({uploadBuffer, 64, replacementUpload})) {
            std::cerr << "Vulkan GPU-local buffer upload failed\n";
            return 57;
        }
        if (!uploadBackend->flush_upload_batch()) {
            std::cerr << "Vulkan upload batch flush failed\n";
            return 61;
        }
        uploadBackend->wait_idle();
        const shinkou::render::ResourceHandle uploadTexture{0x70000002u, shinkou::render::ResourceKind::Texture2D};
        const std::vector<std::uint8_t> textureUpload(4 * 4 * 4, 11);
        uploadBackend->create_resource(uploadTexture, shinkou::render::TextureDesc{4, 4, 1, 1, "rgba8", false, false, textureUpload});
        uploadBackend->destroy_resource(uploadTexture);
        uploadBackend->destroy_resource(uploadBuffer);
    }
    const shinkou::render::PipelineDesc cachedPipeline{"cached", 1, 2, 0, false, false, true};
    const auto firstPipeline = renderer.create_pipeline(cachedPipeline);
    const auto secondPipeline = renderer.create_pipeline(cachedPipeline);
    if (firstPipeline.id != secondPipeline.id) {
        std::cerr << "pipeline cache did not reuse an identical description\n";
        return 9;
    }
    renderer.destroy_resource(firstPipeline);
    const auto recreatedPipeline = renderer.create_pipeline(cachedPipeline);
    if (recreatedPipeline.id == firstPipeline.id) {
        std::cerr << "pipeline cache retained a destroyed resource\n";
        return 10;
    }
    const shinkou::render::ShaderDesc variantShader{
        shinkou::render::ShaderStage::Vertex, "variant_shader", "float4 main() : SV_Position { return 0; }",
        "main", "vs_5_0", shinkou::render::ShaderSourceKind::Source, {}, {"QUALITY=LOW"}, 1};
    const auto variantShaderA = renderer.create_shader(variantShader);
    const auto variantShaderB = renderer.create_shader(variantShader);
    if (variantShaderA.id != variantShaderB.id) {
        std::cerr << "identical shader variants were not cached\n";
        return 30;
    }
    auto dependentPipelineDescription = cachedPipeline;
    dependentPipelineDescription.name = "dependent_pipeline";
    dependentPipelineDescription.vertexShader = variantShaderA.id;
    auto dependentFragmentDescription = variantShader;
    dependentFragmentDescription.stage = shinkou::render::ShaderStage::Fragment;
    dependentFragmentDescription.name = "dependent_fragment";
    const auto dependentFragment = renderer.create_shader(dependentFragmentDescription);
    dependentPipelineDescription.fragmentShader = dependentFragment.id;
    const auto dependentPipeline = renderer.create_pipeline(dependentPipelineDescription);
    const auto dependentMaterial = renderer.create_material({"dependent_material", dependentPipeline, {}, false});
    renderer.destroy_resource(dependentPipeline);
    if (renderer.resource_description(dependentPipeline) == nullptr ||
        renderer.last_error().find("referenced") == std::string::npos) {
        std::cerr << "renderer allowed destruction of a referenced pipeline\n";
        return 102;
    }
    renderer.destroy_resource(dependentMaterial);
    renderer.destroy_resource(dependentPipeline);
    auto changedVariant = variantShader;
    changedVariant.revision = 2;
    const auto variantShaderC = renderer.create_shader(changedVariant);
    if (variantShaderC.id == variantShaderA.id) {
        std::cerr << "shader revision did not create a new variant\n";
        return 31;
    }
    auto reloadDescription = variantShader;
    reloadDescription.source = "float4 main() : SV_Position { return float4(1, 0, 0, 1); }";
    reloadDescription.revision = 3;
    if (!renderer.reload_shader(variantShaderA, reloadDescription) ||
        renderer.resource_description(variantShaderA) == nullptr ||
        std::get<shinkou::render::ShaderDesc>(*renderer.resource_description(variantShaderA)).revision != 3) {
        std::cerr << "shader hot reload did not preserve the resource handle\n";
        return 69;
    }
    auto changedPipeline = cachedPipeline;
    changedPipeline.cullMode = "none";
    if (renderer.create_pipeline(changedPipeline).id == firstPipeline.id) {
        std::cerr << "pipeline fixed-function state was omitted from cache key\n";
        return 32;
    }
    const auto persistentBuffer = renderer.create_buffer({64, 16, false, false, std::vector<std::uint8_t>(64, 0)});
    if (renderer.resource_description({persistentBuffer.id, shinkou::render::ResourceKind::Texture2D}) != nullptr ||
        renderer.update_buffer({{persistentBuffer.id, shinkou::render::ResourceKind::Texture2D}, 0, {1, 2, 3, 4}})) {
        std::cerr << "persistent resource kind ownership validation failed\n";
        return 91;
    }
    const std::vector<std::uint8_t> bufferPatch(8, 9);
    if (!renderer.update_buffer({persistentBuffer, 16, bufferPatch})) {
        std::cerr << "persistent buffer update failed: " << renderer.last_error() << "\n";
        return 70;
    }
    const auto* persistedBufferDescription = renderer.resource_description(persistentBuffer);
    if (!persistedBufferDescription || std::get<shinkou::render::BufferDesc>(*persistedBufferDescription).initialData.size() != 64 ||
        std::get<shinkou::render::BufferDesc>(*persistedBufferDescription).initialData[16] != 9) {
        std::cerr << "persistent buffer CPU copy was not retained\n";
        return 71;
    }
    const auto persistentTexture = renderer.create_texture({4, 4, 1, 2, "rgba8", false, false, {}});
    const std::vector<std::uint8_t> mipPatch(2 * 2 * 4, 13);
    if (renderer.create_texture({4, 4, 1, 4, "rgba8", false, false, {}}) ||
        renderer.update_texture({persistentTexture, 32, 0, 2, 2, 0, mipPatch})) {
        std::cerr << "renderer accepted an invalid texture mip count or level\n";
        return 111;
    }
    if (!renderer.update_texture({persistentTexture, 1, 0, 2, 2, 0, mipPatch})) {
        std::cerr << "persistent texture update failed: " << renderer.last_error() << "\n";
        return 72;
    }
    const auto* persistedTextureDescription = renderer.resource_description(persistentTexture);
    if (!persistedTextureDescription || std::get<shinkou::render::TextureDesc>(*persistedTextureDescription).initialSubresources.size() != 1 ||
        std::get<shinkou::render::TextureDesc>(*persistedTextureDescription).initialSubresources.front().data.front() != 13) {
        std::cerr << "persistent texture CPU copy was not retained\n";
        return 73;
    }
    const auto partialTexture = renderer.create_texture({4, 4, 1, 1, "rgba8", false, false, std::vector<std::uint8_t>(64, 1)});
    const std::vector<std::uint8_t> partialPatch(2 * 2 * 4, 7);
    if (!renderer.update_texture({partialTexture, 0, 0, 2, 2, 0, partialPatch, 1, 1})) {
        std::cerr << "persistent partial texture update failed\n";
        return 74;
    }
    const auto* partialDescription = renderer.resource_description(partialTexture);
    if (!partialDescription || std::get<shinkou::render::TextureDesc>(*partialDescription).initialSubresources.empty()) {
        std::cerr << "persistent partial texture CPU copy was not retained\n";
        return 75;
    }
    const auto& partialData = std::get<shinkou::render::TextureDesc>(*partialDescription).initialSubresources.front().data;
    if (partialData[0] != 1 || partialData[(1u * 4u + 1u) * 4u] != 7 || partialData[(3u * 4u + 3u) * 4u] != 1) {
        std::cerr << "persistent partial texture coordinates were not retained\n";
        return 76;
    }
    const auto generatedTexture = renderer.create_texture({4, 4, 1, 3, "rgba8", false, true, std::vector<std::uint8_t>(64, 4)});
    const auto* generatedDescription = renderer.resource_description(generatedTexture);
    if (!generatedDescription || std::get<shinkou::render::TextureDesc>(*generatedDescription).initialSubresources.size() < 2) {
        std::cerr << "generated mip CPU copies were not retained\n";
        return 77;
    }
    const auto runtimeTexture = renderer.create_texture({8, 8, 1, 1, "rgba8", false, false, {}});
    const auto material = renderer.create_material({"runtime_material", recreatedPipeline,
        {{"texture", runtimeTexture,
          shinkou::render::DescriptorType::Texture, 0, 0}}, false});
    const auto replacementTexture = renderer.create_texture({8, 8, 1, 1, "rgba8", false, false, {}});
    if (!renderer.update_material_binding(material, {"texture", replacementTexture,
        shinkou::render::DescriptorType::Texture, 0, 0})) {
        std::cerr << "runtime material binding update failed\n";
        return 16;
    }
    const auto* updatedMaterial = renderer.resource_description(material);
    if (!updatedMaterial || std::get<shinkou::render::MaterialDesc>(*updatedMaterial).bindings[0].resource.id != replacementTexture.id) {
        std::cerr << "runtime material binding was not persisted\n";
        return 17;
    }
    if (renderer.update_material(material, {"runtime_material", firstPipeline, {}, false})) {
        std::cerr << "material pipeline mutation was not rejected\n";
        return 18;
    }
    if (renderer.update_material(material, {"runtime_material", recreatedPipeline,
        {{"texture", replacementTexture, shinkou::render::DescriptorType::UniformBuffer, 0, 0}}, false})) {
        std::cerr << "material descriptor type mutation was not rejected\n";
        return 19;
    }
    if (renderer.create_material({"invalid_material", recreatedPipeline,
        {{"duplicateA", replacementTexture, shinkou::render::DescriptorType::Texture, 0, 0},
         {"duplicateB", replacementTexture, shinkou::render::DescriptorType::Texture, 0, 0}}, false})) {
        std::cerr << "duplicate material binding was not rejected\n";
        return 33;
    }
    const auto sampler = renderer.create_sampler({"nearest", "clamp", "clamp", "clamp", 1.0f, false});
    if (!sampler || sampler.kind != shinkou::render::ResourceKind::Sampler) {
        std::cerr << "sampler resource creation failed\n";
        return 20;
    }
    shinkou::render::ShaderDesc reflectedFragment;
    reflectedFragment.stage = shinkou::render::ShaderStage::Fragment;
    reflectedFragment.name = "material_layout_fragment";
    reflectedFragment.source = "Texture2D albedo : register(t0); SamplerState linear : register(s1); float4 main() : SV_Target { return 1; }";
    const auto reflectedFragmentHandle = renderer.create_shader(reflectedFragment);
    const auto layoutPipeline = renderer.create_pipeline({"material_layout_pipeline", variantShaderA.id,
        reflectedFragmentHandle.id, 0, false, false, false, false});
    const auto validLayoutMaterial = renderer.create_material({"valid_layout_material", layoutPipeline,
        {{"albedo", runtimeTexture, shinkou::render::DescriptorType::Texture, 0, 0},
         {"linear", sampler, shinkou::render::DescriptorType::Sampler, 1, 0}}, false});
    if (!validLayoutMaterial) {
        std::cerr << "valid reflected material layout was rejected\n";
        return 58;
    }
    if (renderer.create_material({"invalid_layout_material", layoutPipeline,
        {{"wrong", sampler, shinkou::render::DescriptorType::Sampler, 0, 0}}, false})) {
        std::cerr << "invalid reflected material layout was accepted\n";
        return 59;
    }
    {
        using namespace shinkou::render;
        auto replacement = reflectedFragment;
        replacement.source = "Texture2D albedo : register(t3); float4 main() : SV_Target { return albedo.Load(int3(0,0,0)); }";
        ++replacement.revision;
        renderer.destroy_resource(validLayoutMaterial);
        if (!renderer.reload_shader(reflectedFragmentHandle, replacement) ||
            renderer.create_material({"old_layout", layoutPipeline,
                {{"albedo", runtimeTexture, DescriptorType::Texture, 0},
                 {"linear", sampler, DescriptorType::Sampler, 1}}}) ||
            !renderer.create_material({"new_layout", layoutPipeline,
                {{"albedo", runtimeTexture, DescriptorType::Texture, 3}}})) {
            std::cerr << "material reflection cache survived a shader layout change\n";
            return 136;
        }
    }
    shinkou::render::ShaderDesc arrayFragment;
    arrayFragment.stage = shinkou::render::ShaderStage::Fragment;
    arrayFragment.name = "material_array_fragment";
    arrayFragment.source = "Texture2D atlas[2] : register(t2); float4 main() : SV_Target { return atlas[0].Load(int3(0, 0, 0)); }";
    const auto arrayFragmentHandle = renderer.create_shader(arrayFragment);
    const auto arrayPipeline = renderer.create_pipeline({"material_array_pipeline", variantShaderA.id,
        arrayFragmentHandle.id, 0, false, false, false, false});
    const auto arrayTextureA = renderer.create_texture({8, 8, 1, 1, "rgba8", false, false, {}});
    const auto arrayTextureB = renderer.create_texture({8, 8, 1, 1, "rgba8", false, false, {}});
    const auto arrayMaterial = renderer.create_material({"array_material", arrayPipeline,
        {{"atlas", {}, shinkou::render::DescriptorType::Texture, 2, 0, 2, false, {arrayTextureA, arrayTextureB}}}, false});
    if (!arrayMaterial) {
        std::cerr << "fixed descriptor array material was rejected: " << renderer.last_error() << "\n";
        return 79;
    }
    if (renderer.create_material({"short_array_material", arrayPipeline,
        {{"atlas", {}, shinkou::render::DescriptorType::Texture, 2, 0, 2, false, {arrayTextureA}}}, false})) {
        std::cerr << "short fixed descriptor array was accepted\n";
        return 80;
    }
    shinkou::render::RenderGraph materialGraph;
    const auto materialOutput = materialGraph.create_texture({16, 16, 1, 1, "rgba8", true, false, {}});
    materialGraph.add_pass("material_bind", {{materialOutput, shinkou::render::ResourceUsage::ColorAttachment}},
        [arrayMaterial](auto& passBackend, const auto&) {
            passBackend.bind_material(arrayMaterial);
            passBackend.draw_sprite({});
        });
    if (!materialGraph.compile(&error)) {
        std::cerr << "material binding graph compilation failed: " << error << "\n";
        return 81;
    }
    if (!renderer.execute_graph(materialGraph, &error)) {
        std::cerr << "material graph execution failed: " << error << "\n";
        return 81;
    }
    if (renderer.stats().materialBinds == 0 || renderer.stats().descriptorBinds == 0 || renderer.stats().drawCalls == 0) {
        std::cerr << "material binding draw regression failed: " << error << "\n";
        return 81;
    }
    shinkou::render::RenderGraph failingGraph;
    const auto failingTexture = failingGraph.create_texture({16, 16, 1, 1, "rgba8", true, false, {}});
    failingGraph.add_pass("intentional_backend_failure", {{failingTexture, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto& passBackend, const auto&) { passBackend.bind_material({0xdeadbeefu, shinkou::render::ResourceKind::Material}); });
    if (!failingGraph.compile(&error)) {
        std::cerr << "failure graph compilation failed: " << error << "\n";
        return 83;
    }
    renderer.execute_graph(failingGraph, &error);
    if (error.find("intentional_backend_failure") == std::string::npos ||
        !failingGraph.diagnostics().executionFailed || failingGraph.diagnostics().executedPassCount != 0 ||
        failingGraph.diagnostics().failedPassIndex != 0 || renderer.stats().discardedFrames == 0) {
        std::cerr << "render pass failure propagation contract failed: " << error << "\n";
        return 84;
    }
    auto invalidFormatPipeline = cachedPipeline;
    invalidFormatPipeline.colorFormats = {"unsupported_format"};
    if (renderer.create_pipeline(invalidFormatPipeline)) {
        std::cerr << "unsupported pipeline attachment format was accepted\n";
        return 62;
    }
    if (renderer.create_bindless_table({8, true, shinkou::render::DescriptorType::Sampler}) ||
        renderer.last_error().find("texture capacity") == std::string::npos) {
        std::cerr << "portable bindless descriptor contract was not enforced\n";
        return 99;
    }
    const auto persistentTable = renderer.create_bindless_table({8, true, shinkou::render::DescriptorType::Texture});
    if (persistentTable) {
        if (!renderer.update_bindless(persistentTable, 0, replacementTexture)) {
            std::cerr << "persistent bindless update failed\n";
            return 39;
        }
        if (renderer.update_bindless(persistentTable, 1, replacementTexture, shinkou::render::DescriptorType::Sampler)) {
            std::cerr << "bindless descriptor type mismatch was accepted\n";
            return 104;
        }
        if (!renderer.recover()) {
            std::cerr << "bindless recovery failed\n";
            return 40;
        }
        if (!renderer.update_bindless(persistentTable, 0, replacementTexture)) {
            std::cerr << "pre-recovery bindless handle was not stable after recovery\n";
            return 105;
        }
    }
    if (!renderer.update_material_binding(material, {"linearSampler", sampler,
        shinkou::render::DescriptorType::Sampler, 1, 0})) {
        std::cerr << "sampler material binding update failed\n";
        return 21;
    }
    shinkou::render::PostProcessPipeline postProcess;
    postProcess.add_stage({"tone_map", recreatedPipeline, sampler, {64, 64, 1, 1, "rgba8", true, false, {}}, 0, 1});
    postProcess.add_stage({"sharpen", recreatedPipeline, sampler, {64, 64, 1, 1, "rgba8", true, false, {}}, 0, 1});
    shinkou::render::RenderGraph postGraph;
    const auto postSource = postGraph.create_texture({64, 64, 1, 1, "rgba8", true, false, {}});
    const auto postResult = postProcess.build(postGraph, postSource,
        {64, 64, 1, 1, "rgba8", true, false, {}});
    if (!postResult || postGraph.passes().size() != 2 || postGraph.resources().size() != 5 ||
        !postGraph.compile(&error) || postGraph.execution_order().size() != 2) {
        std::cerr << "post-process pipeline graph construction failed\n";
        return 22;
    }
    if ((postSource.id & 0x80000000u) == 0 || (postResult.id & 0x80000000u) == 0 ||
        (runtimeTexture.id & 0x80000000u) != 0) {
        std::cerr << "render graph resource namespace was not isolated\n";
        return 87;
    }
    if (postGraph.resources().front().external) {
        std::cerr << "graph-owned post-process source was incorrectly imported\n";
        return 83;
    }
    shinkou::render::RenderGraph hdrGraph;
    const auto hdrTexture = hdrGraph.create_texture({64, 64, 1, 1, "rgba16f", true, false, {}, true, "linear"});
    hdrGraph.add_pass("hdr_tone_map", {{hdrTexture, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {});
    if (!hdrGraph.compile(&error) || hdrGraph.diagnostics().hdrPassCount != 1) {
        std::cerr << "HDR render graph metadata was not recorded\n";
        return 35;
    }
    shinkou::render::PostProcessChainDesc chain;
    chain.name = "taa_chain";
    chain.sourceDescription = {64, 64, 1, 1, "rgba16f", true, false, {}, true, "linear"};
    shinkou::render::RenderGraph chainGraph;
    chain.source = chainGraph.create_texture(chain.sourceDescription);
    const auto chainHistory = chainGraph.create_texture({64, 64, 1, 1, "rgba16f", true, false, {}, true, "linear"});
    chain.stages.push_back({"taa", recreatedPipeline, sampler,
        {64, 64, 1, 1, "rgba16f", true, false, {}, true, "linear"}, 0, 1, false, 1.0f, 0.9f,
        chainHistory, {64, 64, 1, 1, "rgba16f", true, false, {}, true, "linear"}, 2});
    const auto chainOutput = postProcess.build(chainGraph, chain);
    if (!chainOutput || !chainGraph.compile(&error) || chainGraph.passes().size() != 1) {
        std::cerr << "post-process chain descriptor was not compiled: " << error << "\n";
        return 36;
    }
    if (chainGraph.resources().size() != 4 ||
        chainGraph.resources()[0].external || chainGraph.resources()[1].external) {
        std::cerr << "post-process history ownership contract failed\n";
        return 84;
    }
    shinkou::render::RenderGraph historyGraph;
    const auto historyInput = historyGraph.create_texture({32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"});
    const auto historyRead = historyGraph.create_texture({32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"});
    const auto historyWrite = historyGraph.create_texture({32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"});
    shinkou::render::PostProcessPipeline historyPost;
    shinkou::render::PostProcessStageDesc historyStage{"history_mrt", recreatedPipeline, sampler,
        {32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"}, 0, 1, false, 1.0f, 0.5f,
        historyRead, {32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"}, 2};
    historyStage.historyOutput = historyWrite;
    historyStage.historyOutputDescription = {32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"};
    historyPost.add_stage(historyStage);
    const auto historyOutput = historyPost.build(historyGraph, historyInput,
        {32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"});
    if (!historyOutput || !historyGraph.compile(&error) || historyGraph.passes().front().accesses.size() != 5 ||
        historyGraph.passes().front().accesses.back().usage != shinkou::render::ResourceUsage::ColorAttachment1) {
        std::cerr << "post-process history write contract failed: " << error << "\n";
        return 85;
    }
    shinkou::render::RenderGraph computeHistoryGraph;
    const auto computeHistoryInput = computeHistoryGraph.create_texture({32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear"});
    const auto computeHistoryRead = computeHistoryGraph.create_texture({32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear"});
    const auto computeHistoryWrite = computeHistoryGraph.create_texture({32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear", true});
    shinkou::render::PostProcessPipeline computeHistoryPost;
    shinkou::render::PostProcessStageDesc computeHistoryStage{"history_compute", recreatedPipeline, sampler,
        {32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear", true}, 0, 1, true, 1.0f, 0.5f,
        computeHistoryRead, {32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear"}, 2};
    computeHistoryStage.historyOutput = computeHistoryWrite;
    computeHistoryStage.historyOutputDescription = {32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear", true};
    computeHistoryPost.add_stage(computeHistoryStage);
    const auto computeHistoryOutput = computeHistoryPost.build(computeHistoryGraph, computeHistoryInput,
        {32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear"});
    computeHistoryGraph.add_pass("history_compute_consumer", {{computeHistoryOutput, shinkou::render::ResourceUsage::ShaderRead}},
        [](auto&, const auto&) {});
    if (!computeHistoryOutput || !computeHistoryGraph.compile(&error) ||
        computeHistoryGraph.diagnostics().computePassCount != 1 ||
        computeHistoryGraph.diagnostics().crossQueueDependencyCount != 1 ||
        computeHistoryGraph.queue_batches().size() != 2 ||
        computeHistoryGraph.passes().front().accesses.back().usage != shinkou::render::ResourceUsage::StorageWrite) {
        std::cerr << "post-process compute history queue contract failed: " << error << "\n";
        return 86;
    }
    shinkou::render::RenderGraph computeGraph;
    const auto computeInput = computeGraph.create_texture({32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear"});
    shinkou::render::PostProcessPipeline computePost;
    computePost.add_stage({"compute_bloom", recreatedPipeline, sampler,
        {32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear", true}, 0, 1, true});
    const auto computeOutput = computePost.build(computeGraph, computeInput,
        {32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear"});
    if (!computeOutput || !computeGraph.compile(&error) || computeGraph.diagnostics().computePassCount != 1) {
        std::cerr << "compute post-process stage was not scheduled\n";
        return 37;
    }
    auto invalidPostStage = shinkou::render::PostProcessStageDesc{"invalid_compute", recreatedPipeline, sampler,
        {32, 32, 1, 1, "rgba16f", false, false, {}, true, "linear"}, 0, 1, true};
    if (shinkou::render::validate_post_process_stage(invalidPostStage).valid()) {
        std::cerr << "compute storage/render-target contract was not enforced\n";
        return 38;
    }
    auto invalidHistoryStage = invalidPostStage;
    invalidHistoryStage.compute = false;
    invalidHistoryStage.output = {32, 32, 1, 1, "rgba16f", true, false, {}, true, "linear"};
    invalidHistoryStage.historyTexture = historyRead;
    invalidHistoryStage.historyDescription = {16, 16, 1, 1, "rgba16f", true, false, {}, true, "linear"};
    if (shinkou::render::validate_post_process_stage(invalidHistoryStage).valid()) {
        std::cerr << "history frame description contract was not enforced\n";
        return 39;
    }
    shinkou::render::PostProcessChainDesc invalidChain = chain;
    invalidChain.stages.push_back(invalidChain.stages.front());
    invalidChain.stages.back().name = invalidChain.stages.front().name;
    if (shinkou::render::validate_post_process_chain(invalidChain).valid()) {
        std::cerr << "post-process stage naming conflict was not enforced\n";
        return 40;
    }
    shinkou::render::RenderGraph parameterPostGraph;
    const auto parameterInput = parameterPostGraph.create_texture({48, 24, 1, 1, "rgba16f", false, false, {}, true, "linear"});
    shinkou::render::PostProcessPipeline parameterPost;
    shinkou::render::PostProcessStageDesc parameterStage{"parameter_stage", recreatedPipeline, sampler,
        {24, 12, 1, 1, "rgba16f", true, false, {}, true, "linear"}, 0, 1, false, 1.5f, 0.75f};
    parameterStage.useParameters = true;
    parameterStage.parameterSlot = 4;
    parameterPost.add_stage(parameterStage);
    const auto parameterOutput = parameterPost.build(parameterPostGraph, parameterInput,
        {48, 24, 1, 1, "rgba16f", false, false, {}, true, "linear"});
    if (!parameterOutput || parameterPostGraph.resources().size() != 4 ||
        parameterPostGraph.passes().empty() || parameterPostGraph.passes().front().accesses.size() != 4 ||
        !parameterPostGraph.compile(&error)) {
        std::cerr << "post-process parameter resource contract failed: " << error << "\n";
        return 68;
    }
    shinkou::render::RenderScene shadowScene;
    shinkou::render::ShadowSettings shadows;
    shadows.atlasSize = 1024;
    if (shadows.cascadeCount != 4 || shadows.atlasSize != 1024 || !shadows.enabled) {
        std::cerr << "shadow settings contract was not initialized\n";
        return 38;
    }
    shinkou::render::Renderer sceneRenderer(shinkou::render::BackendApi::Null);
    if (!sceneRenderer.initialize()) {
        std::cerr << "scene renderer initialization failed\n";
        return 41;
    }
    const auto sceneTexture = sceneRenderer.create_texture({8, 8, 1, 1, "rgba8", false, false, {}});
    const auto sceneSampler = sceneRenderer.create_sampler({});
    const auto sceneVertex = sceneRenderer.create_buffer({64, sizeof(float) * 3, true, false, {}, false, true, false});
    const auto sceneIndex = sceneRenderer.create_buffer({64, sizeof(std::uint32_t), false, true, {}});
    const auto scenePipeline = sceneRenderer.create_pipeline({"gpu_scene_pipeline", 1, 2, 0, true, true, false, true});
    const auto sceneMaterial = sceneRenderer.create_material({"gpu_scene_material", scenePipeline,
        {{"albedo", sceneTexture, shinkou::render::DescriptorType::Texture, 0, 0},
         {"sampler", sceneSampler, shinkou::render::DescriptorType::Sampler, 1, 0},
         {"instances", sceneVertex, shinkou::render::DescriptorType::StructuredBuffer, 4, 0},
         {"lights", sceneVertex, shinkou::render::DescriptorType::StructuredBuffer, 5, 0}}, false});
    if (!check_scene_culling(sceneRenderer, {sceneVertex, sceneIndex, sceneMaterial, 3})) {
        std::cerr << "camera culling rejected intersecting bounds or lost shadow casters\n";
        return 130;
    }
    shinkou::World sceneWorld;
    const auto camera = sceneWorld.ecs().create();
    shinkou::render::TransformComponent cameraTransform;
    cameraTransform.local.position = {0.0f, 0.0f, -5.0f};
    sceneWorld.ecs().emplace<shinkou::render::TransformComponent>(camera, cameraTransform);
    sceneWorld.ecs().emplace<shinkou::render::CameraComponent>(camera, shinkou::render::CameraComponent{});
    const auto lightEntity = sceneWorld.ecs().create();
    shinkou::render::TransformComponent lightTransform;
    lightTransform.local.position = {0.0f, 2.0f, 0.0f};
    sceneWorld.ecs().emplace<shinkou::render::TransformComponent>(lightEntity, lightTransform);
    shinkou::render::LightComponent sceneLight;
    sceneLight.castsShadow=true;
    sceneWorld.ecs().emplace<shinkou::render::LightComponent>(lightEntity,sceneLight);
    for (int index = 0; index < 2; ++index) {
        const auto entity = sceneWorld.ecs().create();
        shinkou::render::TransformComponent objectTransform;
        objectTransform.local.position = {static_cast<float>(index), 0.0f, 0.0f};
        sceneWorld.ecs().emplace<shinkou::render::TransformComponent>(entity, objectTransform);
        auto mesh = shinkou::render::MeshRendererComponent{
            sceneVertex, sceneIndex, sceneMaterial, 3, true, true, {}, 1.0f};
        if (index == 1) {
            mesh.firstIndex = 3;
            mesh.vertexOffset = 1;
        }
        sceneWorld.ecs().emplace<shinkou::render::MeshRendererComponent>(entity, mesh);
    }
    shinkou::render::RenderScene extracted;
    extracted.extract(sceneWorld, sceneRenderer, 1.0f);
    if (extracted.stats().visibleMeshes != 2 || extracted.meshes().size() != 2 || !extracted.meshes()[0].gpuDriven) {
        std::cerr << "GPU driven scene extraction failed\n";
        return 42;
    }
    bool foundSharedMeshRange = false;
    for (const auto& mesh : extracted.meshes()) {
        if (mesh.firstIndex == 3 && mesh.vertexOffset == 1) {
            foundSharedMeshRange = true;
            break;
        }
    }
    if (!foundSharedMeshRange) {
        std::cerr << "shared mesh index range was not preserved\n";
        return 68;
    }
    if (extracted.lights().size() != 1) {
        std::cerr << "light extraction failed\n";
        return 47;
    }
    shinkou::render::Renderer shadowRenderer(shinkou::render::BackendApi::Null);
    shadowRenderer.initialize();
    const auto shadowPipeline = shadowRenderer.create_pipeline({"shadow_pipeline", 1, 2, 0, true, true, false, true});
    const auto shadowTarget = shadowRenderer.create_depth_stencil({128, 128, 1, 1, "d24s8", false, false, {}});
    shadowRenderer.begin_graph();
    shinkou::render::ForwardRenderer shadowForward;
    shadowForward.build_shadows(shadowRenderer, extracted, shadows, shadowPipeline, shadowTarget,
        {128, 128, 1, 1, "d24s8", false, false, {}});
    if (shadowForward.shadow_cascades().size() != shadows.cascadeCount ||
        shadowRenderer.graph().passes().size() != shadows.cascadeCount ||
        !shadowRenderer.graph().compile(&error)) {
        std::cerr << "shadow cascade render plan was not compiled\n";
        return 49;
    }
    for (std::size_t index = 0; index < shadowForward.shadow_cascades().size(); ++index) {
        const auto& cascade = shadowForward.shadow_cascades()[index];
        if (cascade.farDistance <= cascade.nearDistance || cascade.atlasSize == 0 ||
            cascade.viewProjection.m[0] == 0.0f || cascade.viewProjection.m[5] == 0.0f) {
            std::cerr << "shadow cascade projection contract failed\n";
            return 66;
        }
        if (index > 0 && shadowForward.shadow_cascades()[index - 1].farDistance > cascade.nearDistance) {
            std::cerr << "shadow cascade ranges are not ordered\n";
            return 67;
        }
    }
    const auto sceneColor = sceneRenderer.create_texture({64, 64, 1, 1, "rgba8", true, false, {}});
    const auto sceneDepth = sceneRenderer.create_depth_stencil({64, 64, 1, 1, "d24s8", false, false, {}});
    {
        using namespace shinkou::render;
        CameraComponent wide;
        wide.orthographic = true;
        wide.orthographicSize = 4;
        const auto view = make_render_view(wide, {}, 2);
        RenderScene wideScene;
        wideScene.extract(sceneWorld, sceneRenderer, 2, &view);
        ForwardRenderer wideForward;
        RenderGraph wideGraph;
        wideForward.build_shadows(sceneRenderer, wideScene, shadows, scenePipeline, sceneDepth,
                                  {64, 64, 1, 1, "d24s8", false, false, {}}, &wideGraph);
        if (wideForward.shadow_cascades().empty())
            return 134;
        for (const auto &cascade : wideForward.shadow_cascades()) {
            const auto depth = (cascade.nearDistance + cascade.farDistance) * .5f;
            const auto edge = shinkou::math::TransformPoint(cascade.viewProjection, {3.9f, 0, depth});
            if (!(std::abs(edge.x) <= 1 && std::abs(edge.y) <= 1)) {
                std::cerr << "orthographic cascade cropped a visible wide-screen edge\n";
                return 135;
            }
        }
    }
    sceneRenderer.begin_graph();
    shinkou::render::ForwardRenderer sceneForward;
    sceneForward.build(sceneRenderer, extracted, sceneColor, {64, 64, 1, 1, "rgba8", true, false, {}},
        sceneDepth, {64, 64, 1, 1, "d24s8", false, false, {}});
    if (!sceneForward.light_buffer() || !sceneRenderer.resource_description(sceneForward.light_buffer())) {
        std::cerr << "light GPU buffer was not created\n";
        return 48;
    }
    if (!sceneRenderer.graph().compile(&error)) {
        std::cerr << "GPU driven scene graph failed: " << error << "\n";
        return 43;
    }
    const auto lightAccessRecorded = std::any_of(sceneRenderer.graph().passes().begin(), sceneRenderer.graph().passes().end(),
        [&](const auto& pass) {
            return std::any_of(pass.accesses.begin(), pass.accesses.end(),
                [&](const auto& access) {
                    return access.resource.id == sceneForward.light_buffer().id &&
                        access.usage == shinkou::render::ResourceUsage::ShaderRead;
                });
        });
    if (!lightAccessRecorded) {
        std::cerr << "GPU driven light buffer dependency was omitted from the graph\n";
        return 100;
    }
    const auto argumentBuffer = [&]() {
        for (const auto &pass : sceneRenderer.graph().passes())
            for (const auto &access : pass.accesses)
                if (access.usage == shinkou::render::ResourceUsage::IndirectArguments)
                    return access.resource;
        return shinkou::render::ResourceHandle{};
    };
    const auto originalArguments = argumentBuffer();
    {
        const auto *desc = sceneRenderer.resource_description(originalArguments);
        const auto *args = desc ? std::get_if<shinkou::render::BufferDesc>(desc) : nullptr;
        const std::uint32_t expected[] = {3, 1, 0, 0, 0, 3, 1, 3, 1, 1};
        if (!args || args->initialData.size() != sizeof(expected) ||
            std::memcmp(args->initialData.data(), expected, sizeof(expected))) {
            std::cerr << "GPU batch merged distinct indexed submesh ranges\n";
            return 142;
        }
    }
    sceneRenderer.submit();
    if (sceneRenderer.stats().indirectDrawCalls != 1) {
        std::cerr << "GPU driven scene did not submit an indirect draw\n";
        return 44;
    }
    {
        using namespace shinkou::render;
        const auto extra = sceneWorld.ecs().create();
        sceneWorld.ecs().emplace<TransformComponent>(extra, TransformComponent{});
        // The last two instances share one range. The direct path can combine them.
        sceneWorld.ecs().emplace<MeshRendererComponent>(
            extra, MeshRendererComponent{sceneVertex, sceneIndex, sceneMaterial, 3, true, true,
                                         {}, 1.0f, 3, 1});
        extracted.extract(sceneWorld, sceneRenderer, 1);
        const auto rebuild = [&](bool preferIndirect) {
            GpuDrivenSettings settings;
            settings.preferIndirect = preferIndirect;
            sceneRenderer.begin_graph();
            sceneForward.build(sceneRenderer, extracted, sceneColor,
                               {64, 64, 1, 1, "rgba8", true, false, {}}, sceneDepth,
                               {64, 64, 1, 1, "d24s8", false, false, {}}, settings);
            sceneRenderer.submit();
            return sceneRenderer.last_error().empty();
        };
        if (!originalArguments || !rebuild(true) ||
            sceneRenderer.resource_description(originalArguments)) {
            std::cerr << "GPU batch growth did not retire the original arguments\n";
            return 131;
        }
        const auto grownArguments = argumentBuffer();
        const auto *description = sceneRenderer.resource_description(grownArguments);
        if (!description || std::get<BufferDesc>(*description).size < 3 * 5 * sizeof(std::uint32_t) ||
            !rebuild(true) || argumentBuffer().id != grownArguments.id) {
            std::cerr << "GPU batch growth lost the replacement buffer or failed to reuse it\n";
            return 132;
        }
        const auto previous = sceneRenderer.stats();
        if (!rebuild(false) || argumentBuffer() || sceneRenderer.resource_description(grownArguments) ||
            sceneRenderer.stats().indirectDrawCalls != previous.indirectDrawCalls ||
            sceneRenderer.stats().meshCalls != previous.meshCalls + 2 || !rebuild(true) ||
            !argumentBuffer()) {
            std::cerr << "GPU batch fallback lost draw ranges or retained stale buffers\n";
            return 133;
        }
        sceneForward.release(sceneRenderer);
    }
    shinkou::render::RenderGraph cullingGraph;
    const auto cullingInstances = cullingGraph.create_buffer({256, 64, false, false, {}, false, true, false});
    const auto cullingArguments = cullingGraph.create_buffer({sizeof(std::uint32_t) * 5, sizeof(std::uint32_t) * 5,
        false, false, {}, true, false, true});
    const auto cullingVertex = cullingGraph.create_buffer({256, 16, true, false, {}});
    const auto cullingIndex = cullingGraph.create_buffer({256, sizeof(std::uint32_t), false, true, {}});
    const auto cullingPipeline = cullingGraph.create_pipeline({"culling", 0, 0, 7, false, false, false, false});
    const auto cullingMaterial = cullingGraph.create_material({"culling_material", cullingPipeline,
        {{"instances", cullingInstances, shinkou::render::DescriptorType::StructuredBuffer, 0, 0},
         {"arguments", cullingArguments, shinkou::render::DescriptorType::StorageBuffer, 1, 0}}, false});
    cullingGraph.add_pass("gpu_culling", {
        {cullingMaterial, shinkou::render::ResourceUsage::ShaderRead},
        {cullingInstances, shinkou::render::ResourceUsage::ShaderRead},
        {cullingArguments, shinkou::render::ResourceUsage::StorageWrite}},
        [cullingMaterial](auto& backend, const auto&) {
            backend.bind_material(cullingMaterial);
            backend.dispatch({1, 1, 1});
        }, shinkou::render::RenderQueue::Compute);
    cullingGraph.add_pass("gpu_indirect_consumer", {
        {cullingArguments, shinkou::render::ResourceUsage::IndirectArguments},
        {cullingVertex, shinkou::render::ResourceUsage::VertexBuffer},
        {cullingIndex, shinkou::render::ResourceUsage::IndexBuffer}},
        [cullingVertex, cullingIndex, cullingArguments](auto& backend, const auto&) {
            backend.draw_mesh_indirect({cullingVertex, cullingIndex, cullingArguments, 1});
        });
    if (!cullingGraph.compile(&error) || cullingGraph.diagnostics().crossQueueDependencyCount != 1 ||
        cullingGraph.diagnostics().computePassCount != 1) {
        std::cerr << "GPU culling to indirect draw dependency was not compiled\n";
        return 45;
    }
    auto cullingBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Null);
    cullingBackend->initialize({});
    cullingGraph.execute(*cullingBackend, &error);
    if (cullingBackend->stats().dispatchCalls != 1 || cullingBackend->stats().indirectDrawCalls != 1) {
        std::cerr << "GPU culling execution contract failed\n";
        return 46;
    }
    shinkou::render::RenderGraph aliasGraph;
    const auto aliasA = aliasGraph.create_texture({64, 64, 1, 1, "rgba8", true, false, {}});
    const auto aliasB = aliasGraph.create_texture({64, 64, 1, 1, "rgba8", true, false, {}});
    aliasGraph.add_pass("alias_a", {{aliasA, shinkou::render::ResourceUsage::ColorAttachment}}, [](auto&, const auto&) {});
    aliasGraph.add_pass("alias_b", {{aliasB, shinkou::render::ResourceUsage::ColorAttachment}}, [](auto&, const auto&) {});
    if (!aliasGraph.compile(&error) || aliasGraph.physical_resource(aliasA).id != aliasGraph.physical_resource(aliasB).id) {
        std::cerr << "transient texture aliasing analysis failed\n";
        return 23;
    }
    if (aliasGraph.transitions().size() != 1 || aliasGraph.transitions()[0].resource.id != aliasA.id) {
        std::cerr << "logical transition provenance was not retained\n";
        return 91;
    }
    shinkou::render::RenderGraph bufferAliasGraph;
    const auto bufferAliasA = bufferAliasGraph.create_buffer({1024, 16, false, false, {}, false, true, true});
    const auto bufferAliasB = bufferAliasGraph.create_buffer({1024, 16, false, false, {}, false, true, true});
    bufferAliasGraph.add_pass("buffer_alias_a", {{bufferAliasA, shinkou::render::ResourceUsage::StorageWrite}},
        [](auto&, const auto&) {});
    bufferAliasGraph.add_pass("buffer_alias_b", {{bufferAliasB, shinkou::render::ResourceUsage::StorageWrite}},
        [](auto&, const auto&) {});
    if (!bufferAliasGraph.compile(&error) || bufferAliasGraph.physical_resource(bufferAliasA).id != bufferAliasGraph.physical_resource(bufferAliasB).id ||
        bufferAliasGraph.diagnostics().aliasedBufferCount != 1 || bufferAliasGraph.diagnostics().physicalBufferCount != 1) {
        std::cerr << "transient buffer aliasing analysis failed\n";
        return 82;
    }
    shinkou::render::RenderGraph stateGraph;
    const auto stateTexture = stateGraph.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
    stateGraph.add_pass("state_write", {{stateTexture, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {});
    stateGraph.add_pass("state_read", {{stateTexture, shinkou::render::ResourceUsage::ShaderRead}},
        [](auto&, const auto&) {});
    if (!stateGraph.compile(&error)) {
        std::cerr << "resource state graph failed to compile\n";
        return 92;
    }
    auto stateBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Null);
    if (!stateBackend || !stateBackend->initialize({})) return 93;
    std::string stateError;
    stateGraph.execute(*stateBackend, &stateError);
    if (!stateError.empty() || stateBackend->stats().barriers != 2) {
        std::cerr << "resource state transition tracking failed: " << stateError << " barriers="
            << (stateBackend ? stateBackend->stats().barriers : 0) << "\n";
        return 94;
    }
    shinkou::render::RenderGraph transitionFailureGraph;
    const auto transitionFailureTexture = transitionFailureGraph.create_texture({16, 16, 1, 1, "rgba8", true, false, {}});
    transitionFailureGraph.add_pass("transition_failure", {{transitionFailureTexture, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {});
    if (!transitionFailureGraph.compile(&error)) return 95;
    auto transitionFailureBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Null);
    if (!transitionFailureBackend || !transitionFailureBackend->initialize({})) return 96;
    if (transitionFailureBackend->transition_resource({0xdeadbeefu, shinkou::render::ResourceKind::Texture2D},
            shinkou::render::ResourceUsage::ShaderRead) || transitionFailureBackend->last_error().empty()) {
        std::cerr << "invalid transition was not rejected\n";
        return 97;
    }
    transitionFailureBackend->clear_error();
    if (transitionFailureBackend->create_resource({0x100u, shinkou::render::ResourceKind::Buffer},
            shinkou::render::TextureDesc{}) || transitionFailureBackend->last_error().empty()) {
        std::cerr << "backend resource kind mismatch was not rejected\n";
        return 98;
    }
    shinkou::render::RenderGraph aliasContractGraph;
    const auto linearTexture = aliasContractGraph.create_texture({64, 64, 1, 1, "rgba16f", true, false, {}, false, "linear", false});
    const auto aliasHdrTexture = aliasContractGraph.create_texture({64, 64, 1, 1, "rgba16f", true, false, {}, true, "linear", false});
    const auto storageTexture = aliasContractGraph.create_texture({64, 64, 1, 1, "rgba16f", true, false, {}, false, "linear", true});
    aliasContractGraph.add_pass("linear_target", {{linearTexture, shinkou::render::ResourceUsage::ColorAttachment}}, [](auto&, const auto&) {});
    aliasContractGraph.add_pass("hdr_target", {{aliasHdrTexture, shinkou::render::ResourceUsage::ColorAttachment}}, [](auto&, const auto&) {});
    aliasContractGraph.add_pass("storage_target", {{storageTexture, shinkou::render::ResourceUsage::ColorAttachment}}, [](auto&, const auto&) {});
    if (!aliasContractGraph.compile(&error) ||
        aliasContractGraph.physical_resource(linearTexture).id == aliasContractGraph.physical_resource(aliasHdrTexture).id ||
        aliasContractGraph.physical_resource(linearTexture).id == aliasContractGraph.physical_resource(storageTexture).id) {
        std::cerr << "transient texture alias compatibility contract failed\n";
        return 51;
    }
    shinkou::render::RenderGraph sampleAliasGraph;
    auto singleSampleTexture = shinkou::render::TextureDesc{64, 64, 1, 1, "rgba8", true, false, {}};
    auto multisampleTexture = singleSampleTexture;
    multisampleTexture.sampleCount = 4;
    const auto singleSample = sampleAliasGraph.create_texture(singleSampleTexture);
    const auto multisample = sampleAliasGraph.create_texture(multisampleTexture);
    sampleAliasGraph.add_pass("single_sample", {{singleSample, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {});
    sampleAliasGraph.add_pass("multi_sample", {{multisample, shinkou::render::ResourceUsage::ColorAttachment}},
        [](auto&, const auto&) {});
    if (!sampleAliasGraph.compile(&error) ||
        sampleAliasGraph.physical_resource(singleSample).id == sampleAliasGraph.physical_resource(multisample).id) {
        std::cerr << "transient MSAA texture alias compatibility contract failed\n";
        return 103;
    }
    shinkou::render::RenderGraph crossQueueAliasGraph;
    const auto graphicsTransient = crossQueueAliasGraph.create_texture({32, 32, 1, 1, "rgba8", false, false, {}, false, "linear", true});
    const auto computeTransient = crossQueueAliasGraph.create_texture({32, 32, 1, 1, "rgba8", false, false, {}, false, "linear", true});
    crossQueueAliasGraph.add_pass("independent_graphics_write", {{graphicsTransient, shinkou::render::ResourceUsage::ShaderWrite}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Graphics);
    crossQueueAliasGraph.add_pass("independent_compute_write", {{computeTransient, shinkou::render::ResourceUsage::StorageWrite}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Compute);
    if (!crossQueueAliasGraph.compile(&error) ||
        crossQueueAliasGraph.physical_resource(graphicsTransient).id == crossQueueAliasGraph.physical_resource(computeTransient).id) {
        std::cerr << "cross-queue transient alias ordering contract failed\n";
        return 70;
    }
    {
        using namespace shinkou::render;
        TextureDesc desc;
        desc.storage = true;
        // A last or first pass on the same queue does not order an independent
        // reader on another queue. Exercise both ends of the alias interval.
        for (const bool concurrentOldReaders : {false, true}) {
            RenderGraph overlap;
            const auto old = overlap.create_texture(desc);
            const auto next = overlap.create_texture(desc);
            const auto first = overlap.add_pass(
                "first", {{old, concurrentOldReaders ? ResourceUsage::ShaderRead
                                                     : ResourceUsage::StorageWrite}},
                {}, RenderQueue::Graphics);
            overlap.add_pass("local_read", {{concurrentOldReaders ? old : next,
                                             ResourceUsage::ShaderRead}},
                             {}, concurrentOldReaders ? RenderQueue::Compute : RenderQueue::Graphics);
            const auto last = overlap.add_pass(
                "last", {{next, concurrentOldReaders ? ResourceUsage::StorageWrite
                                                      : ResourceUsage::ShaderRead}},
                {}, RenderQueue::Compute);
            if (!overlap.compile(&error) || overlap.alias_plan().aliasCount != 0 ||
                !overlap.add_dependency(first, last) || !overlap.compile(&error) ||
                overlap.alias_plan().aliasCount != 1) {
                std::cerr << "aliasing ignored an independent reader or a queue wait\n";
                return 120;
            }
        }
        RenderGraph transitive;
        const auto first = transitive.create_texture(desc);
        const auto second = transitive.create_texture(desc);
        const auto third = transitive.create_texture(desc);
        const auto producer = transitive.add_pass(
            "producer", {{first, ResourceUsage::StorageWrite}}, {}, RenderQueue::Graphics);
        const auto bridge = transitive.add_pass("bridge", std::vector<ResourceAccess>{}, {},
                                                RenderQueue::Compute);
        const auto copy = transitive.add_pass(
            "copy", {{second, ResourceUsage::CopyDestination}}, {}, RenderQueue::Copy);
        transitive.add_pass("tail", {{third, ResourceUsage::CopyDestination}}, {},
                            RenderQueue::Copy);
        if (!transitive.add_dependency(producer, bridge) ||
            !transitive.add_dependency(bridge, copy) || !transitive.compile(&error) ||
            transitive.alias_plan().aliasCount != 2 ||
            transitive.physical_resource(third).id != first.id) {
            std::cerr << "transitive queue waits failed to permit a safe alias chain\n";
            return 121;
        }
    }
    {
        using namespace shinkou::render;
        RenderGraph many;
        std::vector<ResourceAccess> producer, consumer;
        for (unsigned i = 0; i < 64; ++i) {
            const auto shared = many.create_buffer({64, 16, false, false, {}, false, true, true});
            producer.push_back({shared, i >= 62 ? ResourceUsage::StorageWrite : ResourceUsage::StorageRead});
            consumer.insert(consumer.begin(), {shared, ResourceUsage::StorageRead});
        }
        many.add_pass("wide graphics", producer, {}, RenderQueue::Graphics);
        many.add_pass("wide compute", consumer, {}, RenderQueue::Compute);
        if (!many.compile(&error) || many.queue_dependencies().size() != 1 ||
            many.queue_dependencies().front().resource.id != producer[62].resource.id) {
            std::cerr << "wide cross-queue dependency lost its first producer write\n";
            return 136;
        }
    }
    shinkou::render::RenderGraph crossQueueSyncGraph;
    const auto sharedQueueResource = crossQueueSyncGraph.create_texture({32, 32, 1, 1, "rgba8", false, false, {}, false, "linear", true});
    crossQueueSyncGraph.add_pass("graphics_producer", {{sharedQueueResource, shinkou::render::ResourceUsage::ShaderWrite}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Graphics);
    crossQueueSyncGraph.add_pass("compute_consumer", {{sharedQueueResource, shinkou::render::ResourceUsage::StorageRead}},
        [](auto&, const auto&) {}, shinkou::render::RenderQueue::Compute);
    if (!crossQueueSyncGraph.compile(&error) || crossQueueSyncGraph.queue_dependencies().empty() ||
        crossQueueSyncGraph.queue_batches().size() != 2 || crossQueueSyncGraph.queue_batches()[1].waitBatches.size() != 1) {
        std::cerr << "cross-queue write/read semaphore contract failed\n";
        return 71;
    }
    const auto invalidStorageMaterial = renderer.create_material({"invalid_storage_material", recreatedPipeline,
        {{"storage", runtimeTexture, shinkou::render::DescriptorType::StorageTexture, 0, 0}}, false});
    if (invalidStorageMaterial) {
        std::cerr << "storage descriptor contract was not enforced\n";
        return 52;
    }
    auto validationBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Vulkan);
    if (!validationBackend || !validationBackend->initialize({nullptr, 1, 1, true, true})) {
        std::cerr << "Vulkan validation-capable backend failed to initialize without a window\n";
        return 54;
    }
    auto runHeadlessFrame = [&](shinkou::render::BackendApi api, const char* name) {
        auto headlessBackend = shinkou::render::create_backend(api);
        if (!headlessBackend || !headlessBackend->initialize({nullptr, 64, 64, false, false})) return true;
        shinkou::render::RenderGraph headlessGraph;
        const auto target = headlessGraph.create_texture({64, 64, 1, 1, "rgba8", true, false, {}});
        headlessGraph.add_pass("headless_target", {{target, shinkou::render::ResourceUsage::ColorAttachment}},
            [](auto& backend, const auto&) { backend.set_viewport(0.0f, 0.0f, 64.0f, 64.0f); });
        std::string headlessError;
        if (!headlessGraph.compile(&headlessError)) {
            std::cerr << name << " headless graph compile failed: " << headlessError << '\n';
            return false;
        }
        for (int frame = 0; frame < 3; ++frame) {
            headlessGraph.execute(*headlessBackend, &headlessError);
            if (!headlessError.empty()) break;
        }
        if (!headlessError.empty() || headlessBackend->stats().frames != 3 ||
            headlessBackend->stats().passes != 3 || headlessBackend->stats().queueSubmissions != 3) {
            const auto stats = headlessBackend->stats();
            std::cerr << name << " headless frame submission failed: " << headlessError
                << " frames=" << stats.frames << " passes=" << stats.passes
                << " submissions=" << stats.queueSubmissions << '\n';
            return false;
        }
        shinkou::render::RenderGraph transitionGraph;
        const auto transitionTexture = transitionGraph.create_texture({32, 32, 1, 1, "rgba8", true, false, {}});
        transitionGraph.add_pass("transition_write", {{transitionTexture, shinkou::render::ResourceUsage::ColorAttachment}},
            [](auto&, const auto&) {});
        transitionGraph.add_pass("transition_read", {{transitionTexture, shinkou::render::ResourceUsage::ShaderRead}},
            [](auto&, const auto&) {});
        std::string transitionError;
        if (!transitionGraph.compile(&transitionError)) return false;
        const auto beforeBarriers = headlessBackend->stats().barriers;
        transitionGraph.execute(*headlessBackend, &transitionError);
        if (!transitionError.empty() || headlessBackend->stats().barriers - beforeBarriers < 2) {
            std::cerr << name << " backend state transition validation failed: " << transitionError
                << " barriers=" << (headlessBackend->stats().barriers - beforeBarriers) << '\n';
            return false;
        }
        headlessBackend->wait_idle();
        return true;
    };
    if (!runHeadlessFrame(shinkou::render::BackendApi::DirectX11, "DX11") ||
        !runHeadlessFrame(shinkou::render::BackendApi::DirectX12, "DX12") ||
        !runHeadlessFrame(shinkou::render::BackendApi::Vulkan, "Vulkan")) return 72;
    auto crossQueueBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Vulkan);
    if (crossQueueBackend && crossQueueBackend->initialize({nullptr, 64, 64, false, true})) {
        shinkou::render::RenderGraph crossQueueRuntime;
        std::string crossQueueError;
        const auto sharedBuffer = crossQueueRuntime.create_buffer({256, 16, false, false, {}, false, false, true});
        crossQueueRuntime.add_pass("graphics_write", {{sharedBuffer, shinkou::render::ResourceUsage::ShaderWrite}},
            [](auto&, const auto&) {}, shinkou::render::RenderQueue::Graphics);
        crossQueueRuntime.add_pass("compute_read", {{sharedBuffer, shinkou::render::ResourceUsage::StorageRead}},
            [](auto&, const auto&) {}, shinkou::render::RenderQueue::Compute);
        if (!crossQueueRuntime.compile(&crossQueueError)) {
            std::cerr << "Vulkan cross-queue graph compile failed: " << crossQueueError << '\n';
            return 73;
        }
        for (int frame = 0; frame < 4; ++frame) crossQueueRuntime.execute(*crossQueueBackend, &crossQueueError);
        const auto crossQueueStats = crossQueueBackend->stats();
        if (!crossQueueError.empty() || crossQueueStats.queueSubmissions != 8 ||
            (crossQueueBackend->capabilities().supportsValidation && crossQueueStats.validationMessages != 0)) {
            std::cerr << "Vulkan cross-queue runtime validation failed: " << crossQueueError
                << " submissions=" << crossQueueStats.queueSubmissions
                << " validation=" << crossQueueStats.validationMessages << '\n';
            for (const auto& diagnostic : crossQueueStats.validationDiagnostics) std::cerr << diagnostic << '\n';
            return 74;
        }
        crossQueueBackend->wait_idle();
    }
    auto copyQueueBackend = shinkou::render::create_backend(shinkou::render::BackendApi::Vulkan);
    if (copyQueueBackend && copyQueueBackend->initialize({nullptr, 64, 64, false, true})) {
        shinkou::render::RenderGraph copyQueueRuntime;
        std::string copyQueueError;
        const auto copyBuffer = copyQueueRuntime.create_buffer({256, 16, false, false, {}, false, false, true});
        copyQueueRuntime.add_pass("copy_producer", {{copyBuffer, shinkou::render::ResourceUsage::CopyDestination}},
            [](auto&, const auto&) {}, shinkou::render::RenderQueue::Copy);
        copyQueueRuntime.add_pass("compute_consumer", {{copyBuffer, shinkou::render::ResourceUsage::StorageRead}},
            [](auto&, const auto&) {}, shinkou::render::RenderQueue::Compute);
        if (!copyQueueRuntime.compile(&copyQueueError)) {
            std::cerr << "Vulkan copy-queue graph compile failed: " << copyQueueError << '\n';
            return 75;
        }
        for (int frame = 0; frame < 3; ++frame) copyQueueRuntime.execute(*copyQueueBackend, &copyQueueError);
        const auto copyQueueStats = copyQueueBackend->stats();
        if (!copyQueueError.empty() || copyQueueStats.queueSubmissions != 6 ||
            (copyQueueBackend->capabilities().supportsValidation && copyQueueStats.validationMessages != 0)) {
            std::cerr << "Vulkan copy-queue runtime validation failed: " << copyQueueError
                << " submissions=" << copyQueueStats.queueSubmissions
                << " validation=" << copyQueueStats.validationMessages << '\n';
            for (const auto& diagnostic : copyQueueStats.validationDiagnostics) std::cerr << diagnostic << '\n';
            return 76;
        }
        copyQueueBackend->wait_idle();
    }
    return 0;
}
