#pragma once

#include "shinkou/render/RenderScene.h"
#include <memory>

namespace shinkou::render {

// Reserve a distinct live ECS entity for each instance. Do not also attach
// MeshRendererComponent to it. The page is its immutable rendering snapshot.
struct StaticMeshInstance {
    Entity entity{};
    MeshRendererComponent mesh{};
    math::Mat4 transform{math::Mat4::Identity()}; // affine, relative to the page origin
};

class StaticMeshPage final {
    friend class RenderScene;
    struct Node {
        math::Vec3 lo, hi;
        std::uint32_t first{}, count{}; // interior: first and first+1 are children
    };
    struct Instance {
        Entity entity;
        math::Vec3 translation;
        std::uint32_t mesh, basis;
    };
    using Basis = std::array<float, 9>;
    std::vector<Instance> instances_;
    std::vector<MeshRendererComponent> meshes_;
    std::vector<Basis> bases_;
    std::vector<std::uint32_t> order_;
    std::vector<Node> nodes_;
    math::Mat4 model(const Instance &, math::Vec3 offset) const noexcept;
    StaticMeshPage() = default;

  public:
    // Pure CPU operation. May run on a loader thread. Throws invalid_argument
    // for an empty page, malformed handles or missing conservative bounds.
    static std::shared_ptr<const StaticMeshPage> build(std::vector<StaticMeshInstance> instances);
    std::size_t size() const noexcept { return instances_.size(); }
    std::size_t memory_bytes() const noexcept;
};

// Publish or replace on the world thread between frames. All represented
// instances share this absolute page origin. Proxy and detail are alternatives.
// Keep a proxy resident to cover async loads and populate page_requests().
struct StaticMeshPageComponent {
    std::shared_ptr<const StaticMeshPage> detail;
    std::shared_ptr<const StaticMeshPage> proxy;
    std::array<double, 3> origin{};
    float geometricError{};  // certified maximum displacement, in world units
    float maxPixelError{1};  // zero disables switching away from resident detail
    bool visible{true};
};

} // namespace shinkou::render
