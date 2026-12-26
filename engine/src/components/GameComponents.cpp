#include "shinkou/components/GameComponents.h"
#include "shinkou/render/Renderer.h"

namespace shinkou::components {
void register_game_components(World &world) {
    register_motion_components(world);
    register_animation_components(world);
    register_constraint_components(world);
    register_game_ui_components(world);
    register_ik_components(world);
    register_input_components(world);
    register_reverb_components(world);
    register_timeline_components(world);
    register_render_components(world);
    register_sprite_components(world);
    register_physics_components(world);
}

bool ComponentResources::bind(GameObject &object, const render::Renderer &renderer,
                              std::string &error) const {
    error.clear();
    auto *mesh = object.get_component<MeshRendererComponent>();
    auto *shader = object.get_component<ShaderComponent>();
    auto *skin = object.get_component<SkinnedMeshComponent>();
    auto *animator = object.get_component<AnimatorComponent>();
    auto *sprite = object.get_component<SpriteRendererComponent>();
    auto *map = object.get_component<TilemapComponent>();
    auto *emitter = object.get_component<ParticleEmitter2DComponent>();
    const auto fail = [&](const char *kind, const std::string &key) {
        error = std::string("Missing or invalid ") + kind + " '" + key + "' on " +
                std::string(object.name());
        return false;
    };
    const auto material = [&](render::ResourceHandle handle) {
        return handle && handle.kind == render::ResourceKind::Material &&
               std::get_if<render::MaterialDesc>(renderer.resource_description(handle));
    };
    const auto checkAtlas = [&](const auto *component) {
        if (!component || component->materialAsset.empty())
            return true;
        const auto it = atlases.find(component->materialAsset);
        return (it != atlases.end() && material(it->second)) ||
               fail("atlas", component->materialAsset);
    };
    if (!checkAtlas(sprite) || !checkAtlas(map) || !checkAtlas(emitter))
        return false;
    if (animator && !animator->asset.empty()) {
        const auto it = clips.find(animator->asset);
        if (it == clips.end() || !it->second)
            return fail("animation", animator->asset);
    }
    if (skin && !skin->skinAsset.empty()) {
        const auto it = skins.find(skin->skinAsset);
        if (it == skins.end() || !it->second)
            return fail("skin", skin->skinAsset);
    }
    if (shader && !shader->shaderAsset.empty()) {
        const auto it = shaders.find(shader->shaderAsset);
        if (it == shaders.end() || !it->second.fragment)
            return fail("shader", shader->shaderAsset);
    }
    if (mesh && !mesh->meshAsset.empty()) {
        const auto it = meshes.find(mesh->meshAsset);
        if (it == meshes.end())
            return fail("mesh", mesh->meshAsset);
        const auto &m = it->second;
        if ((m.material && !material(m.material)) ||
            !mesh->bind_mesh(renderer, m.vertices, m.indices, m.count, m.firstIndex, m.vertexOffset))
            return fail("mesh", mesh->meshAsset);
        mesh->mesh.material = m.material;
    }
    if (animator && !animator->asset.empty())
        animator->bind(clips.at(animator->asset));
    if (skin && !skin->skinAsset.empty())
        skin->binding = skins.at(skin->skinAsset);
    if (shader && !shader->shaderAsset.empty())
        shader->program = shaders.at(shader->shaderAsset);
    if (sprite && !sprite->materialAsset.empty())
        sprite->sprite.style.material = atlases.at(sprite->materialAsset);
    if (map && !map->materialAsset.empty())
        map->style.material = atlases.at(map->materialAsset);
    if (emitter && !emitter->materialAsset.empty())
        emitter->sprite.style.material = atlases.at(emitter->materialAsset);
    return true;
}
} // namespace shinkou::components
