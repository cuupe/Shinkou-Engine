#pragma once

#include "shinkou/render/RenderTypes.h"
#include "shinkou/render/DynamicResolution.h"
#include "shinkou/render/GpuFeatures.h"
#include "shinkou/render/TextureModel.h"
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct ImDrawData;

namespace shinkou::render {
enum class DisplayEncoding { SDR, ScRGB, HDR10 };
enum class DlssMode { Off, Quality, Balanced, Performance, UltraPerformance, DLAA, DLSS5Reserved };
struct UpscaleFrame {
    ResourceHandle color{}, depth{}, motion{}, output{};
    std::uint32_t width{}, height{}, outputWidth{}, outputHeight{};
    float jitterX{}, jitterY{}, deltaSeconds{};
    bool reset{};
    DlssMode mode{DlssMode::Off};
    AntiAliasing provider{AntiAliasing::DLSS};
    float cameraNear{}, cameraFar{}, verticalFov{};
};
using DlssFrame = UpscaleFrame;

struct RenderBackendConfig {
    void *nativeWindow{nullptr};
    std::uint32_t width{1280};
    std::uint32_t height{720};
    bool vsync{true};
    bool enableValidation{false};
    bool requestHDR{false};
    bool enableDlss{false};
    AdapterFilter adapter{};
    bool enableRayTracing{false};
    // Explicit APIs keep each slot's upload storage, query data and retirement fence separate.
    std::uint32_t framesInFlight{2};
};

// Editor viewport coordinates are physical client pixels with a top-left
// origin. This is deliberately independent from render::RenderView: that
// type owns camera/projection state, while this seam owns where an editor
// scene is allowed to write in the desktop editor surface.
struct EditorViewportRect {
    float x{0.0f};
    float y{0.0f};
    float width{0.0f};
    float height{0.0f};

    bool valid() const noexcept {
        return x >= 0.0f && y >= 0.0f && width > 0.0f && height > 0.0f;
    }
};

struct EditorViewportSeam {
    EditorViewportRect viewport{};
    // A zero-sized scissor inherits viewport. Otherwise it must be contained
    // by viewport and is applied in the same physical client-pixel space.
    EditorViewportRect scissor{};
    // An empty color target means the swapchain/backbuffer. A non-empty
    // target makes the scene pass target identity explicit at the graph seam.
    ResourceHandle colorTarget{};
    ResourceHandle depthTarget{};
    bool enabled{false};
    bool strictTarget{true};
};

enum class RenderDeviceState { Uninitialized, Ready, NeedsResize, Lost };

struct RenderPassContext {
    std::string_view name;
    // Borrowed immutable pass data. The graph owns these vectors for the
    // duration of execution; keeping references here avoids per-pass copies.
    const std::vector<ResourceHandle> &reads;
    const std::vector<ResourceHandle> &writes;
    const std::vector<ResourceAccess> &accesses;
    RenderQueue queue{RenderQueue::Graphics};
};

struct BufferUpdate {
    ResourceHandle buffer{};
    std::size_t offset{0};
    std::vector<std::uint8_t> data;
};

struct TextureUpdate {
    ResourceHandle texture{};
    std::uint32_t mipLevel{0};
    std::uint32_t layer{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::size_t rowPitch{0};
    std::vector<std::uint8_t> data;
    std::uint32_t x{0};
    std::uint32_t y{0};
};

using TextureSubresourceUpdate = TextureUpdate;

struct TextureReadbackRequest {
    ResourceHandle texture{};
    std::uint32_t mipLevel{0};
    std::uint32_t layer{0};
    // A zero width/height reads the full selected mip. Non-zero regions are
    // copied into a tightly packed CPU result starting at (0, 0).
    std::uint32_t x{0};
    std::uint32_t y{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::size_t maxBytes{64u * 1024u * 1024u};
};

struct TextureReadback {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::size_t rowPitch{0};
    std::vector<std::uint8_t> data;

    bool valid() const noexcept {
        return width > 0 && height > 0 && rowPitch >= static_cast<std::size_t>(width) * 4u &&
               data.size() >= rowPitch * height;
    }
};

struct RenderCapabilities {
    BackendApi api{BackendApi::Null};
    bool deviceReady{false};
    RenderDeviceState deviceState{RenderDeviceState::Uninitialized};
    // Optional game debug adapter. Editor rendering is independent of ImGui.
    bool supportsImGui{false};
    bool supportsTextureReadback{false};
    // Pass-local editor target binding used by independent preview passes.
    // This is separate from the ordinary viewport/scissor seam.
    bool supportsEditorOffscreenTarget{false};
    // High-level editor model rendering is exposed as a capability rather
    // than a backend/API check. Callers must branch on this feature contract,
    // never on BackendApi when selecting a rendering path.
    bool supportsEditorModelRendering{false};
    // This is separate from ordinary set_viewport support. It means the
    // backend can enforce an editor scene viewport/scissor without allowing
    // the scene pass to bleed into the shell or UI regions.
    bool supportsEditorViewportScissor{false};
    bool supportsCompute{false};
    bool supportsBindless{false};
    bool supportsRayTracing{false};
    bool supportsMeshShaders{false};
    bool supportsVariableRateShading{false};
    // Native support for several draws in one command. Backends may split a batch.
    bool supportsMultiDrawIndirect{false};
    bool supportsDedicatedComputeQueue{false};
    bool supportsDedicatedCopyQueue{false};
    bool supportsValidation{false};
    // Native backends may expose pooled GPU memory allocation while keeping
    // committed-resource fallback available when device limits reject it.
    bool supportsGpuMemoryAllocator{false};
    bool supportsGpuMemoryAliasing{false};
    TextureCapabilities textureCapabilities{};
    // Immediate-context diagnostics may read a pass result synchronously.
    // Explicit command-buffer APIs normally require the frame to be submitted.
    bool supportsInPassTextureReadback{false};
    DisplayEncoding displayEncoding{DisplayEncoding::SDR};
    bool supportsDlss{false};
    bool rgbaPresentation{false};
    HardwareFeatures hardware{};
    // When false, producers of indirect arguments must write firstInstance = 0.
    // Direct indexed draws can still use a non-zero firstInstance.
    bool supportsIndirectFirstInstance{false};
    // A compute pass can write a storage buffer used directly as a vertex stream.
    bool supportsComputeSkinning{false};
    // Graphics b3, space 0. One 256-byte record in a page up to 64 KiB.
    bool supportsUniformBufferRanges{false};
    std::uint32_t framesInFlight{1};
};

struct RenderPassCounters {
    std::uint64_t drawCalls{}, barriers{};
};

struct RenderStats {
    std::uint64_t frames{0};
    std::uint64_t passes{0};
    std::uint64_t drawCalls{0};
    std::uint64_t spriteCalls{0};
    std::uint64_t meshCalls{0};
    std::uint64_t indirectDrawCalls{0};
    std::uint64_t dispatchCalls{0};
    std::uint64_t resourceCreates{0};
    std::uint64_t resourceDestroys{0};
    std::uint64_t barriers{0};
    std::vector<std::uint64_t> gpuPassNanoseconds;
    std::uint64_t debugMarkers{0};
    std::uint64_t validationMessages{0};
    std::vector<std::string> validationDiagnostics;
    std::uint64_t queueSubmissions{0};
    std::uint64_t pipelineCacheHits{0};
    std::uint64_t materialBinds{0};
    std::uint64_t descriptorBinds{0};
    std::uint64_t discardedFrames{0};
    std::uint64_t presentCount{0};
    std::uint64_t editorViewportPasses{0};
    std::uint64_t editorViewportRejectedPasses{0};
    std::uint64_t transientTextureReuses{0};
};

class IRenderBackend {
  public:
    virtual ~IRenderBackend() = default;
    virtual bool trace_rays(const RayScene &, const std::vector<TraceRay> &,
                            std::vector<RayHit> &, std::string &) { return false; }
    virtual bool prepare_upscaler(AntiAliasing, UpscaleQuality, unsigned, unsigned,
                                  unsigned &, unsigned &, std::string &error) {
        error = "FSR and XeSS require a Windows DX12 backend with their runtimes";
        return false;
    }
    virtual bool evaluate_upscaler(const UpscaleFrame &) { return false; }
    virtual bool dlss_resolution(DlssMode, std::uint32_t, std::uint32_t, std::uint32_t &,
                                 std::uint32_t &) {
        return false;
    }
    virtual bool evaluate_dlss(const DlssFrame &) {
        return false;
    }
    virtual void request_ui_capture() {
    }
    virtual RenderCapabilities capabilities() const noexcept = 0;
    virtual GpuTimeSample gpu_time_sample() const noexcept {
        return {};
    }
    // Optional compatibility surface. Existing backends inherit this safely.
    virtual TextureCapabilities texture_capabilities() const noexcept {
        const auto renderCapabilities = capabilities();
        return renderCapabilities.textureCapabilities.known
                   ? renderCapabilities.textureCapabilities
                   : TextureCapabilities::for_backend(renderCapabilities.api);
    }
    virtual TextureValidationResult validate_texture(const TextureDesc &description) const {
        return validate_texture_desc(description, texture_capabilities());
    }
    virtual TextureValidationResult validate_texture_view(const TextureDesc &texture,
                                                          const TextureViewDesc &view) const {
        return shinkou::render::validate_texture_view(texture, view, texture_capabilities());
    }
    virtual bool resolve_texture(ResourceHandle, ResourceHandle) {
        return false;
    }
    virtual bool initialize(const RenderBackendConfig &config) = 0;
    virtual bool resize(std::uint32_t, std::uint32_t) {
        return true;
    }
    virtual bool create_resource(ResourceHandle handle, const ResourceDesc &desc) = 0;
    virtual bool create_transient_resource(ResourceHandle handle, const ResourceDesc &description) {
        return create_resource(handle, description);
    }
    virtual void retire_transient_resource(ResourceHandle handle, bool reusable = true) {
        (void)reusable;
        retire_resource(handle);
    }
    virtual bool alias_resource(ResourceHandle logical, ResourceHandle physical) {
        (void)logical;
        (void)physical;
        return false;
    }
    virtual void destroy_resource(ResourceHandle handle) = 0;
    virtual bool update_buffer(const BufferUpdate &) {
        return false;
    }
    virtual bool update_texture(const TextureUpdate &) {
        return false;
    }
    // Called between frames with two independent sampled BC images.
    // The old image is retired through the temporary handle after success.
    virtual bool exchange_texture_mips(ResourceHandle, ResourceHandle) { return false; }
    // Readback is an explicit diagnostic/editor operation. Backends should
    // use an appropriate staging resource and enforce request.maxBytes. Call
    // outside a recording frame unless supportsInPassTextureReadback is set.
    virtual bool read_texture(const TextureReadbackRequest &, TextureReadback &) {
        return false;
    }
    // Uploads issued between begin_graph() and submit() are recorded into one
    // backend batch when supported, so the render graph can consume them in
    // submission order without forcing a CPU wait per update.
    virtual void begin_upload_batch() {
    }
    virtual bool flush_upload_batch() {
        return true;
    }
    virtual bool generate_mips(ResourceHandle) {
        return false;
    }
    virtual BindlessTableHandle create_bindless_table(const BindlessTableDesc &) {
        return {};
    }
    virtual bool update_bindless(BindlessTableHandle, std::uint32_t, ResourceHandle,
                                 DescriptorType) {
        return false;
    }
    virtual void destroy_bindless_table(BindlessTableHandle) {
    }
    virtual void bind_bindless_table(BindlessTableHandle) {
    }
    virtual void retire_resource(ResourceHandle handle) {
        destroy_resource(handle);
    }
    virtual void collect_garbage() {
    }
    virtual bool transition_resource(ResourceHandle, ResourceUsage) {
        return true;
    }
    virtual void set_render_target(ResourceHandle) {
    }
    virtual void set_render_targets(ResourceHandle color, ResourceHandle depth) {
        (void)depth;
        set_render_target(color);
    }
    virtual void set_render_targets(const std::vector<ResourceHandle> &colors, ResourceHandle depth,
                                    bool clearAttachments = true) {
        (void)clearAttachments;
        set_render_targets(colors.empty() ? ResourceHandle{} : colors.front(), depth);
    }
    virtual void set_render_targets(ResourceHandle color, ResourceHandle depth,
                                    bool clearAttachments) {
        (void)clearAttachments;
        set_render_targets(color, depth);
    }
    virtual bool clear_render_attachments(const std::vector<ResourceHandle> &, ResourceHandle, bool,
                                          bool) {
        return false;
    }
    // An empty color target means the swapchain/backbuffer. Native editor
    // preview passes use this to switch between an offscreen target and the
    // protected editor presentation target without changing scene policy.
    virtual bool bind_editor_render_target(ResourceHandle color, ResourceHandle depth,
                                           bool clearAttachments = false) {
        set_render_targets(color, depth, clearAttachments);
        return true;
    }
    virtual void set_viewport(float x, float y, float width, float height, float minDepth = 0.0f,
                              float maxDepth = 1.0f) {
        (void)x;
        (void)y;
        (void)width;
        (void)height;
        (void)minDepth;
        (void)maxDepth;
    }
    virtual void set_debug_name(ResourceHandle handle, std::string_view name) {
        (void)handle;
        (void)name;
    }
    virtual void begin_debug_label(std::string_view name) {
        (void)name;
    }
    virtual void end_debug_label() {
    }
    virtual void begin_frame() = 0;
    // The application owns the platform ImGui frame lifecycle: it must call
    // the backend's *_NewFrame() adapter before ImGui::NewFrame(). The render
    // backend only consumes the completed draw data during submit().
    virtual bool initialize_imgui() {
        return false;
    }
    virtual void new_imgui_frame() {
    }
    virtual void invalidate_imgui_fonts() {
    }
    // Opaque ID consumed only by Dear ImGui's renderer adapter.
    virtual std::uint64_t imgui_texture(ResourceHandle) {
        return 0;
    }
    virtual void shutdown_imgui() {
    }
    virtual void render_imgui(ImDrawData *) {
    }
    // Retained editor UI seam. The widget tree and layout are backend-neutral;
    // the backend owns batching, clipping, text and presentation.
    // Optional editor scene seam. The default is intentionally unsupported
    // for backends that have not proved viewport/scissor enforcement and
    // target binding. Disabled state is always accepted so callers can clear
    // stale backend state during frame teardown.
    virtual bool set_editor_viewport(const EditorViewportSeam &seam) {
        return !seam.enabled;
    }
    virtual bool begin_queue(RenderQueue) {
        return true;
    }
    virtual bool begin_queue(RenderQueue queue, std::uint32_t batchIndex,
                             const std::vector<std::uint32_t> &waitBatches) {
        (void)batchIndex;
        (void)waitBatches;
        return begin_queue(queue);
    }
    virtual bool end_queue(RenderQueue, std::uint32_t, bool) {
        return true;
    }
    virtual bool end_queue(RenderQueue queue, std::uint32_t batchIndex, bool lastBatch,
                           bool present) {
        (void)present;
        return end_queue(queue, batchIndex, lastBatch);
    }
    virtual void begin_pass() {
    }
    virtual void execute(const RenderPassContext &pass) = 0;
    virtual void end_pass() {
    }
    virtual void bind_pipeline(std::string_view pipelineName) = 0;
    virtual void bind_pipeline(ResourceHandle pipeline) = 0;
    virtual void bind_material(ResourceHandle material) {
        (void)material;
    }
    virtual bool update_material(ResourceHandle material, const MaterialDesc &description) {
        (void)material;
        (void)description;
        return false;
    }
    virtual void bind_uniform_buffer(ResourceHandle buffer, std::uint32_t slot,
                                     std::uint32_t space = 0) {
        (void)buffer;
        (void)slot;
        (void)space;
    }
    virtual bool bind_uniform_range(ResourceHandle, std::uint32_t /*slot*/, std::uint32_t /*space*/,
                                    std::uint32_t /*byteOffset*/, std::uint32_t /*byteSize*/) {
        return false;
    }
    virtual void draw_sprite(const SpriteDraw &draw) = 0;
    virtual void draw_mesh(const MeshDraw &draw) = 0;
    virtual void draw_mesh_indirect(const IndirectMeshDraw &draw) {
        (void)draw;
    }
    virtual bool dispatch(const DispatchDesc &dispatch) {
        (void)dispatch;
        return false;
    }
    virtual void end_frame() = 0;
    virtual void discard_frame() {
    }
    virtual void wait_idle() {
    }
    virtual void clear_error() {
    }
    virtual std::string last_error() const {
        return {};
    }
    virtual RenderStats stats() const noexcept = 0;
    // Avoid copying diagnostic strings and delayed GPU timings twice per pass.
    virtual RenderPassCounters pass_counters() const noexcept {
        const auto snapshot = stats();
        return {snapshot.drawCalls, snapshot.barriers};
    }
    virtual void prepare_pass_timestamps(std::size_t) {}
};

std::unique_ptr<IRenderBackend> create_backend(BackendApi api);
} // namespace shinkou::render
