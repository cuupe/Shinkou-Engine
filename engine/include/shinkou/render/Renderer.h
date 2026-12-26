#pragma once

#include "shinkou/render/RenderGraph.h"
#include "shinkou/render/ShaderCompiler.h"
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace shinkou::render {
class Renderer {
    // Internal factory access only. Native handles stay inside the render module.
    friend class RayLighting;
    friend class DlssGraphBackend;
    std::unique_ptr<IRenderBackend> backend_;
    RenderGraph graph_;

  public:
    struct PersistentResource {
        ResourceHandle handle;
        ResourceDesc description;
        // Cached create_* calls alias one legacy owner. Each independent
        // acquire_* call holds an additional reference until release_resource.
        std::size_t sharedOwners{};
        bool cachedOwner{};
        std::uint8_t trackedShaderSlots{};
        std::size_t incomingReferences{};
        std::uint64_t dataRevision{}, gpuWrite{};
    };

  private:
    // Stable iterators allow constant-time unlink and ordered device recovery.
    std::list<PersistentResource> persistentResources_;
    std::unordered_map<std::uint32_t, std::list<PersistentResource>::iterator> persistentIndex_;
    std::unordered_map<std::uint32_t, std::vector<ShaderBinding>> pipelineBindings_;
    std::unordered_map<std::string, ResourceHandle> pipelineCache_;
    std::unordered_map<std::string, ResourceHandle> shaderCache_;
    struct PersistentBindlessTable {
        BindlessTableDesc description{};
        BindlessTableHandle handle{};
        BindlessTableHandle backendHandle{};
        std::unordered_map<std::uint32_t, ResourceHandle> entries;
    };
    std::vector<PersistentBindlessTable> persistentBindlessTables_;
    // Persistent renderer resources use a separate namespace from graph-owned
    // transient resources (0x80000000..0xffffffff).
    std::uint32_t nextPersistentResource_{0x40000000u};
    std::uint32_t nextPersistentBindlessTable_{0x40000000u};
    ImDrawData *imguiDrawData_{nullptr};
    bool imguiReady_{false};
    bool initialized_{false};
    std::uint64_t deviceGeneration_{};
    std::uint64_t nextDataRevision_{1};
    bool editorFrameActive_{false};
    EditorViewportSeam editorViewport_{};
    std::string lastError_;
    BackendApi api_{BackendApi::Null};
    RenderBackendConfig config_{};
    ResourceHandle allocate_persistent_resource(ResourceKind kind) noexcept;
    ResourceHandle register_resource(ResourceKind kind, ResourceDesc description);
    void track_dependencies(PersistentResource &owner, bool add) noexcept;
    bool validate_material_bindings(const MaterialDesc &description, std::string &error);
    PersistentResource *find_persistent_resource(ResourceHandle handle) noexcept;
    const PersistentResource *find_persistent_resource(ResourceHandle handle) const noexcept;
    void track_graph_writes(const RenderGraph &) noexcept;
    BufferDesc *upload_buffer(const BufferUpdate &update, bool exchange);
    bool restore_persistent_state(IRenderBackend &backend);
    ResourceHandle cached_shader(const ShaderDesc &);
    ResourceHandle cached_pipeline(const PipelineDesc &);
    ResourceHandle claim_program(ResourceHandle, bool shared);

  public:
    explicit Renderer(BackendApi api = BackendApi::Null, RenderBackendConfig config = {});
    ~Renderer();
    bool initialize();
    // Release the device and swapchain while retaining persistent resource descriptions.
    void shutdown();
    bool initialize_imgui();
    bool new_imgui_frame();
    void invalidate_imgui_fonts();
    std::uint64_t imgui_texture(ResourceHandle texture);
    void shutdown_imgui();
    bool imgui_ready() const noexcept {
        return imguiReady_;
    }
    void set_imgui_draw_data(ImDrawData *drawData) noexcept {
        imguiDrawData_ = drawData;
    }
    // Starts a per-frame editor contract. A RenderView integration must call
    // set_editor_viewport() after this and before adding scene passes. The
    // contract is cleared at the next editor frame so stale geometry cannot
    // accidentally render after a resize or dock-layout change.
    void begin_editor_frame() noexcept;
    bool set_editor_viewport(EditorViewportSeam seam);
    void clear_editor_viewport() noexcept;
    const EditorViewportSeam &editor_viewport() const noexcept {
        return editorViewport_;
    }
    bool editor_frame_active() const noexcept {
        return editorFrameActive_;
    }
    bool recover();
    // Synchronous batch query, called outside a render pass on the submission thread.
    RayResults trace_rays(const RayScene &, const std::vector<TraceRay> &,
                          RayPolicy policy = RayPolicy::RequireHardware);
    // Persistent handles survive recovery, but GPU history and vendor contexts do not.
    std::uint64_t device_generation() const noexcept {
        return deviceGeneration_;
    }
    bool resize(std::uint32_t width, std::uint32_t height);
    void set_config(RenderBackendConfig config);
    void begin_graph();
    RenderGraph &graph() noexcept {
        return graph_;
    }
    const RenderGraph &graph() const noexcept {
        return graph_;
    }
    ResourceHandle create_texture(const TextureDesc &description);
    ResourceHandle create_sampler(const SamplerDesc &description);
    ResourceHandle create_depth_stencil(const TextureDesc &description);
    ResourceHandle create_buffer(const BufferDesc &description);
    ResourceHandle create_shader(const ShaderDesc &description);
    bool reload_shader(ResourceHandle shader, const ShaderDesc &description);
    ResourceHandle create_pipeline(const PipelineDesc &description);
    // Independent renderers sharing this device should acquire one reference
    // per program and pair each successful acquisition with release_resource.
    // Existing create_* / destroy_resource calls retain their cache semantics.
    ResourceHandle acquire_shader(const ShaderDesc &);
    ResourceHandle acquire_pipeline(const PipelineDesc &);
    void release_resource(ResourceHandle);
    // Borrow the merged layout until pipeline release or shader reload.
    // An empty layout means reflection is unavailable. Null signals failure.
    const std::vector<ShaderBinding> *pipeline_bindings(ResourceHandle handle);
    ResourceHandle create_material(const MaterialDesc &description);
    bool update_material(ResourceHandle material, const MaterialDesc &description);
    bool update_material_binding(ResourceHandle material, const DescriptorBinding &binding);
    const ResourceDesc *resource_description(ResourceHandle handle) const noexcept;
    // Identifies retained buffer/texture bytes within this renderer. GPU-only
    // writes never change a CPU snapshot. A missing resource returns zero.
    std::uint64_t retained_data_revision(ResourceHandle handle) const noexcept;
    // Conservative submission stamp. Zero means no graph write has been observed.
    // A GPU write does not refresh the retained CPU bytes.
    std::uint64_t last_gpu_write(ResourceHandle handle) const noexcept;
    void destroy_resource(ResourceHandle handle);
    bool update_buffer(const BufferUpdate &update);
    // Full uploads only. Requires a complete retained CPU copy. On success
    // update.data owns the previous bytes for reuse; failure leaves both intact.
    bool update_buffer_and_swap(BufferUpdate &update);
    bool update_texture(const TextureUpdate &update);
    // Replace a complete BC mip chain without changing material handles.
    bool replace_texture_mips(ResourceHandle texture, TextureDesc description);
    bool read_texture(const TextureReadbackRequest &request, TextureReadback &result);
    bool generate_mips(ResourceHandle texture);
    BindlessTableHandle create_bindless_table(const BindlessTableDesc &description);
    bool update_bindless(BindlessTableHandle table, std::uint32_t slot, ResourceHandle resource,
                         DescriptorType type = DescriptorType::Texture);
    void destroy_bindless_table(BindlessTableHandle table);
    void bind_bindless_table(BindlessTableHandle table);
    const std::string &last_error() const noexcept {
        return lastError_;
    }
    const RenderCapabilities capabilities() const noexcept;
    const RenderStats stats() const noexcept;
    GpuTimeSample gpu_time_sample() const noexcept {
        return initialized_ ? backend_->gpu_time_sample() : GpuTimeSample{};
    }
    bool prepare_upscaler(AntiAliasing provider, UpscaleQuality quality, unsigned width, unsigned height,
                           unsigned &w, unsigned &h, std::string &error) {
        return initialized_ && backend_->prepare_upscaler(provider, quality, width, height, w, h, error);
    }
    bool dlss_resolution(DlssMode mode, std::uint32_t width, std::uint32_t height,
                         std::uint32_t &inputWidth, std::uint32_t &inputHeight) {
        return initialized_ && backend_->dlss_resolution(mode, width, height, inputWidth, inputHeight);
    }
    // Executes an explicitly supplied graph through the active renderer. This
    // is the public graph seam for tools and tests; callers do not need (and
    // must not obtain) the concrete backend object.
    bool execute_graph(RenderGraph &graph, std::string *error = nullptr,
                       jobs::JobSystem *recordingJobs = nullptr);
    // High-level UI capture seam. Upper layers must not reach through the
    // renderer to call backend-specific services directly.
    void request_ui_capture() noexcept;
    // Waits for submitted GPU work before callers release or replace resources.
    // This keeps resource-lifetime synchronization inside the renderer facade
    // instead of exposing a concrete backend to tools and examples.
    void wait_idle() noexcept;
    // Borrow an existing pool for software recording during this call only.
    void submit(jobs::JobSystem *recordingJobs = nullptr);
};
} // namespace shinkou::render
