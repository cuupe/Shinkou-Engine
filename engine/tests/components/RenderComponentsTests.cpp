#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/components/GameComponents.h"
#include "shinkou/render/BuiltinShaders.h"
#include "shinkou/render/Renderer.h"
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

bool factoryCalled{};
render::ShaderDesc fragment(render::BackendApi api, bool coverage) {
    factoryCalled = true;
    auto desc = render::builtin_pbr_shader(api, render::ShaderStage::Fragment);
    desc.name = coverage ? "component_mask" : "component_opaque";
    return desc;
}

void test_skin(World &world, GameObject &object, render::Renderer &renderer) {
    animation::AnimationAsset asset;
    asset.skeleton.parents = {animation::InvalidBone};
    asset.skeleton.names = {"Root"};
    asset.skeleton.inverseBindMatrices = {math::Mat4::Identity()};
    asset.skeleton.bindPose.resize(1);
    asset.clip.resize_tracks(1);
    asset.clip.set_duration(1);
    asset.clip.track(0).positions = {{0, {}}, {1, {4, 0, 0}}};
    animation::SkinWeights weight;
    weight.count = 1;
    weight.weights[0] = 1;
    auto binding = std::make_shared<animation::SkinBinding>();
    check(binding->bind(asset.skeleton, {{0}}, {weight, weight, {}}), "skin asset");
    auto *animator = object.add_component<AnimatorComponent>();
    check(animator && animator->bind(animation::AnimationResource::publish(std::move(asset))),
          "bind animator");
    auto *skin = object.add_component<SkinnedMeshComponent>();
    check(skin && !skin->set_property("mode", std::uint64_t{3}), "skin mode validation");
    skin->binding = binding;
    skin->mode = render::SkinningMode::Cpu;

    render::SkinningRenderer view;
    render::RenderScene scene;
    SkinningBindings bindings;
    for (int frame = 1; frame <= 2; ++frame) {
        world.update(.25f);
        renderer.begin_graph();
        check(bindings.sync(world, renderer, view) && bindings.size() == 1, "bind/update skin");
        check(view.extract(renderer, world, scene, 1) && scene.meshes().size() == 1 &&
                  scene.meshes()[0].skinned,
              "extract skin");
        const auto *desc = std::get_if<render::BufferDesc>(
            renderer.resource_description(scene.meshes()[0].vertexBuffer));
        check(desc && desc->initialData.size() == 3 * sizeof(render::PbrMeshVertex), "skin output");
        render::PbrMeshVertex v;
        std::memcpy(&v, desc->initialData.data(), sizeof(v));
        check(v.position.x == frame + 1, "animated pose reached vertex buffer");
        view.complete_frame(true);
    }
    skin->pose = std::make_shared<animation::Pose>();
    check(!bindings.sync(world, renderer, view), "reject incompatible pose");
    skin->pose.reset();
    check(bindings.sync(world, renderer, view), "recover valid animator");
    object.remove_component<SkinnedMeshComponent>();
    check(bindings.sync(world, renderer, view) && bindings.size() == 0, "release removed skin");
    check(bindings.clear(renderer, view), "clear view");
    view.release(renderer);
}

void run() {
    render::Renderer renderer(render::BackendApi::Null);
    render::PbrMaterialLibrary materials;
    check(renderer.initialize() && materials.initialize(renderer), "initialize null renderer");
    render::PbrMeshVertex vertices[3]{};
    vertices[0].position.x = 1;
    render::BufferDesc vb;
    vb.size = sizeof(vertices);
    vb.stride = sizeof(vertices[0]);
    vb.vertexBuffer = true;
    vb.initialData.resize(vb.size);
    std::memcpy(vb.initialData.data(), vertices, vb.size);
    render::BufferDesc ib;
    ib.size = 6 * sizeof(std::uint32_t);
    ib.stride = sizeof(std::uint32_t);
    ib.indexBuffer = true;
    const auto vertex = renderer.create_buffer(vb);
    const auto index = renderer.create_buffer(ib);

    World world;
    auto &root = world.create_object("Root", ObjectStorage::Ecs);
    auto &object = root.create_child("Mesh");
    root.transform_component()->set_position({2, 0, 0});
    object.transform_component()->set_position({3, 0, 0});
    check(object.add_component("MeshRenderer") && object.add_component("Material") &&
              object.add_component("Shader") && root.add_component("Light"),
          "register render components");
    auto &mesh = *object.get_component<MeshRendererComponent>();
    auto &material = *object.get_component<MaterialComponent>();
    auto &shader = *object.get_component<ShaderComponent>();
    auto &light = *root.get_component<LightComponent>();
    check(mesh.bind_mesh(renderer, vertex, index, 3, 3) &&
              !mesh.bind_mesh(renderer, index, vertex, 3) &&
              !mesh.bind_mesh(renderer, vertex, index, 3, UINT32_MAX) && mesh.mesh.firstIndex == 3,
          "transactional mesh range binding");
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    check(!material.set_property("metallic", 1.1) &&
              !material.set_property("baseColor", math::Vec3{nan, 0, 0}) &&
              material.set_property("roughness", .5) && material.material.roughness == .5f,
          "material properties");
    shader.shaderAsset = "test_fragment";
    check(!material.build(renderer, materials), "unresolved shader");
    ComponentResources assets;
    assets.shaders[shader.shaderAsset].fragment = fragment;
    assets.shaders[shader.shaderAsset].constants = {{1, 2, 3, 4}};
    mesh.meshAsset = "robot";
    std::string error;
    check(!assets.bind(object, renderer, error) && !shader.program.fragment &&
              error.find("robot") != std::string::npos, "no partial resource binding");
    assets.meshes["robot"] = {vertex, index, {}, 3, 3};
    check(assets.bind(object, renderer, error) && error.empty() &&
              shader.program.fragment == fragment && mesh.mesh.firstIndex == 3,
          "resolve mesh and shader");
    check(material.build(renderer, materials) && factoryCalled, "create custom material");
    const auto handle = material.handle();
    auto *sprite = object.add_component<SpriteRendererComponent>();
    sprite->materialAsset = "atlas";
    assets.atlases["atlas"] = handle;
    check(assets.bind(object, renderer, error) && sprite->sprite.style.material.id == handle.id,
          "resolve sprite material");
    shader.program.constants[0].x = nan;
    check(!material.build(renderer, materials) && !material.bind(renderer, index) &&
              material.handle().id == handle.id,
          "keep working material on failure");
    check(light.set_property("type", std::uint64_t{2}) &&
              !light.set_property("type", std::uint64_t{3}) &&
              !light.set_property("color", math::Vec3{-1, 1, 1}),
          "light properties");
    world.update(0);
    render::RenderScene scene;
    scene.extract(world, renderer);
    check(!object.has_ecs_entity() && scene.meshes().size() == 1 && scene.lights().size() == 1 &&
              scene.meshes()[0].transform.m[12] == 5 && scene.meshes()[0].firstIndex == 3 &&
              scene.meshes()[0].material.id == handle.id &&
              scene.lights()[0].transform.position.x == 2,
          "mixed hierarchy");
    const auto proxy = mesh.render_entity();
    check(world.ecs().get<RenderOwner>(proxy).object == object.id(), "resolve render owner");
    const auto revision = world.ecs().store().structure_version();
    world.update(0);
    check(world.ecs().store().structure_version() == revision && mesh.render_entity() == proxy,
          "stable proxy");
    object.set_storage(ObjectStorage::Ecs);
    auto &native = object.add_ecs_component<render::MeshRendererComponent>();
    native.indexCount = 123;
    world.update(0);
    check(mesh.render_entity() == proxy &&
              object.get_ecs_component<render::MeshRendererComponent>()->indexCount == 123,
          "preserve native mesh");
    object.set_storage(ObjectStorage::Regular);
    world.ecs().destroy(proxy);
    world.update(0);
    check(world.ecs().valid(mesh.render_entity()) && mesh.render_entity() != proxy,
          "recover externally retired proxy");
    light.light.innerCone = 1;
    mesh.set_enabled(false);
    world.update(0);
    scene.extract(world, renderer);
    check(scene.meshes().empty() && scene.lights().empty(), "disabled mesh and invalid cone");
    mesh.set_enabled(true);
    light.light.innerCone = .2f;
    root.set_active(false);
    world.update(0);
    scene.extract(world, renderer);
    check(scene.meshes().empty() && scene.lights().empty(), "inactive hierarchy");
    root.set_active(true);
    world.update(0);
    test_skin(world, object, renderer);
    materials.release(renderer);
    scene.extract(world, renderer);
    check(scene.meshes().empty(), "retired material");
    const auto oldMesh = mesh.render_entity();
    const auto oldLight = light.render_entity();
    object.remove_component<MeshRendererComponent>();
    check(!world.ecs().valid(oldMesh), "retire mesh on detach");
    root.destroy();
    check(!world.ecs().valid(oldLight) && !world.ecs().alive_count(), "retire light on destroy");
    renderer.destroy_resource(index);
    renderer.destroy_resource(vertex);
}
} // namespace

int main() {
    try {
        run();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
