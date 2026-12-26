#pragma once

#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/SkinningRenderer.h"

namespace shinkou::render {
class StandardRenderPipeline;
}

namespace shinkou::components {

// Picking and diagnostics can resolve a submitted entity without retaining an
// authoring pointer. The render proxy belongs exclusively to its component.
struct RenderOwner {
    ObjectId object{};
    ComponentId component{};
};

class RenderProxyComponent : public Component {
    Entity entity_{};

  protected:
    RenderProxyComponent() = default;
    RenderProxyComponent(const RenderProxyComponent &) = delete;
    RenderProxyComponent &operator=(const RenderProxyComponent &) = delete;
    void on_disable() override;
    void on_detach() override { retire(); }
    void retire();
    template <class T> void publish(const T &data);

  public:
    Entity render_entity() const noexcept { return entity_; }
};

class MeshRendererComponent final : public RenderProxyComponent {
  public:
    std::string meshAsset;
    // Borrowed handles. An enabled Material component overrides mesh.material.
    render::MeshRendererComponent mesh{};
    std::string_view type_name() const noexcept override { return "MeshRenderer"; }
    // Reject invalid buffers and subranges without losing a working binding.
    bool bind_mesh(const render::Renderer &, render::ResourceHandle vertices,
                   render::ResourceHandle indices, std::uint32_t count,
                   std::uint32_t firstIndex = 0, std::int32_t vertexOffset = 0);

  protected:
    void define_properties(PropertyBuilder &) override;

  private:
    friend void sync_render_components(World &);
    void sync();
};

class LightComponent final : public RenderProxyComponent {
  public:
    render::LightComponent light{};
    std::string_view type_name() const noexcept override { return "Light"; }

  protected:
    void define_properties(PropertyBuilder &) override;

  private:
    friend void sync_render_components(World &);
    void sync();
};

class ShaderComponent final : public Component {
  public:
    // Resolve the project asset to a factory before calling MaterialComponent::build.
    // An empty asset and program select the pipeline's built-in PBR shader.
    std::string shaderAsset;
    render::ForwardMaterialProgram program{};
    std::string_view type_name() const noexcept override { return "Shader"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

class MaterialComponent final : public Component {
    render::ResourceHandle handle_{};
    template <class Library> bool build_material(render::Renderer &, Library &);

  public:
    render::PbrMaterialDesc material{};
    std::string_view type_name() const noexcept override { return "Material"; }
    render::ResourceHandle handle() const noexcept { return handle_; }
    bool bind(const render::Renderer &, render::ResourceHandle materialHandle);
    // Build on load or after edits, never per frame. The library/pipeline owns
    // all created resources until release(). A failed build keeps the old one.
    bool build(render::Renderer &, render::PbrMaterialLibrary &);
    bool build(render::Renderer &, render::StandardRenderPipeline &);

  protected:
    void define_properties(PropertyBuilder &) override;
};

class SkinnedMeshComponent final : public Component {
  public:
    std::string skinAsset;
    std::shared_ptr<const animation::SkinBinding> binding;
    // Leave empty to follow the Animator on the same object.
    std::shared_ptr<const animation::Pose> pose;
    render::SkinningMode mode{render::SkinningMode::Automatic};
    std::string_view type_name() const noexcept override { return "SkinnedMesh"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

// One cache per view, paired with a SkinningRenderer. Call sync before
// build_world/extract and clear before releasing or replacing the pipeline.
class SkinningBindings {
    struct Entry {
        std::shared_ptr<const animation::SkinBinding> binding;
        std::uint32_t vertices{};
        render::SkinningMode mode{};
        bool seen{};
    };
    std::unordered_map<Entity, Entry, EntityHash> entries_;
    std::uint64_t worldId_{};

  public:
    SkinningBindings() = default;
    SkinningBindings(const SkinningBindings &) = delete;
    SkinningBindings &operator=(const SkinningBindings &) = delete;
    bool sync(World &, render::Renderer &, render::SkinningRenderer &);
    bool clear(render::Renderer &, render::SkinningRenderer &);
    std::size_t size() const noexcept { return entries_.size(); }
};

void register_render_components(World &);
// Main-thread structural change point after transforms and before extraction.
void sync_render_components(World &);

} // namespace shinkou::components
