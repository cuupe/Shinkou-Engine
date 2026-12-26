#include "shinkou/components/RenderComponents.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/StandardRenderPipeline.h"

namespace shinkou::components {
namespace {
bool valid_color(math::Vec3 value) {
    return math::IsFinite(value.x) && math::IsFinite(value.y) && math::IsFinite(value.z) &&
           value.x >= 0 && value.y >= 0 && value.z >= 0;
}

void color_property(PropertyBuilder &builder, const char *name, math::Vec3 &color) {
    builder.add_custom(
        name, PropertyType::Vec3, [&color] { return PropertyValue{color}; },
        [&color](const PropertyValue &value) {
            const auto *next = std::get_if<math::Vec3>(&value);
            if (!next || !valid_color(*next))
                return false;
            color = *next;
            return true;
        });
}

template <class Enum>
void enum_property(PropertyBuilder &builder, const char *name, Enum &field, Enum maximum) {
    builder.add_custom(
        name, PropertyType::UnsignedInteger,
        [&field] { return PropertyValue{static_cast<std::uint64_t>(field)}; },
        [&field, maximum](const PropertyValue &value) {
            const auto *next = std::get_if<std::uint64_t>(&value);
            if (!next || *next > static_cast<std::uint64_t>(maximum))
                return false;
            field = static_cast<Enum>(*next);
            return true;
        },
        PropertyFlags::Serialized, 0, static_cast<double>(maximum), 1);
}

const render::BufferDesc *buffer(const render::Renderer &renderer, render::ResourceHandle handle) {
    if (!handle || handle.kind != render::ResourceKind::Buffer)
        return nullptr;
    return std::get_if<render::BufferDesc>(renderer.resource_description(handle));
}
} // namespace

void RenderProxyComponent::on_disable() {
    // A script can disable components in the middle of an ECS traversal.
    // Suppress extraction immediately, defer structural work to the sync point.
    auto &registry = game_object().world().ecs();
    if (auto *pose = registry.try_get<render::TransformComponent>(entity_))
        pose->visible = false;
}

void RenderProxyComponent::retire() {
    if (entity_) {
        game_object().world().ecs().destroy(entity_);
        entity_ = {};
    }
}

template <class T> void RenderProxyComponent::publish(const T &data) {
    auto &object = game_object();
    const auto *transform = object.transform_component();
    if (!transform)
        return retire();
    const auto &matrix = transform->world_matrix();
    for (float item : matrix.m)
        if (!math::IsFinite(item))
            return retire();

    auto &registry = object.world().ecs();
    auto &store = registry.store();
    if (!registry.valid(entity_)) {
        // Create the final archetype directly. This never promotes a regular
        // GameObject or clobbers a hand-written native ECS renderer.
        entity_ = registry.create(store.archetype<RenderOwner, render::TransformComponent,
                                                  ecs::LocalToWorld, T>());
        registry.get<RenderOwner>(entity_) = {object.id(), id()};
    }
    render::TransformComponent pose{transform->local, true};
    if constexpr (std::is_same_v<T, render::LightComponent>) {
        // RenderScene falls back to pose for singular or sheared matrices.
        // Preserve the world translation and compose the rotations without scale.
        pose.local.position = {matrix.m[12], matrix.m[13], matrix.m[14]};
        for (auto *parent = object.parent(); parent; parent = parent->parent())
            if (const auto *ancestor = parent->transform_component())
                pose.local.rotation = ancestor->local.rotation * pose.local.rotation;
        pose.local.rotation = math::Normalize(pose.local.rotation);
    }
    store.set(entity_, pose);
    store.set(entity_, ecs::LocalToWorld{matrix});
    store.set(entity_, data);
}

bool MeshRendererComponent::bind_mesh(const render::Renderer &renderer,
                                      render::ResourceHandle vertices,
                                      render::ResourceHandle indices, std::uint32_t count,
                                      std::uint32_t firstIndex, std::int32_t vertexOffset) {
    const auto *vb = buffer(renderer, vertices);
    const auto *ib = buffer(renderer, indices);
    if (!vb || !vb->vertexBuffer || !vb->stride || vb->size < vb->stride || !ib ||
        !ib->indexBuffer || (ib->stride != 2 && ib->stride != 4) || !count)
        return false;
    const auto capacity = ib->size / ib->stride;
    if (firstIndex > capacity || count > capacity - firstIndex)
        return false;
    mesh.vertexBuffer = vertices;
    mesh.indexBuffer = indices;
    mesh.indexCount = count;
    mesh.firstIndex = firstIndex;
    mesh.vertexOffset = vertexOffset;
    return true;
}

void MeshRendererComponent::define_properties(PropertyBuilder &builder) {
    builder.add("meshAsset", &meshAsset);
    builder.add("visible", &mesh.visible);
    builder.add("gpuDriven", &mesh.gpuDriven);
    builder.add("boundsCenter", &mesh.boundsCenter);
    builder.add("boundsRadius", &mesh.boundsRadius, PropertyFlags::Serialized, 0, 1e12, .01);
}

void MeshRendererComponent::sync() {
    if (!is_active_and_enabled() || !mesh.visible || !mesh.vertexBuffer || !mesh.indexBuffer ||
        !mesh.indexCount || mesh.vertexBuffer.kind != render::ResourceKind::Buffer ||
        mesh.indexBuffer.kind != render::ResourceKind::Buffer)
        return retire();
    auto draw = mesh;
    if (const auto *material = game_object().get_component<MaterialComponent>();
        material && material->enabled())
        draw.material = material->handle();
    if (!draw.material || draw.material.kind != render::ResourceKind::Material)
        return retire();
    publish(draw);
}

void LightComponent::define_properties(PropertyBuilder &builder) {
    enum_property(builder, "type", light.type, render::LightType::Spot);
    color_property(builder, "color", light.color);
    builder.add("intensity", &light.intensity, PropertyFlags::Serialized, 0, 1e12, .01);
    builder.add("range", &light.range, PropertyFlags::Serialized, .0001, 1e12, .01);
    builder.add("innerCone", &light.innerCone, PropertyFlags::Serialized, 0, 1, .01);
    builder.add("outerCone", &light.outerCone, PropertyFlags::Serialized, 0, 1, .01);
    builder.add("castsShadow", &light.castsShadow);
    builder.add("visible", &light.visible);
}

void LightComponent::sync() {
    if (!is_active_and_enabled() || !light.visible || light.type < render::LightType::Directional ||
        light.type > render::LightType::Spot || !render::validate_light_component(light).valid())
        return retire();
    publish(light);
}

void ShaderComponent::define_properties(PropertyBuilder &builder) {
    builder.add("shaderAsset", &shaderAsset);
    builder.add_read_only("hasProgram", PropertyType::Bool, [this] {
        return PropertyValue{program.fragment != nullptr};
    });
}

void MaterialComponent::define_properties(PropertyBuilder &builder) {
    builder.add("name", &material.name);
    auto &base = material.baseColorFactor;
    builder.add_custom(
        "baseColor", PropertyType::Vec3,
        [&base] { return PropertyValue{math::Vec3{base.x, base.y, base.z}}; },
        [&base](const PropertyValue &value) {
            const auto *next = std::get_if<math::Vec3>(&value);
            if (!next || !valid_color(*next))
                return false;
            base = {next->x, next->y, next->z, base.w};
            return true;
        });
    const auto unit = [&](const char *name, float &field) {
        builder.add(name, &field, PropertyFlags::Serialized, 0, 1, .01);
    };
    unit("opacity", base.w);
    unit("metallic", material.metallic);
    unit("roughness", material.roughness);
    unit("occlusionStrength", material.occlusionStrength);
    unit("alphaCutoff", material.alphaCutoff);
    color_property(builder, "emissive", material.emissiveFactor);
    builder.add("emissiveStrength", &material.emissiveStrength, PropertyFlags::Serialized, 0, 1e12);
    builder.add("normalScale", &material.normalScale, PropertyFlags::Serialized, 0, 1e12);
    builder.add("alphaTest", &material.alphaTest);
    builder.add("doubleSided", &material.doubleSided);
    builder.add("castsShadow", &material.castsShadow);
    builder.add("visibleInRays", &material.visibleInRays);
    builder.add("instanced", &material.instanced);
}

bool MaterialComponent::bind(const render::Renderer &renderer, render::ResourceHandle handle) {
    if (!handle || handle.kind != render::ResourceKind::Material ||
        !std::get_if<render::MaterialDesc>(renderer.resource_description(handle)))
        return false;
    handle_ = handle;
    return true;
}

template <class Library>
bool MaterialComponent::build_material(render::Renderer &renderer, Library &library) {
    const auto *owner = try_game_object();
    const auto *shader = owner ? owner->get_component<ShaderComponent>() : nullptr;
    if (!shader || !shader->enabled())
        return bind(renderer, library.create_material(renderer, material));
    if (!shader->shaderAsset.empty() && !shader->program.fragment)
        return false;
    for (const auto &v : shader->program.constants)
        if (!math::IsFinite(v.x) || !math::IsFinite(v.y) || !math::IsFinite(v.z) ||
            !math::IsFinite(v.w))
            return false;
    return bind(renderer, library.create_material(renderer, material, shader->program));
}

bool MaterialComponent::build(render::Renderer &renderer, render::PbrMaterialLibrary &library) {
    return build_material(renderer, library);
}

bool MaterialComponent::build(render::Renderer &renderer, render::StandardRenderPipeline &pipeline) {
    return build_material(renderer, pipeline);
}

void SkinnedMeshComponent::define_properties(PropertyBuilder &builder) {
    builder.add("skinAsset", &skinAsset);
    enum_property(builder, "mode", mode, render::SkinningMode::Compute);
}

bool SkinningBindings::sync(World &world, render::Renderer &renderer,
                            render::SkinningRenderer &skinning) {
    if (worldId_ != world.instance_id() && !clear(renderer, skinning))
        return false;
    worldId_ = world.instance_id();
    for (auto &entry : entries_)
        entry.second.seen = false;
    bool ok = true;
    world.each_component<SkinnedMeshComponent>([&](SkinnedMeshComponent &skin) {
        if (!ok || !skin.is_active_and_enabled() || !skin.binding)
            return;
        auto &object = skin.game_object();
        const auto *mesh = object.get_component<MeshRendererComponent>();
        if (!mesh || !mesh->is_active_and_enabled() || !world.ecs().valid(mesh->render_entity()))
            return;
        const auto *pose = skin.pose.get();
        if (!pose) {
            const auto *animator = object.get_component<AnimatorComponent>();
            const auto *player = animator && animator->enabled() ? animator->player() : nullptr;
            if (!player)
                return;
            pose = &player->pose();
        }
        const Entity entity = mesh->render_entity();
        const auto source = mesh->mesh.vertexBuffer;
        const auto it = entries_.find(entity);
        if (it == entries_.end() || it->second.binding != skin.binding ||
            it->second.vertices != source.id || it->second.mode != skin.mode) {
            ok = skinning.bind(renderer, entity, source, skin.binding, skin.mode, pose);
            if (ok)
                entries_[entity] = {skin.binding, source.id, skin.mode, true};
        } else {
            ok = skinning.set_pose(entity, *pose);
            it->second.seen = true;
        }
    });
    if (!ok)
        return false;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second.seen) {
            ++it;
            continue;
        }
        // extract() can already have reclaimed a destroyed proxy.
        if (!skinning.unbind(renderer, it->first) && !skinning.last_error().empty())
            return false;
        it = entries_.erase(it);
    }
    return true;
}

bool SkinningBindings::clear(render::Renderer &renderer, render::SkinningRenderer &skinning) {
    while (!entries_.empty()) {
        const auto it = entries_.begin();
        if (!skinning.unbind(renderer, it->first) && !skinning.last_error().empty())
            return false;
        entries_.erase(it);
    }
    worldId_ = 0;
    return true;
}

void register_render_components(World &world) {
    world.register_component_type<MeshRendererComponent>("MeshRenderer");
    world.register_component_type<LightComponent>("Light");
    world.register_component_type<MaterialComponent>("Material");
    world.register_component_type<ShaderComponent>("Shader");
    world.register_component_type<SkinnedMeshComponent>("SkinnedMesh");
}

void sync_render_components(World &world) {
    world.each_component<MeshRendererComponent>([](auto &mesh) { mesh.sync(); });
    world.each_component<LightComponent>([](auto &light) { light.sync(); });
}

} // namespace shinkou::components
