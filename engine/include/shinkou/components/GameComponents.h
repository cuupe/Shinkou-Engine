#pragma once

#include "shinkou/World.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/components/AudioListenerComponent.h"
#include "shinkou/components/CameraComponent.h"
#include "shinkou/components/ConstraintComponents.h"
#include "shinkou/components/GameUiComponents.h"
#include "shinkou/components/IkComponents.h"
#include "shinkou/components/InputComponents.h"
#include "shinkou/components/ReverbComponents.h"
#include "shinkou/components/TimelineComponents.h"
#include "shinkou/components/MotionComponents.h"
#include "shinkou/components/PhysicsComponents.h"
#include "shinkou/components/RenderComponents.h"
#include "shinkou/components/SpriteComponents.h"

namespace shinkou::components {
// Invoked automatically for every World, including standalone editor worlds.
void register_game_components(World &);

// A per-device lookup table populated by the host's asset loader. Call bind
// after scene instantiation or on reload, never in the update loop. Entries
// with empty keys keep the component's explicitly supplied runtime binding.
struct ComponentResources {
    struct Mesh {
        render::ResourceHandle vertices{}, indices{}, material{};
        std::uint32_t count{}, firstIndex{};
        std::int32_t vertexOffset{};
    };
    std::unordered_map<std::string, Mesh> meshes;
    std::unordered_map<std::string, render::ResourceHandle> atlases;
    std::unordered_map<std::string, render::ForwardMaterialProgram> shaders;
    std::unordered_map<std::string, std::shared_ptr<const animation::SkinBinding>> skins;
    std::unordered_map<std::string, std::shared_ptr<const animation::AnimationResource>> clips;

    // Resolve all keys before replacing any binding on this object. Build
    // MaterialComponent afterwards with the pipeline selected by the view.
    bool bind(GameObject &, const render::Renderer &, std::string &error) const;
};
} // namespace shinkou::components
