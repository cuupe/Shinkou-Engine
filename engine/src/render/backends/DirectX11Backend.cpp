#if defined(SHINKOU_PLATFORM_WINDOWS)
#include <d3d11.h>
#include <d3d11_1.h>
#include <array>
#include <cstring>
#include "Dx11TransferTarget.h"
#include <d3d11sdklayers.h>
#include <d3dcompiler.h>
#if defined(SHINKOU_WITH_IMGUI)
#include <backends/imgui_impl_dx11.h>
#include <imgui.h>
#endif
#endif
#include "DxgiPipelineState.h"
#include "EditorGpuCapture.h"
#include "NativeTextureCache.h"
#include "DlssRuntime.h"
#include "shinkou/ui/Performance.h"

#if defined(SHINKOU_PLATFORM_WINDOWS)
namespace shinkou::render {
namespace {
class DirectX11Backend final : public IRenderBackend, public Dx11TransferTarget {
    static D3D11_CULL_MODE cull_mode(std::string_view mode) {
        if (mode == "front")
            return D3D11_CULL_FRONT;
        if (mode == "none")
            return D3D11_CULL_NONE;
        return D3D11_CULL_BACK;
    }
    static D3D11_FILL_MODE fill_mode(std::string_view mode) {
        return mode == "wireframe" ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
    }
    static D3D11_PRIMITIVE_TOPOLOGY topology(std::string_view mode) {
        if (mode == "line")
            return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
        if (mode == "point")
            return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
        return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
    struct ResourceRecord {
        ResourceKind kind{ResourceKind::Buffer};
        ID3D11Resource *resource{nullptr};
        ID3D11ShaderResourceView *srv{nullptr};
        ID3D11UnorderedAccessView *uav{nullptr};
        ID3D11RenderTargetView *rtv{nullptr};
        ID3D11DepthStencilView *dsv{nullptr};
        ID3D11SamplerState *sampler{nullptr};
        ID3D11VertexShader *vertexShader{nullptr};
        ID3D11PixelShader *pixelShader{nullptr};
        ID3D11ComputeShader *computeShader{nullptr};
        ID3D11InputLayout *inputLayout{nullptr};
        std::vector<std::uint8_t> shaderBytecode;
        ID3D11BlendState *blendState{nullptr};
        ID3D11DepthStencilState *depthState{nullptr};
        ID3D11RasterizerState *rasterState{nullptr};
        UINT stride{0};
        bool indexBuffer{false};
        bool constantBuffer{false};
        bool dynamicConstant{false};
        bool hasAliases{false};
        ID3D11Buffer *uploadPage{};
        UINT structuredCapacity{}; // bytes, private to complete transient SRV uploads
        std::size_t logicalSize{0};
        std::size_t size{0};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        TextureFormat uploadFormat{TextureFormat::Unknown};
        std::uint32_t width{1};
        std::uint32_t height{1};
        std::uint32_t mipLevels{1};
        std::uint32_t layers{1};
        std::uint32_t sampleCount{1};
        bool generateMips{false};
        ResourceUsage usage{ResourceUsage::Unknown};
        bool alias{false};
        PipelineDesc pipeline{};
        MaterialDesc material{};
        std::vector<ShaderBinding> shaderBindings;
        ResourceRecord() = default;
        ResourceRecord(const ResourceRecord &) = delete;
        ResourceRecord &operator=(const ResourceRecord &) = delete;
        ResourceRecord(ResourceRecord &&other) noexcept
            : kind(other.kind), resource(other.resource), srv(other.srv), uav(other.uav),
              rtv(other.rtv), dsv(other.dsv), sampler(other.sampler),
              vertexShader(other.vertexShader), pixelShader(other.pixelShader),
              computeShader(other.computeShader), inputLayout(other.inputLayout),
              shaderBytecode(std::move(other.shaderBytecode)), blendState(other.blendState),
              depthState(other.depthState), rasterState(other.rasterState), stride(other.stride),
              indexBuffer(other.indexBuffer), constantBuffer(other.constantBuffer),
              dynamicConstant(other.dynamicConstant), hasAliases(other.hasAliases),
              uploadPage(other.uploadPage), structuredCapacity(other.structuredCapacity),
              logicalSize(other.logicalSize), size(other.size), format(other.format),
              uploadFormat(other.uploadFormat),
              width(other.width), height(other.height), mipLevels(other.mipLevels),
              layers(other.layers), sampleCount(other.sampleCount),
              generateMips(other.generateMips), usage(other.usage), alias(other.alias),
              pipeline(std::move(other.pipeline)), material(std::move(other.material)),
              shaderBindings(std::move(other.shaderBindings)) {
            other.uploadPage = nullptr;
            other.resource = nullptr;
            other.srv = nullptr;
            other.uav = nullptr;
            other.rtv = nullptr;
            other.dsv = nullptr;
            other.sampler = nullptr;
            other.vertexShader = nullptr;
            other.pixelShader = nullptr;
            other.computeShader = nullptr;
            other.inputLayout = nullptr;
            other.blendState = nullptr;
            other.depthState = nullptr;
            other.rasterState = nullptr;
            other.alias = false;
            other.logicalSize = 0;
        }
        ~ResourceRecord() {
            if (uploadPage) uploadPage->Release();
            if (computeShader)
                computeShader->Release();
            if (sampler)
                sampler->Release();
            if (depthState)
                depthState->Release();
            if (rasterState)
                rasterState->Release();
            if (inputLayout)
                inputLayout->Release();
            if (blendState)
                blendState->Release();
            if (pixelShader)
                pixelShader->Release();
            if (vertexShader)
                vertexShader->Release();
            if (rtv)
                rtv->Release();
            if (dsv)
                dsv->Release();
            if (srv)
                srv->Release();
            if (uav)
                uav->Release();
            if (resource)
                resource->Release();
        }
    };
    ID3D11Device *device_{nullptr};
    ID3D11DeviceContext *context_{nullptr};
    ID3D11DeviceContext1 *context1_{nullptr};
    bool discardStructuredUploads_{};
    ID3D11InfoQueue *infoQueue_{nullptr};
    // One discard stream per native constant size, shared by all destinations.
    // CopyResource requires identical byte widths. Limit idle storage to 33,280 B.
    static constexpr UINT constantAlignment = 16;
    static constexpr UINT maxStreamBytes = 1024;
    std::array<ID3D11Buffer *, maxStreamBytes / constantAlignment> constantStreams_{};
    std::vector<std::uint8_t> paddedConstants_;
    IDXGISwapChain *swapChain_{nullptr};
    ID3D11RenderTargetView *renderTarget_{nullptr};
    ID3D11Texture2D *depthBuffer_{nullptr};
    ID3D11DepthStencilView *depthView_{nullptr};
    bool vsync_{true};
    std::uint32_t width_{1280};
    std::uint32_t height_{720};
    std::uint32_t currentRenderTarget_{0};
    std::uint32_t currentDepthTarget_{0};
    std::unordered_map<std::uint32_t, ResourceRecord> resources_;
    std::unordered_map<ID3D11Resource *, ResourceUsage> resourceUsages_;
    std::vector<bool> submittedQueueBatches_;
    // Immediate-context scratch. The resources own the COM references. Every
    // slot passed to D3D is resolved again, including after a resource swap.
    std::vector<ID3D11ShaderResourceView *> bindingSrvs_;
    std::vector<ID3D11UnorderedAccessView *> bindingUavs_;
    std::vector<ID3D11Buffer *> bindingBuffers_;
    std::vector<ID3D11SamplerState *> bindingSamplers_;
    std::unique_ptr<IShaderCompiler> shaderCompiler_{create_shader_compiler()};
    ResourceRecord *boundPipeline_{nullptr};
    // Conservative high-water marks. Implicit D3D11 conflict unbinds may
    // overestimate these, but no transition can miss a still-bound slot.
    UINT vertexSrvs_{}, pixelComputeSrvs_{};
    bool targetsBound_{}, uavsBound_{};
    // Immediate-context bindings retain a reference. Cache only zero-offset
    // streams that cannot be implicitly unbound by a conflicting UAV.
    ID3D11Buffer *vertex0_{}, *index_{};
    UINT vertexStride_{};
    DXGI_FORMAT indexFormat_{DXGI_FORMAT_UNKNOWN};
    bool pipelineCurrent_{};
    void reset_draw_cache() noexcept {
        vertex0_ = index_ = nullptr;
        pipelineCurrent_ = false;
    }
    void bind_targets(UINT count, ID3D11RenderTargetView *const *rtvs,
                      ID3D11DepthStencilView *depth) {
        context_->OMSetRenderTargets(count, rtvs, depth);
        targetsBound_ = count || depth;
    }
    void external_context_use() noexcept {
        reset_draw_cache();
        vertexSrvs_ = pixelComputeSrvs_ = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
        targetsBound_ = uavsBound_ = true;
    }
    // Retirement runs in reverse graph creation order. Reuse the map node
    // and descriptor storage, never the previous logical bindings.
    using ResourceBin = std::vector<decltype(resources_)::node_type>;
    static constexpr std::size_t maxSpareRecords = 256;
    ResourceBin spareMaterials_;
    std::array<ResourceBin, maxStreamBytes / constantAlignment> spareUniforms_;
    std::array<ResourceBin, 256> sparePages_;
    std::size_t sparePageCount_{};
    std::size_t spareUniformCount_{};
    // Rotate complete, read-only uploads so the driver normally sees a
    // finished buffer on the next replacement. Budget covers all slots.
    // No reliance on elapsed frames for correctness: UpdateSubresource
    // (or DISCARD) still handles a lagging GPU.
    static constexpr std::size_t structuredBudget = 96u << 20;
    std::array<ResourceBin, 3> structuredSlots_;
    std::size_t spareStructuredBytes_{};
    unsigned streamCount_{1}, acquireStream_{}, retireStream_{};
    RenderCapabilities capabilities_{};
    RenderStats stats_{};
    std::string lastError_;
    bool uiCaptureWritten_{false};
    CaptureCom<ID3D11Texture2D> readback_;
    EditorViewportSeam editorViewport_{};
#if defined(SHINKOU_WITH_IMGUI)
    void (*imguiRenderWindow_)(ImGuiViewport *, void *){nullptr};
#endif
    void capture_ui_surface_once(std::uintptr_t window = 0, ID3D11Texture2D *surface = nullptr) {
        if (uiCaptureWritten_ || !device_ || !context_)
            return;
        const auto request = editor_gpu_capture_request();
        if (!request || request->window != window)
            return;
        CaptureCom<ID3D11Texture2D> source, staging;
        if (surface) {
            surface->AddRef();
            source.value = surface;
        } else if (!swapChain_ || FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(source.put()))))
            return;
        D3D11_TEXTURE2D_DESC description{};
        source.get()->GetDesc(&description);
        const bool rgba = description.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                          description.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        const bool bgra = description.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                          description.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        if ((!rgba && !bgra) || description.SampleDesc.Count != 1)
            return;
        description.Usage = D3D11_USAGE_STAGING;
        description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        description.BindFlags = description.MiscFlags = 0;
        if (FAILED(device_->CreateTexture2D(&description, nullptr, staging.put())))
            return;
        context_->CopyResource(staging.get(), source.get());
        context_->Flush();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return;
        TextureReadback pixels;
        pixels.width = description.Width;
        pixels.height = description.Height;
        pixels.rowPitch = static_cast<std::size_t>(pixels.width) * 4;
        pixels.data.resize(pixels.rowPitch * pixels.height);
        for (std::uint32_t row = 0; row < pixels.height; ++row)
            std::memcpy(pixels.data.data() + row * pixels.rowPitch,
                        static_cast<const std::uint8_t *>(mapped.pData) + row * mapped.RowPitch,
                        pixels.rowPitch);
        context_->Unmap(staging.get(), 0);
        uiCaptureWritten_ = write_editor_gpu_capture(*request, pixels, rgba);
    }
    void append_debug_messages() {
        if (!infoQueue_)
            return;
        const auto messageCount =
            std::min<std::size_t>(infoQueue_->GetNumStoredMessagesAllowedByRetrievalFilter(), 32u);
        for (std::size_t index = 0; index < messageCount; ++index) {
            SIZE_T messageBytes = 0;
            if (FAILED(infoQueue_->GetMessage(index, nullptr, &messageBytes)) || messageBytes == 0)
                continue;
            std::vector<std::uint8_t> storage(messageBytes);
            auto *message = reinterpret_cast<D3D11_MESSAGE *>(storage.data());
            if (FAILED(infoQueue_->GetMessage(index, message, &messageBytes)) ||
                !message->pDescription)
                continue;
            if (message->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION ||
                message->Severity == D3D11_MESSAGE_SEVERITY_ERROR) {
                lastError_ += " D3D11 debug: ";
                lastError_ += message->pDescription;
            }
        }
        infoQueue_->ClearStoredMessages();
    }

  public:
    ~DirectX11Backend() override {
        if (capabilities_.supportsDlss)
            wait_idle();
        transientTextures_.clear([](auto &) {});
        if (readback_.value) {
            readback_.value->Release();
            readback_.value = nullptr;
        }
        resources_.clear();
        for (auto &bin : structuredSlots_) bin.clear();
        for (auto &bin : spareUniforms_)
            bin.clear();
        for (auto &bin : sparePages_)
            bin.clear();
        if (context1_)
            context1_->Release();
        for (auto *stream : constantStreams_)
            if (stream)
                stream->Release();
        if (infoQueue_)
            infoQueue_->Release();
        if (context_ && swapChain_)
            context_->ClearState();
        if (depthView_)
            depthView_->Release();
        if (depthBuffer_)
            depthBuffer_->Release();
        if (renderTarget_)
            renderTarget_->Release();
        if (swapChain_) {
            swapChain_->Release();
            // Finish deferred destruction before another flip chain can reuse this HWND.
            if (context_)
                context_->Flush();
        }
        if (context_)
            context_->Release();
        dlss_.shutdown([device = device_] {
            if (device)
                device->Release();
        });
    }

  private:
    DlssRuntime dlss_;

  public:
    bool dlss_resolution(DlssMode mode, unsigned width, unsigned height, unsigned &w,
                         unsigned &h) override {
        if (!capabilities_.supportsDlss)
            return false;
        wait_idle();
        return dlss_.resolution(mode, width, height, w, h);
    }
    bool evaluate_dlss(const DlssFrame &frame) override {
        if (!capabilities_.supportsDlss)
            return false;
        bind_targets(0, nullptr, nullptr);
        external_context_use();
        const bool success = dlss_.evaluate(frame, context_, [&](ResourceHandle handle) {
            const auto &record = resources_.at(handle.id);
            return ngx::Image{record.resource, nullptr, 0};
        });
        if (!success)
            capabilities_.supportsDlss = false;
        else
            ++stats_.dispatchCalls;
        return success;
    }
    RenderCapabilities capabilities() const noexcept override {
        return capabilities_;
    }
    std::string last_error() const override {
        return lastError_;
    }
    void clear_error() override {
        lastError_.clear();
    }
#if defined(SHINKOU_WITH_IMGUI) && defined(SHINKOU_PLATFORM_WINDOWS)
    bool initialize_imgui() override {
        if (!device_ || !context_ || !ImGui::GetCurrentContext() ||
            !ImGui_ImplDX11_Init(device_, context_))
            return false;
        auto &platform = ImGui::GetPlatformIO();
        imguiRenderWindow_ = platform.Renderer_RenderWindow;
        platform.Renderer_RenderWindow = [](ImGuiViewport *viewport, void *renderer) {
            auto *self = static_cast<DirectX11Backend *>(renderer);
            self->imguiRenderWindow_(viewport, nullptr);
            if (!self->uiCaptureWritten_ && std::getenv("SHINKOU_UI_CAPTURE_PATH")) {
                ID3D11RenderTargetView *target = nullptr;
                self->context_->OMGetRenderTargets(1, &target, nullptr);
                if (target) {
                    ID3D11Resource *resource = nullptr;
                    target->GetResource(&resource);
                    target->Release();
                    ID3D11Texture2D *texture = nullptr;
                    if (resource) {
                        resource->QueryInterface(IID_PPV_ARGS(&texture));
                        resource->Release();
                    }
                    if (texture) {
                        self->capture_ui_surface_once(
                            reinterpret_cast<std::uintptr_t>(viewport->PlatformHandleRaw), texture);
                        texture->Release();
                    }
                }
            }
        };
        return true;
    }
    void new_imgui_frame() override {
        ImGui_ImplDX11_NewFrame();
    }
    void invalidate_imgui_fonts() override {
        ImGui_ImplDX11_InvalidateDeviceObjects();
    }
    std::uint64_t imgui_texture(ResourceHandle handle) override {
        const auto found = resources_.find(handle.id);
        return found != resources_.end() ? reinterpret_cast<std::uint64_t>(found->second.srv) : 0;
    }
    void shutdown_imgui() override {
        if (ImGui::GetCurrentContext())
            ImGui_ImplDX11_Shutdown();
    }
    void render_imgui(ImDrawData *drawData) override {
        if (!drawData || !context_ || !renderTarget_)
            return;
        bind_targets(1, &renderTarget_, nullptr);
        external_context_use();
        ImGui_ImplDX11_RenderDrawData(drawData);
        if (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
            ImGui::RenderPlatformWindowsDefault(nullptr, this);
        }
    }
#endif
    void request_ui_capture() override {
        uiCaptureWritten_ = false;
    }
    bool initialize(const RenderBackendConfig &config) override {
        streamCount_ = std::clamp(config.framesInFlight, 1u, 3u);
        constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL selected{};
        HRESULT result = E_FAIL;
        IDXGIAdapter1 *adapter = select_high_performance_adapter(config.adapter);
        if (!adapter && config.adapter.specified()) {
            lastError_ = "requested DXGI adapter not found";
            return false;
        }
        const char *forceWarpValue = std::getenv("SHINKOU_D3D11_WARP");
        const bool forceWarp = forceWarpValue && (_stricmp(forceWarpValue, "1") == 0 ||
                                                  _stricmp(forceWarpValue, "true") == 0 ||
                                                  _stricmp(forceWarpValue, "yes") == 0);
        const char *debugValue = std::getenv("SHINKOU_D3D11_DEBUG");
        const UINT deviceFlags =
            D3D11_CREATE_DEVICE_BGRA_SUPPORT |
            ((debugValue && (_stricmp(debugValue, "1") == 0 || _stricmp(debugValue, "true") == 0 ||
                             _stricmp(debugValue, "yes") == 0))
                 ? static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG)
                 : 0u);
        if (forceWarp && config.adapter.specified()) {
            adapter->Release();
            lastError_ = "WARP conflicts with explicit hardware selection";
            return false;
        }
        if (forceWarp && adapter) {
            adapter->Release();
            adapter = nullptr;
        }
        if (config.nativeWindow) {
            DXGI_SWAP_CHAIN_DESC swapDesc{};
            swapDesc.BufferCount = 2;
            swapDesc.BufferDesc.Width = config.width;
            swapDesc.BufferDesc.Height = config.height;
            // Match the Win32 swap chain's native BGRA8 presentation layout.
            swapDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            swapDesc.OutputWindow = static_cast<HWND>(config.nativeWindow);
            swapDesc.SampleDesc.Count = 1;
            // MSAA is resolved offscreen. Prefer a flip chain for synchronized
            // presentation, and retain the discard path for unsynced SDR.
            swapDesc.SwapEffect = (config.vsync || config.requestHDR)
                                      ? DXGI_SWAP_EFFECT_FLIP_DISCARD
                                      : DXGI_SWAP_EFFECT_DISCARD;
            swapDesc.Windowed = TRUE;
            const auto createChain = [&]() {
                const auto driver = forceWarp ? D3D_DRIVER_TYPE_WARP
                                              : (adapter ? D3D_DRIVER_TYPE_UNKNOWN
                                                         : D3D_DRIVER_TYPE_HARDWARE);
                return D3D11CreateDeviceAndSwapChain(
                    adapter, driver, nullptr, deviceFlags, levels, static_cast<UINT>(std::size(levels)),
                    D3D11_SDK_VERSION, &swapDesc, &swapChain_, &device_, &selected, &context_);
            };
            const auto releaseAttempt = [&]() {
                if (context_) {
                    context_->Release();
                    context_ = nullptr;
                }
                if (swapChain_) {
                    swapChain_->Release();
                    swapChain_ = nullptr;
                }
                if (device_) {
                    device_->Release();
                    device_ = nullptr;
                }
            };
            result = createChain();
            if (FAILED(result) && swapDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) {
                // Older systems and some window types require a blit chain.
                // Retry the selected adapter before considering software rendering.
                releaseAttempt();
                swapDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
                result = createChain();
            }
            if (FAILED(result)) {
                releaseAttempt();
                if (config.adapter.specified()) {
                    adapter->Release();
                    lastError_ = "selected adapter cannot create the D3D11 swapchain";
                    return false;
                }
                swapDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
                // WARP keeps the editor visible on machines where the
                // hardware adapter cannot create a swapchain (old drivers,
                // remote sessions, or low-end integrated GPUs). A device
                // without a swapchain is not a usable windowed backend.
                result = D3D11CreateDeviceAndSwapChain(
                    nullptr, D3D_DRIVER_TYPE_WARP, nullptr, deviceFlags, levels, 1,
                    D3D11_SDK_VERSION, &swapDesc, &swapChain_, &device_, &selected, &context_);
            }
        } else {
            result = D3D11CreateDevice(
                adapter,
                forceWarp ? D3D_DRIVER_TYPE_WARP
                          : (adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE),
                nullptr, deviceFlags, levels, static_cast<UINT>(std::size(levels)),
                D3D11_SDK_VERSION, &device_, &selected, &context_);
        }
        if (adapter)
            adapter->Release();
        if (FAILED(result)) {
            lastError_ = "D3D11 device/swapchain creation failed hr=" +
                         std::to_string(static_cast<long long>(result));
            return false;
        }
        if (debugValue && device_) {
            device_->QueryInterface(__uuidof(ID3D11InfoQueue),
                                    reinterpret_cast<void **>(&infoQueue_));
        }
        vsync_ = config.vsync;
        width_ = config.width;
        height_ = config.height;
        if (swapChain_) {
            if (config.requestHDR && try_scrgb(swapChain_, width_, height_))
                capabilities_.displayEncoding = DisplayEncoding::ScRGB;
            ID3D11Texture2D *backBuffer = nullptr;
            if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer))))
                return false;
            result = device_->CreateRenderTargetView(backBuffer, nullptr, &renderTarget_);
            backBuffer->Release();
            if (FAILED(result))
                return false;
            if (!create_depth_target(config.width, config.height))
                return false;
        }
        auto &hw = capabilities_.hardware;
        IDXGIDevice *actual{};
        if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&actual)))) {
            IDXGIAdapter *base{};
            if (SUCCEEDED(actual->GetAdapter(&base))) {
                IDXGIAdapter1 *selectedAdapter{};
                if (SUCCEEDED(base->QueryInterface(IID_PPV_ARGS(&selectedAdapter)))) {
                    DXGI_ADAPTER_DESC1 desc{};
                    if (SUCCEEDED(selectedAdapter->GetDesc1(&desc)))
                        hw.adapter = describe_adapter(desc);
                    selectedAdapter->Release();
                }
                base->Release();
            }
            actual->Release();
        }
        hw.maxAnisotropy = 16;
        hw.shaderModel = 50;
        const auto samples = [&](DXGI_FORMAT format, UINT required) {
            UINT mask = 1, support = 0;
            if (SUCCEEDED(device_->CheckFormatSupport(format, &support)) &&
                (support & required) == required)
                for (UINT count : {2u, 4u, 8u}) {
                    UINT levels{};
                    if (SUCCEEDED(device_->CheckMultisampleQualityLevels(format, count, &levels)) &&
                        levels)
                        mask |= count;
                }
            return mask;
        };
        query_sample_masks(hw, [&](std::string_view format, bool depth) {
            return samples(format_of(format),
                           depth ? D3D11_FORMAT_SUPPORT_DEPTH_STENCIL
                                 : (D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE |
                                    D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET));
        });
        capabilities_.api = BackendApi::DirectX11;
        capabilities_.deviceReady = true;
        capabilities_.supportsDlss = config.enableDlss &&
                                     hw.adapter.vendor() == GpuVendor::Nvidia &&
                                     dlss_.initialize(ngx::Api::D3D11, device_);
        capabilities_.deviceState = RenderDeviceState::Ready;
        capabilities_.supportsImGui = false;
#if defined(SHINKOU_WITH_IMGUI)
        capabilities_.supportsImGui = true;
#endif
        capabilities_.supportsEditorViewportScissor = true;
        capabilities_.supportsEditorOffscreenTarget = true;
        capabilities_.supportsEditorModelRendering = true;
        capabilities_.supportsTextureReadback = true;
        capabilities_.supportsInPassTextureReadback = true;
        capabilities_.supportsCompute = device_->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0;
        capabilities_.supportsComputeSkinning = capabilities_.supportsCompute;
        D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
        const bool hasContext1 =
            SUCCEEDED(device_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options,
                                                   sizeof(options))) &&
            SUCCEEDED(context_->QueryInterface(IID_PPV_ARGS(&context1_)));
        capabilities_.supportsUniformBufferRanges = hasContext1 && options.ConstantBufferOffsetting;
        discardStructuredUploads_ = hasContext1 && options.FlagsForUpdateAndCopySeenByDriver;
        // DrawIndexedInstancedIndirect submits a single command per call.
        capabilities_.supportsMultiDrawIndirect = false;
        capabilities_.supportsIndirectFirstInstance = true;
        capabilities_.supportsDedicatedComputeQueue = false;
        capabilities_.supportsDedicatedCopyQueue = false;
        return true;
    }
    bool resize(std::uint32_t width, std::uint32_t height) override {
        if (width == 0 || height == 0) {
            lastError_ = "D3D11 swapchain dimensions must be non-zero";
            return false;
        }
        if (!swapChain_ || !device_ || !context_)
            return true;
        bind_targets(0, nullptr, nullptr);
        if (renderTarget_) {
            renderTarget_->Release();
            renderTarget_ = nullptr;
        }
        if (depthView_) {
            depthView_->Release();
            depthView_ = nullptr;
        }
        if (depthBuffer_) {
            depthBuffer_->Release();
            depthBuffer_ = nullptr;
        }
        const auto resizeResult =
            swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(resizeResult)) {
            lastError_ = "D3D11 swapchain resize failed hr=" +
                         std::to_string(static_cast<long long>(resizeResult));
            capabilities_.deviceState =
                resizeResult == DXGI_ERROR_DEVICE_REMOVED || resizeResult == DXGI_ERROR_DEVICE_RESET
                    ? RenderDeviceState::Lost
                    : RenderDeviceState::NeedsResize;
            return false;
        }
        ID3D11Texture2D *backBuffer = nullptr;
        if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer))))
            return false;
        const auto result = device_->CreateRenderTargetView(backBuffer, nullptr, &renderTarget_);
        backBuffer->Release();
        if (SUCCEEDED(result)) {
            width_ = width;
            height_ = height;
        }
        const auto resized = SUCCEEDED(result) && create_depth_target(width, height);
        if (resized)
            capabilities_.deviceState = RenderDeviceState::Ready;
        return resized;
    }
    bool create_depth_target(std::uint32_t width, std::uint32_t height) {
        D3D11_TEXTURE2D_DESC depth{};
        depth.Width = width;
        depth.Height = height;
        depth.MipLevels = 1;
        depth.ArraySize = 1;
        depth.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth.SampleDesc.Count = 1;
        depth.Usage = D3D11_USAGE_DEFAULT;
        depth.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (FAILED(device_->CreateTexture2D(&depth, nullptr, &depthBuffer_)))
            return false;
        return SUCCEEDED(device_->CreateDepthStencilView(depthBuffer_, nullptr, &depthView_));
    }
    static DXGI_FORMAT format_of(std::string_view format) {
        if (format == "bgra8")
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        if (format == "rgba16f")
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (format == "rgb10a2")
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        if (format == "rg16f")
            return DXGI_FORMAT_R16G16_FLOAT;
        if (format == "r32f")
            return DXGI_FORMAT_R32_FLOAT;
        if (format == "d24s8")
            return DXGI_FORMAT_D24_UNORM_S8_UINT;
        if (format == "d32f")
            return DXGI_FORMAT_D32_FLOAT;
        if (format == "bc2")
            return DXGI_FORMAT_BC2_UNORM;
        if (format == "bc4")
            return DXGI_FORMAT_BC4_UNORM;
        if (format == "bc4_snorm")
            return DXGI_FORMAT_BC4_SNORM;
        if (format == "bc5_snorm")
            return DXGI_FORMAT_BC5_SNORM;
        if (format == "bc6h_sfloat")
            return DXGI_FORMAT_BC6H_SF16;
        if (format == "bc1_srgb")
            return DXGI_FORMAT_BC1_UNORM_SRGB;
        if (format == "bc2_srgb")
            return DXGI_FORMAT_BC2_UNORM_SRGB;
        if (format == "bc3_srgb")
            return DXGI_FORMAT_BC3_UNORM_SRGB;
        if (format == "bc7_srgb")
            return DXGI_FORMAT_BC7_UNORM_SRGB;
        if (format == "bc1")
            return DXGI_FORMAT_BC1_UNORM;
        if (format == "bc3")
            return DXGI_FORMAT_BC3_UNORM;
        if (format == "bc5")
            return DXGI_FORMAT_BC5_UNORM;
        if (format == "bc6h")
            return DXGI_FORMAT_BC6H_UF16;
        if (format == "bc7")
            return DXGI_FORMAT_BC7_UNORM;
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    static std::size_t bytes_per_pixel(DXGI_FORMAT format) {
        return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
    }
    static UINT depth_clear_flags(DXGI_FORMAT format) noexcept {
        return static_cast<UINT>(D3D11_CLEAR_DEPTH) |
               (format == DXGI_FORMAT_D24_UNORM_S8_UINT ? static_cast<UINT>(D3D11_CLEAR_STENCIL)
                                                        : 0u);
    }
    NativeTextureCache<ResourceRecord> transientTextures_;
    void evict_texture(ResourceRecord &record) {
        resourceUsages_.erase(record.resource);
        ++stats_.resourceDestroys;
        // The cache's ResourceRecord destructor releases the COM references.
    }
    static bool is_constant_buffer(const BufferDesc &desc) {
        return desc.uniformBuffer && !desc.vertexBuffer && !desc.indexBuffer &&
               !desc.indirectBuffer && !desc.structuredBuffer && !desc.storageBuffer;
    }
    bool reuse_uniform(ResourceHandle handle, const BufferDesc &desc) {
        // Only fully reinitialized constant storage can cross graph lifetimes.
        // upload_constants also fills the unwritten tail of short initial data.
        if (!is_constant_buffer(desc) || desc.initialData.empty() || desc.size > 65536 ||
            desc.initialData.size() > desc.size || desc.stride > std::numeric_limits<UINT>::max())
            return false;
        const bool page = desc.size > maxStreamBytes;
        if (page && desc.size % 256)
            return false;
        auto &bin = page ? sparePages_[desc.size / 256 - 1]
                         : spareUniforms_[(desc.size - 1) / constantAlignment];
        if (bin.empty())
            return false;
        destroy_resource(handle);
        auto node = std::move(bin.back());
        bin.pop_back();
        --(page ? sparePageCount_ : spareUniformCount_);
        node.key() = handle.id;
        auto &record = node.mapped();
        record.stride = static_cast<UINT>(desc.stride);
        record.logicalSize = desc.size;
        if (!upload_constants(record, desc.initialData.data(), desc.initialData.size())) {
            resourceUsages_.erase(record.resource);
            return false;
        }
        record.usage = ResourceUsage::Unknown;
        resourceUsages_[record.resource] = ResourceUsage::Unknown;
        resources_.insert(std::move(node));
        ++stats_.resourceCreates;
        return true;
    }
    static bool streamable_structured(const BufferDesc &desc) {
        return desc.structuredBuffer && !desc.storageBuffer && !desc.uniformBuffer &&
               !desc.indirectBuffer && !desc.vertexBuffer && !desc.indexBuffer &&
               desc.size && desc.size <= (4u << 20) && desc.initialData.size() == desc.size &&
               desc.stride && desc.size % desc.stride == 0;
    }
    // Avoid exhausting the driver's transient DISCARD arena during the
    // first seconds of large instance uploads. A private staging page
    // follows each rotating buffer. Never block on a still-busy page.
    bool stage_structured(ResourceRecord &record, const BufferDesc &desc, const D3D11_BOX &box) {
        if (desc.size < 65536) return false;
        if (!record.uploadPage) {
            D3D11_BUFFER_DESC page{};
            page.ByteWidth = record.structuredCapacity;
            page.Usage = D3D11_USAGE_STAGING;
            page.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&page, nullptr, &record.uploadPage))) return false;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(record.uploadPage, 0, D3D11_MAP_WRITE,
                                 D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
            return false;
        std::memcpy(mapped.pData, desc.initialData.data(), desc.size);
        context_->Unmap(record.uploadPage, 0);
        context_->CopySubresourceRegion(record.resource, 0, 0, 0, 0, record.uploadPage, 0, &box);
        return true;
    }
    bool reuse_structured(ResourceHandle handle, const BufferDesc &desc) {
        auto &pool = structuredSlots_[acquireStream_];
        auto best = pool.end();
        for (auto it = pool.begin(); it != pool.end(); ++it) {
            const auto &r = it->mapped();
            if (r.stride != desc.stride || r.structuredCapacity < desc.size ||
                r.structuredCapacity > desc.size + std::max<std::size_t>(4096, desc.size / 4))
                continue;
            if (r.size == desc.size) {
                best = it;
                break;
            }
            if (best == pool.end() ||
                r.structuredCapacity < best->mapped().structuredCapacity)
                best = it;
        }
        if (best == pool.end())
            return false;
        auto &record = best->mapped();
        if (record.size != desc.size) {
            // An oversized buffer must not change StructuredBuffer.GetDimensions
            // or expose the previous frame's tail through the SRV.
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            view.Buffer.NumElements = static_cast<UINT>(desc.size / desc.stride);
            ID3D11ShaderResourceView *srv{};
            if (FAILED(device_->CreateShaderResourceView(record.resource, &view, &srv)))
                return false;
            record.srv->Release();
            record.srv = srv;
        }
        destroy_resource(handle);
        const D3D11_BOX region{0, 0, 0, static_cast<UINT>(desc.size), 1, 1};
        const bool hadPage = record.uploadPage != nullptr;
        const auto *box = desc.size == record.structuredCapacity ? nullptr : &region;
        // Only full logical replacements of private DEFAULT buffers reach here.
        // The exact-length SRV excludes any discarded allocation padding.
        if (stage_structured(record, desc, region)) {
            // The queued copy owns the page until completion.
        } else if (discardStructuredUploads_)
            context1_->UpdateSubresource1(record.resource, 0, box, desc.initialData.data(),
                                          0, 0, D3D11_COPY_DISCARD);
        else
            context_->UpdateSubresource(record.resource, 0, box, desc.initialData.data(), 0, 0);
        record.size = record.logicalSize = desc.size;
        record.usage = ResourceUsage::Unknown;
        resourceUsages_[record.resource] = ResourceUsage::Unknown;
        spareStructuredBytes_ -= record.structuredCapacity * (hadPage ? 2u : 1u);
        best->key() = handle.id;
        resources_.insert(std::move(*best));
        if (best != pool.end() - 1)
            *best = std::move(pool.back());
        pool.pop_back();
        ++stats_.resourceCreates;
        return true;
    }
    bool create_transient_resource(ResourceHandle handle,
                                   const ResourceDesc &description) override {
        if (handle && handle.kind == ResourceKind::Buffer) {
            if (const auto *desc = std::get_if<BufferDesc>(&description)) {
                if ((spareUniformCount_ || sparePageCount_) && reuse_uniform(handle, *desc))
                    return true;
                if (!structuredSlots_[acquireStream_].empty() && streamable_structured(*desc) &&
                    reuse_structured(handle, *desc))
                    return true;
                return create_native_resource(handle, description, true);
            }
        }
        if (handle && handle.kind == ResourceKind::Material && !spareMaterials_.empty()) {
            if (const auto *desc = std::get_if<MaterialDesc>(&description)) {
                destroy_resource(handle);
                auto node = std::move(spareMaterials_.back());
                spareMaterials_.pop_back();
                node.key() = handle.id;
                node.mapped().material = *desc;
                resources_.insert(std::move(node));
                ++stats_.resourceCreates;
                return true;
            }
        }
        if (auto reused = transientTextures_.take(handle, description)) {
            destroy_resource(handle);
            resources_.emplace(handle.id, std::move(*reused));
            ++stats_.transientTextureReuses;
            return true;
        }
        if (!create_resource(handle, description))
            return false;
        transientTextures_.track(handle, description);
        return true;
    }
    void retire_transient_resource(ResourceHandle handle, bool reusable) override {
        const auto found = resources_.find(handle.id);
        if (reusable && found != resources_.end() && handle.kind == ResourceKind::Buffer &&
            found->second.structuredCapacity && !found->second.alias && !found->second.hasAliases &&
            structuredSlots_[retireStream_].size() < 512 &&
            spareStructuredBytes_ + found->second.structuredCapacity * (found->second.uploadPage ? 2u : 1u) <= structuredBudget) {
            spareStructuredBytes_ += found->second.structuredCapacity * (found->second.uploadPage ? 2u : 1u);
            structuredSlots_[retireStream_].push_back(resources_.extract(found));
            ++stats_.resourceDestroys;
            return;
        }
        if (reusable && found != resources_.end() && handle.kind == ResourceKind::Buffer &&
            found->second.constantBuffer && !found->second.alias && !found->second.hasAliases &&
            found->second.size <= 65536) {
            const auto size = found->second.size;
            const bool page = size > maxStreamBytes;
            // Bound idle pages to 2 MiB, even after a single very large scene.
            if (page ? (size % 256 == 0 && sparePageCount_ < 32) : spareUniformCount_ < maxSpareRecords) {
                auto &bin = page ? sparePages_[size / 256 - 1] : spareUniforms_[size / constantAlignment - 1];
                bin.push_back(resources_.extract(found));
                ++(page ? sparePageCount_ : spareUniformCount_);
                ++stats_.resourceDestroys;
                return;
            }
        }
        if (reusable && found != resources_.end() && handle.kind == ResourceKind::Material &&
            found->second.kind == handle.kind && spareMaterials_.size() < maxSpareRecords) {
            const auto &desc = found->second.material;
            // Do not retain large bindless tables or exceptional strings.
            if (desc.bindings.capacity() <= 32 && desc.name.capacity() <= 256 &&
                std::all_of(desc.bindings.begin(), desc.bindings.end(), [](const auto &binding) {
                    return binding.resources.capacity() <= 16 && binding.name.capacity() <= 128;
                })) {
                spareMaterials_.push_back(resources_.extract(found));
                ++stats_.resourceDestroys;
                return;
            }
        }
        if (reusable && found != resources_.end() && !found->second.alias &&
            transientTextures_.recycle(handle, found->second,
                                       [this](auto &old) { evict_texture(old); })) {
            resources_.erase(found);
            return;
        }
        transientTextures_.forget(handle);
        retire_resource(handle);
    }
    bool create_resource(ResourceHandle handle, const ResourceDesc &description) override {
        return create_native_resource(handle, description, false);
    }
    bool create_native_resource(ResourceHandle handle, const ResourceDesc &description,
                                bool transient) {
        if (!handle || !resource_description_matches_kind(handle.kind, description)) {
            lastError_ = "D3D11 resource handle and description kind do not match";
            return false;
        }
        destroy_resource(handle);
        ResourceRecord record;
        record.kind = handle.kind;
        bool pipelineValidationFailed = false;
        bool resourceCreationFailed = false;
        std::visit(
            [&](const auto &desc) {
                using T = std::decay_t<decltype(desc)>;
                if constexpr (std::is_same_v<T, TextureDesc>) {
                    TexturePhysicalImagePlan plan;
                    if (!prepare_backend_texture(desc, BackendApi::DirectX11, capabilities_.hardware, plan, lastError_))
                        return;
                    D3D11_TEXTURE2D_DESC texture{};
                    texture.Width = plan.width;
                    texture.Height = plan.height;
                    texture.MipLevels = plan.mipLevels;
                    texture.ArraySize = plan.physicalArrayLayers;
                    texture.Format = format_of(texture_format_name(plan.format));
                    texture.SampleDesc.Count = plan.sampleCount;
                    texture.Usage = D3D11_USAGE_DEFAULT;
                    const bool depth = handle.kind == ResourceKind::DepthStencil ||
                                       texture_format_is_depth(plan.format);
                    const bool generateMips = desc.generateMips && plan.mipLevels > 1 && !depth;
                    if (generateMips)
                        texture.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
                    const auto viewFormat = texture.Format;
                    if (depth)
                        texture.Format = viewFormat == DXGI_FORMAT_D32_FLOAT
                                             ? DXGI_FORMAT_R32_TYPELESS
                                             : DXGI_FORMAT_R24G8_TYPELESS;
                    texture.BindFlags = depth
                                            ? D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE
                                            : D3D11_BIND_SHADER_RESOURCE;
                    if (desc.storage && !depth)
                        texture.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
                    if (desc.renderTarget)
                        texture.BindFlags |= D3D11_BIND_RENDER_TARGET;
                    if (generateMips)
                        texture.BindFlags |= D3D11_BIND_RENDER_TARGET;
                    record.generateMips = generateMips;
                    record.sampleCount = plan.sampleCount;
                    record.format = viewFormat;
                    record.uploadFormat = plan.format;
                    record.width = texture.Width;
                    record.height = texture.Height;
                    record.mipLevels = texture.MipLevels;
                    record.layers = texture.ArraySize;
                    // Do not pass a single D3D11_SUBRESOURCE_DATA record here.
                    // CreateTexture2D expects one record per mip/layer, while the
                    // public TextureDesc upload represents the base subresource.
                    // Upload it through update_texture after the resource exists;
                    // this avoids native reads past the caller's byte vector for
                    // arrays and mipmapped textures.
                    ID3D11Texture2D *native = nullptr;
                    if (SUCCEEDED(device_->CreateTexture2D(&texture, nullptr, &native))) {
                        record.resource = native;
                        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
                        srv.Format = depth ? (viewFormat == DXGI_FORMAT_D32_FLOAT
                                                  ? DXGI_FORMAT_R32_FLOAT
                                                  : DXGI_FORMAT_R24_UNORM_X8_TYPELESS)
                                           : viewFormat;
                        if (texture.SampleDesc.Count > 1) {
                            srv.ViewDimension = texture.ArraySize > 1
                                                    ? D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY
                                                    : D3D11_SRV_DIMENSION_TEXTURE2DMS;
                            if (texture.ArraySize > 1)
                                srv.Texture2DMSArray.ArraySize = texture.ArraySize;
                        } else if (texture.ArraySize > 1) {
                            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                            srv.Texture2DArray.ArraySize = texture.ArraySize;
                            srv.Texture2DArray.MipLevels = texture.MipLevels;
                        } else {
                            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                            srv.Texture2D.MipLevels = texture.MipLevels;
                        }
                        if (FAILED(device_->CreateShaderResourceView(native, &srv, &record.srv)))
                            resourceCreationFailed = true;
                        if (desc.storage && !depth)
                            device_->CreateUnorderedAccessView(native, nullptr, &record.uav);
                        if (desc.renderTarget && !depth)
                            device_->CreateRenderTargetView(native, nullptr, &record.rtv);
                        if (depth) {
                            D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
                            dsv.Format = viewFormat;
                            if (texture.SampleDesc.Count > 1) {
                                dsv.ViewDimension = texture.ArraySize > 1
                                                        ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY
                                                        : D3D11_DSV_DIMENSION_TEXTURE2DMS;
                                if (texture.ArraySize > 1)
                                    dsv.Texture2DMSArray.ArraySize = texture.ArraySize;
                            } else if (texture.ArraySize > 1) {
                                dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
                                dsv.Texture2DArray.ArraySize = texture.ArraySize;
                            } else
                                dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                            if (FAILED(device_->CreateDepthStencilView(native, &dsv, &record.dsv)))
                                resourceCreationFailed = true;
                        }
                    }
                } else if constexpr (std::is_same_v<T, SamplerDesc>) {
                    D3D11_SAMPLER_DESC sampler{};
                    sampler.Filter = desc.filter == "nearest" ? D3D11_FILTER_MIN_MAG_MIP_POINT
                                                              : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                    sampler.AddressU = desc.addressU == "clamp" ? D3D11_TEXTURE_ADDRESS_CLAMP
                                                                : D3D11_TEXTURE_ADDRESS_WRAP;
                    sampler.AddressV = desc.addressV == "clamp" ? D3D11_TEXTURE_ADDRESS_CLAMP
                                                                : D3D11_TEXTURE_ADDRESS_WRAP;
                    sampler.AddressW = desc.addressW == "clamp" ? D3D11_TEXTURE_ADDRESS_CLAMP
                                                                : D3D11_TEXTURE_ADDRESS_WRAP;
                    sampler.MaxAnisotropy =
                        static_cast<UINT>(std::clamp(desc.maxAnisotropy, 1.0f, 16.0f));
                    if (sampler.MaxAnisotropy > 1 && desc.filter != "nearest")
                        sampler.Filter = D3D11_FILTER_ANISOTROPIC;
                    if (desc.compareEnable)
                        sampler.Filter = static_cast<D3D11_FILTER>(sampler.Filter | 0x80);
                    sampler.ComparisonFunc =
                        desc.compareEnable ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_NEVER;
                    sampler.MinLOD = 0.0f;
                    sampler.MaxLOD = D3D11_FLOAT32_MAX;
                    if (FAILED(device_->CreateSamplerState(&sampler, &record.sampler))) {
                        lastError_ = "D3D11 sampler creation failed";
                        resourceCreationFailed = true;
                    }
                } else if constexpr (std::is_same_v<T, BufferDesc>) {
                    if (desc.size > std::numeric_limits<UINT>::max() ||
                        desc.stride > std::numeric_limits<UINT>::max()) {
                        lastError_ = "D3D11 buffer dimensions exceed API limits";
                        resourceCreationFailed = true;
                        return;
                    }
                    record.stride = static_cast<UINT>(desc.stride);
                    record.indexBuffer = desc.indexBuffer;
                    record.logicalSize = desc.size;
                    record.size = desc.size;
                    record.constantBuffer = is_constant_buffer(desc);
                    D3D11_BUFFER_DESC buffer{};
                    buffer.ByteWidth = static_cast<UINT>(std::max<std::size_t>(desc.size, 1));
                    buffer.Usage = D3D11_USAGE_DEFAULT;
                    if (desc.vertexBuffer)
                        buffer.BindFlags |= D3D11_BIND_VERTEX_BUFFER;
                    if (desc.indexBuffer) {
                        buffer.BindFlags |= D3D11_BIND_INDEX_BUFFER;
                        record.format = index_element_bytes(desc.stride) == 2
                                            ? DXGI_FORMAT_R16_UINT
                                            : DXGI_FORMAT_R32_UINT;
                    }
                    if (desc.indirectBuffer)
                        buffer.MiscFlags |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
                    if (desc.structuredBuffer && desc.stride != 0) {
                        buffer.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
                        buffer.MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
                        buffer.StructureByteStride = static_cast<UINT>(desc.stride);
                        if (transient && streamable_structured(desc)) {
                            // One extra partial block at most. Normal 65,536-matrix
                            // chunks stay exact. A moving camera can resize its tail
                            // without replacing the whole allocation each frame.
                            // Quantize the block independently of the exact visible
                            // count. A block of floor(N/8) was a perfect fit every
                            // eighth instance and grew the allocation on N+1.
                            std::size_t bytes = 4096;
                            while (bytes < 65536 && bytes * 8 < desc.size)
                                bytes *= 2;
                            const auto block = std::max<std::size_t>(1, bytes / desc.stride);
                            const auto n = desc.size / desc.stride;
                            const auto capacity = ((n + block - 1) / block) * block * desc.stride;
                            if (capacity <= (4u << 20))
                                buffer.ByteWidth = static_cast<UINT>(capacity);
                            record.structuredCapacity = buffer.ByteWidth;
                        }
                    }
                    if (desc.storageBuffer)
                        buffer.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
                    const bool rawVertex = desc.storageBuffer && desc.vertexBuffer &&
                                           !desc.structuredBuffer;
                    if (rawVertex) {
                        if (desc.size == 0 || desc.size % 4 != 0) {
                            lastError_ = "D3D11 raw vertex UAV requires a multiple of four bytes";
                            resourceCreationFailed = true;
                            return;
                        }
                        buffer.MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
                    }
                    // D3D11 needs an explicit CONSTANT_BUFFER bind flag for
                    // buffers passed to bind_uniform_buffer(). Keep ordinary
                    // untyped upload buffers as ordinary buffers.
                    if (record.constantBuffer) {
                        buffer.BindFlags |= D3D11_BIND_CONSTANT_BUFFER;
                        if (buffer.ByteWidth > std::numeric_limits<UINT>::max() - 15u) {
                            lastError_ = "D3D11 constant buffer size exceeds API limits";
                            resourceCreationFailed = true;
                            return;
                        }
                        buffer.ByteWidth = static_cast<UINT>((buffer.ByteWidth + 15u) & ~15u);
                        record.size = buffer.ByteWidth;
                        if (transient && !desc.initialData.empty() && buffer.ByteWidth <= 65536) {
                            buffer.Usage = D3D11_USAGE_DYNAMIC;
                            buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                            record.dynamicConstant = true;
                        }
                    }
                    D3D11_SUBRESOURCE_DATA data{};
                    std::vector<std::uint8_t> alignedInitialData;
                    if (!desc.initialData.empty()) {
                        if (desc.initialData.size() > desc.size) {
                            lastError_ =
                                "D3D11 buffer initial data does not cover the native resource";
                            resourceCreationFailed = true;
                            return;
                        }
                        if (desc.initialData.size() < buffer.ByteWidth) {
                            alignedInitialData.resize(buffer.ByteWidth, 0);
                            std::copy(desc.initialData.begin(), desc.initialData.end(),
                                      alignedInitialData.begin());
                            data.pSysMem = alignedInitialData.data();
                        } else {
                            data.pSysMem = desc.initialData.data();
                        }
                    }
                    ID3D11Buffer *native = nullptr;
                    auto status = device_->CreateBuffer(&buffer, data.pSysMem ? &data : nullptr,
                                                        &native);
                    if (FAILED(status) && (record.dynamicConstant ||
                                          record.structuredCapacity > desc.size)) {
                        // A native upload optimization must not prevent a valid
                        // exact-size DEFAULT buffer from being created.
                        record.dynamicConstant = false;
                        record.structuredCapacity = 0;
                        buffer.Usage = D3D11_USAGE_DEFAULT;
                        buffer.CPUAccessFlags = 0;
                        buffer.ByteWidth = static_cast<UINT>(record.size);
                        status = device_->CreateBuffer(&buffer, &data, &native);
                    }
                    if (SUCCEEDED(status) && native) {
                        record.resource = native;
                        if (desc.structuredBuffer && desc.stride != 0) {
                            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                            view.Format = DXGI_FORMAT_UNKNOWN;
                            view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
                            view.Buffer.NumElements = static_cast<UINT>(desc.size / desc.stride);
                            if (FAILED(device_->CreateShaderResourceView(native, &view, &record.srv))) {
                                lastError_ = "D3D11 structured buffer view creation failed";
                                resourceCreationFailed = true;
                                return;
                            }
                        }
                        if (rawVertex) {
                            D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
                            view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
                            view.Format = DXGI_FORMAT_R32_TYPELESS;
                            view.Buffer.NumElements = buffer.ByteWidth / 4;
                            view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
                            if (FAILED(device_->CreateUnorderedAccessView(native, &view, &record.uav))) {
                                lastError_ = "D3D11 raw vertex UAV creation failed";
                                resourceCreationFailed = true;
                            }
                        } else if (desc.storageBuffer)
                            device_->CreateUnorderedAccessView(native, nullptr, &record.uav);
                    }
                } else if constexpr (std::is_same_v<T, ShaderDesc>) {
                    const auto compiled = shaderCompiler_->compile(desc, BackendApi::DirectX11);
                    if (!compiled.valid) {
                        lastError_ = compiled.diagnostics;
                        return;
                    }
                    if (!validate_backend_shader_layout(compiled.bindings, lastError_))
                        return;
                    record.shaderBindings = compiled.bindings;
                    record.shaderBytecode = compiled.bytecode;
                    if (desc.stage == ShaderStage::Vertex) {
                        device_->CreateVertexShader(compiled.bytecode.data(),
                                                    compiled.bytecode.size(), nullptr,
                                                    &record.vertexShader);
                    } else if (desc.stage == ShaderStage::Fragment) {
                        device_->CreatePixelShader(compiled.bytecode.data(),
                                                   compiled.bytecode.size(), nullptr,
                                                   &record.pixelShader);
                    } else {
                        device_->CreateComputeShader(compiled.bytecode.data(),
                                                     compiled.bytecode.size(), nullptr,
                                                     &record.computeShader);
                    }
                } else if constexpr (std::is_same_v<T, PipelineDesc>) {
                    if (!is_supported_sample_count(desc.sampleCount) ||
                        desc.colorFormats.size() > 8 ||
                        !is_supported_color_format(desc.colorFormat) ||
                        !is_supported_pipeline_depth_format(desc.depthFormat) ||
                        std::any_of(desc.colorFormats.begin(), desc.colorFormats.end(),
                                    [](const std::string &format) {
                                        return !is_supported_color_format(format);
                                    }) ||
                        (desc.fillMode != "solid" && desc.fillMode != "wireframe") ||
                        (desc.cullMode != "back" && desc.cullMode != "front" &&
                         desc.cullMode != "none") ||
                        (desc.topology != "triangle" && desc.topology != "line" &&
                         desc.topology != "point")) {
                        lastError_ = "D3D11 pipeline fixed-function state is unsupported";
                        pipelineValidationFailed = true;
                        return;
                    }
                    if (!validate_pipeline_state(desc, lastError_)) {
                        pipelineValidationFailed = true;
                        return;
                    }
                    record.pipeline = desc;
                    record.pipeline.vertexLayout = resolve_vertex_layout(desc);
                    D3D11_RASTERIZER_DESC raster{};
                    raster.FillMode = fill_mode(desc.fillMode);
                    raster.CullMode = cull_mode(desc.cullMode);
                    fill_dxgi_raster(raster, desc.rasterizerState);
                    // Keep scissor enabled for every graphics pipeline. The
                    // editor viewport seam changes the active rectangle without
                    // replacing the pipeline's rasterizer state; begin_frame()
                    // restores a full-client scissor for normal game passes.
                    raster.ScissorEnable = TRUE;
                    raster.MultisampleEnable = desc.sampleCount > 1;
                    device_->CreateRasterizerState(&raster, &record.rasterState);
                    D3D11_BLEND_DESC blend{};
                    const auto attachments = resolve_blend_attachments(desc);
                    blend.IndependentBlendEnable = attachments.size() > 1;
                    for (std::size_t index = 0; index < attachments.size(); ++index)
                        fill_dxgi_blend(blend.RenderTarget[index], attachments[index]);
                    device_->CreateBlendState(&blend, &record.blendState);
                    D3D11_DEPTH_STENCIL_DESC depth{};
                    fill_dxgi_depth(depth, resolve_depth_stencil(desc));
                    device_->CreateDepthStencilState(&depth, &record.depthState);
                    const auto layout = resolve_vertex_layout(desc);
                    if (!layout.attributes.empty()) {
                        const auto vertex = resources_.find(desc.vertexShader);
                        if (vertex != resources_.end() && !vertex->second.shaderBytecode.empty()) {
                            std::vector<D3D11_INPUT_ELEMENT_DESC> input;
                            for (const auto &attribute : layout.attributes) {
                                const auto binding =
                                    std::find_if(layout.bindings.begin(), layout.bindings.end(),
                                                 [&](const auto &value) {
                                                     return value.binding == attribute.binding;
                                                 });
                                input.push_back(
                                    {attribute.semantic.c_str(), attribute.semanticIndex,
                                     dxgi_vertex_format(attribute.format), attribute.binding,
                                     attribute.offset,
                                     binding->perInstance ? D3D11_INPUT_PER_INSTANCE_DATA
                                                          : D3D11_INPUT_PER_VERTEX_DATA,
                                     binding->perInstance ? binding->stepRate : 0});
                            }
                            const auto hr = device_->CreateInputLayout(
                                input.data(), static_cast<UINT>(input.size()),
                                vertex->second.shaderBytecode.data(),
                                vertex->second.shaderBytecode.size(), &record.inputLayout);
                            if (FAILED(hr)) {
                                lastError_ = "D3D11 vertex layout does not match the vertex shader";
                                pipelineValidationFailed = true;
                            }
                        }
                    }
                } else if constexpr (std::is_same_v<T, MaterialDesc>) {
                    record.material = desc;
                }
            },
            description);
        if (pipelineValidationFailed || resourceCreationFailed)
            return false;
        resources_.emplace(handle.id, std::move(record));
        ++stats_.resourceCreates;
        if (const auto *texture = std::get_if<TextureDesc>(&description);
            texture && !texture->initialData.empty()) {
            const auto uploaded =
                upload_texture({handle, 0, 0, texture->width, texture->height, 0, texture->initialData});
            if (!uploaded) {
                if (lastError_.empty())
                    lastError_ = "D3D11 initial texture upload failed";
                else
                    lastError_ = "D3D11 initial texture upload failed: " + lastError_;
                destroy_resource(handle);
                return false;
            } else if (texture->generateMips &&
                       (texture->mipLevels == 0 || texture->mipLevels > 1) &&
                       !generate_mips(handle)) {
                if (lastError_.empty())
                    lastError_ = "D3D11 initial texture mip generation failed";
                else
                    lastError_ = "D3D11 initial texture mip generation failed: " + lastError_;
                destroy_resource(handle);
                return false;
            }
        }
        if (const auto *texture = std::get_if<TextureDesc>(&description); texture) {
            for (const auto &subresource : texture->initialSubresources) {
                if (!upload_texture({handle, subresource.mipLevel, subresource.layer,
                                     subresource.width, subresource.height, subresource.rowPitch,
                                     subresource.data})) {
                    if (lastError_.empty())
                        lastError_ = "D3D11 initial texture subresource upload failed";
                    else
                        lastError_ =
                            "D3D11 initial texture subresource upload failed: " + lastError_;
                    destroy_resource(handle);
                    return false;
                }
            }
        }
        const auto created = resources_.find(handle.id);
        if (created == resources_.end() ||
            ((handle.kind == ResourceKind::Texture2D || handle.kind == ResourceKind::DepthStencil ||
              handle.kind == ResourceKind::Buffer) &&
             !created->second.resource)) {
            if (lastError_.empty())
                lastError_ = "D3D11 resource creation failed";
            return false;
        }
        if (handle.kind == ResourceKind::Sampler && !created->second.sampler) {
            if (lastError_.empty())
                lastError_ = "D3D11 sampler creation failed";
            return false;
        }
        if (handle.kind == ResourceKind::Shader && !created->second.vertexShader &&
            !created->second.pixelShader && !created->second.computeShader) {
            if (lastError_.empty())
                lastError_ = "D3D11 shader creation failed";
            return false;
        }
        if (handle.kind == ResourceKind::Texture2D || handle.kind == ResourceKind::DepthStencil) {
            const auto *texture = std::get_if<TextureDesc>(&description);
            const auto format = texture ? (texture->formatKind == TextureFormat::Unknown
                                               ? texture_format_from_name(texture->format)
                                               : texture->formatKind)
                                        : TextureFormat::Unknown;
            const bool depth =
                handle.kind == ResourceKind::DepthStencil || texture_format_is_depth(format);
            if (!created->second.resource || (depth && !created->second.dsv) ||
                (!depth && !created->second.srv) ||
                (texture && texture->storage && !depth && !created->second.uav) ||
                (texture && texture->renderTarget && !created->second.rtv)) {
                lastError_ = "D3D11 texture view creation failed";
                return false;
            }
        }
        if (handle.kind == ResourceKind::Pipeline) {
            const auto *pipeline = std::get_if<PipelineDesc>(&description);
            if (!created->second.rasterState || !created->second.blendState ||
                !created->second.depthState ||
                (pipeline && !created->second.pipeline.vertexLayout.attributes.empty() &&
                 !created->second.inputLayout)) {
                lastError_ = "D3D11 pipeline state creation failed";
                return false;
            }
        }
        if (created->second.resource)
            resourceUsages_[created->second.resource] = ResourceUsage::Unknown;
        return true;
    }
    void destroy_resource(ResourceHandle handle) override {
        const auto it = resources_.find(handle.id);
        if (it == resources_.end() || it->second.kind != handle.kind)
            return;
        if (boundPipeline_ == &it->second)
            boundPipeline_ = nullptr;
        if (handle.kind == ResourceKind::Shader || handle.kind == ResourceKind::Pipeline)
            pipelineCurrent_ = false;
        if (!it->second.alias && it->second.resource)
            resourceUsages_.erase(it->second.resource);
        resources_.erase(it);
        ++stats_.resourceDestroys;
    }
    bool alias_resource(ResourceHandle logical, ResourceHandle physical) override {
        const auto source = resources_.find(physical.id);
        if (!logical || !physical || source == resources_.end() ||
            source->second.kind != physical.kind || source->second.kind != logical.kind ||
            (source->second.kind != ResourceKind::Texture2D &&
             source->second.kind != ResourceKind::DepthStencil &&
             source->second.kind != ResourceKind::Buffer))
            return false;
        source->second.hasAliases = true;
        ResourceRecord alias;
        alias.kind = source->second.kind;
        alias.resource = source->second.resource;
        alias.srv = source->second.srv;
        alias.uav = source->second.uav;
        alias.rtv = source->second.rtv;
        alias.dsv = source->second.dsv;
        alias.stride = source->second.stride;
        alias.indexBuffer = source->second.indexBuffer;
        alias.constantBuffer = source->second.constantBuffer;
        alias.dynamicConstant = source->second.dynamicConstant;
        alias.structuredCapacity = source->second.structuredCapacity;
        alias.logicalSize = source->second.logicalSize;
        alias.size = source->second.size;
        alias.format = source->second.format;
        alias.uploadFormat = source->second.uploadFormat;
        alias.width = source->second.width;
        alias.height = source->second.height;
        alias.mipLevels = source->second.mipLevels;
        alias.layers = source->second.layers;
        alias.sampleCount = source->second.sampleCount;
        alias.generateMips = source->second.generateMips;
        alias.usage = source->second.usage;
        alias.alias = true;
        if (alias.resource)
            alias.resource->AddRef();
        if (alias.srv)
            alias.srv->AddRef();
        if (alias.uav)
            alias.uav->AddRef();
        if (alias.rtv)
            alias.rtv->AddRef();
        if (alias.dsv)
            alias.dsv->AddRef();
        resources_.emplace(logical.id, std::move(alias));
        return true;
    }
    bool upload_constants(ResourceRecord &record, const void *data,
                          std::size_t bytes) {
        auto *destination = record.resource;
        const auto width = static_cast<UINT>(record.size);
        if (record.dynamicConstant) {
            // This entire transient allocation is replaced at once. Discard
            // renames its backing store without a second buffer or GPU copy.
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context_->Map(destination, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
                return false;
            std::memcpy(mapped.pData, data, bytes);
            if (bytes < width)
                std::memset(static_cast<std::uint8_t *>(mapped.pData) + bytes, 0, width - bytes);
            context_->Unmap(destination, 0);
            return true;
        }
        // Repeated updates to many small DEFAULT buffers can stall together as
        // the driver grows its per-resource upload storage. Keep the original
        // GPU buffers (including aliases and bound slots) and rename only the
        // shared upload source. Immediate-context ordering protects each copy.
        if (width <= maxStreamBytes) {
            auto &stream = constantStreams_[width / constantAlignment - 1];
            if (!stream) {
                D3D11_BUFFER_DESC desc{};
                desc.ByteWidth = width;
                desc.Usage = D3D11_USAGE_DYNAMIC;
                desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                device_->CreateBuffer(&desc, nullptr, &stream);
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (stream && SUCCEEDED(context_->Map(stream, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                std::memcpy(mapped.pData, data, bytes);
                if (bytes < width)
                    std::memset(static_cast<std::uint8_t *>(mapped.pData) + bytes, 0, width - bytes);
                context_->Unmap(stream, 0);
                context_->CopyResource(destination, stream);
                return true;
            }
        }
        // Large constants and devices without a usable upload stream keep
        // the whole-resource path, including zeroed native alignment padding.
        if (bytes < width) {
            paddedConstants_.resize(width);
            std::memcpy(paddedConstants_.data(), data, bytes);
            std::memset(paddedConstants_.data() + bytes, 0, width - bytes);
            data = paddedConstants_.data();
        }
        context_->UpdateSubresource(destination, 0, nullptr, data, 0, 0);
        return true;
    }
    bool update_buffer(const BufferUpdate &update) override {
        const auto it = resources_.find(update.buffer.id);
        if (update.buffer.kind != ResourceKind::Buffer || it == resources_.end() ||
            it->second.kind != ResourceKind::Buffer) {
            lastError_ = "D3D11 buffer handle or resource kind is invalid";
            return false;
        }
        if (!it->second.resource) {
            lastError_ = "D3D11 buffer has no native resource";
            return false;
        }
        const auto logicalSize =
            it->second.constantBuffer ? it->second.logicalSize : it->second.size;
        if (update.data.empty() || update.offset > logicalSize ||
            update.data.size() > logicalSize - update.offset) {
            lastError_ = "D3D11 buffer update exceeds resource size";
            return false;
        }
        if (it->second.constantBuffer) {
            // D3D11 drops constant-buffer updates that specify a destination
            // region. Constant buffers must be replaced as one aligned block.
            if (update.offset != 0 || update.data.size() != it->second.logicalSize) {
                lastError_ = "D3D11 constant-buffer updates must cover the complete logical buffer";
                return false;
            }
            if (!upload_constants(it->second, update.data.data(), update.data.size())) {
                lastError_ = "D3D11 dynamic constant buffer mapping failed";
                return false;
            }
            return true;
        }
        // Keep repeatedly drawn geometry in the default GPU buffer. A whole
        // replacement needs no region and has no untouched range to preserve.
        if (update.offset == 0 && update.data.size() == logicalSize &&
            it->second.structuredCapacity <= logicalSize) {
            context_->UpdateSubresource(it->second.resource, 0, nullptr, update.data.data(), 0, 0);
            return true;
        }
        D3D11_BOX box{};
        box.left = static_cast<UINT>(update.offset);
        box.right = static_cast<UINT>(update.offset + update.data.size());
        box.top = 0;
        box.bottom = 1;
        box.front = 0;
        box.back = 1;
        context_->UpdateSubresource(it->second.resource, 0, &box, update.data.data(),
                                    static_cast<UINT>(update.data.size()), 0);
        return true;
    }
    bool generate_mips(ResourceHandle texture) override {
        const auto it = resources_.find(texture.id);
        if (texture.kind != ResourceKind::Texture2D || it == resources_.end() ||
            it->second.kind != ResourceKind::Texture2D || !it->second.generateMips ||
            !it->second.srv || !context_) {
            lastError_ = "D3D11 mip generation handle or resource is invalid";
            return false;
        }
        context_->GenerateMips(it->second.srv);
        return true;
    }
    ID3D11Texture2D *transfer_target(ResourceHandle handle) noexcept override {
        auto it = resources_.find(handle.id);
        if (handle.kind != ResourceKind::Texture2D || it == resources_.end() ||
            it->second.kind != ResourceKind::Texture2D)
            return nullptr;
        return static_cast<ID3D11Texture2D *>(it->second.resource);
    }
    bool exchange_texture_mips(ResourceHandle live, ResourceHandle next) override {
        return exchange_bc_images(resources_, live, next, [] {});
    }
    bool update_texture(const TextureUpdate &update) override {
        return upload_texture({update.texture, update.mipLevel, update.layer, update.width,
                               update.height, update.rowPitch, update.data, update.x, update.y});
    }
    bool upload_texture(const render_detail::TextureUpload &update) {
        const auto it = resources_.find(update.texture.id);
        if (update.texture.kind != ResourceKind::Texture2D || it == resources_.end() ||
            it->second.kind != ResourceKind::Texture2D || !it->second.resource ||
            update.data.empty() || update.width == 0 || update.height == 0) {
            lastError_ = "D3D11 texture handle or update data is invalid";
            return false;
        }
        auto *texture = static_cast<ID3D11Texture2D *>(it->second.resource);
        D3D11_TEXTURE2D_DESC description{};
        texture->GetDesc(&description);
        const auto layout = render_detail::transfer_layout(it->second.uploadFormat, description.Width,
                                                           description.Height, update);
        if (update.mipLevel >= description.MipLevels || update.layer >= description.ArraySize ||
            description.SampleDesc.Count != 1 || !layout) {
            lastError_ = "D3D11 texture update has an invalid subresource or pitch";
            return false;
        }
        D3D11_BOX box{update.x, update.y, 0, update.x + update.width, update.y + update.height, 1};
        const bool full = !update.x && !update.y &&
            update.width == std::max(1u, description.Width >> update.mipLevel) &&
            update.height == std::max(1u, description.Height >> update.mipLevel);
        context_->UpdateSubresource(
            it->second.resource,
            D3D11CalcSubresource(update.mipLevel, update.layer, description.MipLevels),
            full ? nullptr : &box, update.data.data(), static_cast<UINT>(layout.pitch), 0);
        return true;
    }
    bool resolve_texture(ResourceHandle destination, ResourceHandle source) override {
        const auto destinationIt = resources_.find(destination.id);
        const auto sourceIt = resources_.find(source.id);
        if (!context_ || destination.kind != ResourceKind::Texture2D ||
            source.kind != ResourceKind::Texture2D || destinationIt == resources_.end() ||
            sourceIt == resources_.end() || !destinationIt->second.resource ||
            !sourceIt->second.resource || destination.id == source.id) {
            lastError_ = "D3D11 resolve requires two valid texture resources";
            return false;
        }
        auto *destinationTexture = static_cast<ID3D11Texture2D *>(destinationIt->second.resource);
        auto *sourceTexture = static_cast<ID3D11Texture2D *>(sourceIt->second.resource);
        D3D11_TEXTURE2D_DESC destinationDescription{};
        D3D11_TEXTURE2D_DESC sourceDescription{};
        destinationTexture->GetDesc(&destinationDescription);
        sourceTexture->GetDesc(&sourceDescription);
        if (sourceDescription.SampleDesc.Count <= 1 ||
            destinationDescription.SampleDesc.Count != 1 ||
            sourceDescription.Width != destinationDescription.Width ||
            sourceDescription.Height != destinationDescription.Height ||
            sourceDescription.ArraySize != destinationDescription.ArraySize ||
            sourceDescription.MipLevels != destinationDescription.MipLevels ||
            sourceDescription.Format != destinationDescription.Format ||
            sourceDescription.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
            sourceDescription.Format == DXGI_FORMAT_D32_FLOAT) {
            lastError_ = "D3D11 resolve resources must match and use a color MSAA source";
            return false;
        }
        for (UINT layer = 0; layer < sourceDescription.ArraySize; ++layer) {
            for (UINT mip = 0; mip < sourceDescription.MipLevels; ++mip) {
                const auto subresource =
                    D3D11CalcSubresource(mip, layer, sourceDescription.MipLevels);
                context_->ResolveSubresource(destinationIt->second.resource, subresource,
                                             sourceIt->second.resource, subresource,
                                             sourceDescription.Format);
            }
        }
        return true;
    }
    bool read_texture(const TextureReadbackRequest &request, TextureReadback &result) override {
        result.width = result.height = 0;
        result.rowPitch = 0;
        result.data.clear();
        const auto it = resources_.find(request.texture.id);
        if (!context_ || request.texture.kind != ResourceKind::Texture2D ||
            it == resources_.end() || it->second.kind != ResourceKind::Texture2D ||
            !it->second.resource || request.maxBytes == 0) {
            lastError_ = "D3D11 texture readback handle or request is invalid";
            return false;
        }
        auto *source = static_cast<ID3D11Texture2D *>(it->second.resource);
        D3D11_TEXTURE2D_DESC sourceDescription{};
        source->GetDesc(&sourceDescription);
        const auto supportedFormat = sourceDescription.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                                     sourceDescription.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                     sourceDescription.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                                     sourceDescription.Format == DXGI_FORMAT_R32_FLOAT;
        if (sourceDescription.SampleDesc.Count != 1 ||
            request.mipLevel >= sourceDescription.MipLevels ||
            request.layer >= sourceDescription.ArraySize || !supportedFormat) {
            lastError_ = "D3D11 texture readback requires a single-sample supported color texture";
            return false;
        }
        const auto mipWidth = std::max(1u, sourceDescription.Width >> request.mipLevel);
        const auto mipHeight = std::max(1u, sourceDescription.Height >> request.mipLevel);
        const auto readWidth = request.width == 0 ? mipWidth : request.width;
        const auto readHeight = request.height == 0 ? mipHeight : request.height;
        if (request.x > mipWidth || request.y > mipHeight || readWidth == 0 || readHeight == 0 ||
            readWidth > mipWidth - request.x || readHeight > mipHeight - request.y) {
            lastError_ = "D3D11 texture readback region is outside the selected mip";
            return false;
        }
        const auto pixelSize = bytes_per_pixel(sourceDescription.Format);
        if (readWidth > std::numeric_limits<std::size_t>::max() / pixelSize ||
            readWidth * pixelSize > std::numeric_limits<std::size_t>::max() / readHeight ||
            readWidth * pixelSize * readHeight > request.maxBytes) {
            lastError_ = "D3D11 texture readback exceeds the requested byte limit";
            return false;
        }
        D3D11_TEXTURE2D_DESC stagingDescription = sourceDescription;
        stagingDescription.Width = readWidth;
        stagingDescription.Height = readHeight;
        stagingDescription.MipLevels = 1;
        stagingDescription.ArraySize = 1;
        stagingDescription.Usage = D3D11_USAGE_STAGING;
        stagingDescription.BindFlags = 0;
        stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stagingDescription.MiscFlags = 0;
        stagingDescription.SampleDesc.Count = 1;
        stagingDescription.SampleDesc.Quality = 0;
        const auto packedPitch = static_cast<std::size_t>(readWidth) * pixelSize;
        const auto totalBytes = packedPitch * readHeight;
        // The read below is synchronous. The staging texture is unmapped
        // before it can be reused, and oversized diagnostics stay one-shot.
        CaptureCom<ID3D11Texture2D> temporary;
        auto &cache = totalBytes <= (64u << 20) ? readback_ : temporary;
        if (cache.get()) {
            D3D11_TEXTURE2D_DESC old{};
            cache.get()->GetDesc(&old);
            if (old.Width != readWidth || old.Height != readHeight ||
                old.Format != stagingDescription.Format) {
                cache.value->Release();
                cache.value = nullptr;
            }
        }
        if (!cache.get() &&
            FAILED(device_->CreateTexture2D(&stagingDescription, nullptr, cache.put()))) {
            lastError_ = "D3D11 staging texture creation failed for readback";
            return false;
        }
        auto *staging = cache.get();
        result.data.reserve(totalBytes);
        const D3D11_BOX sourceBox{
            request.x, request.y, 0, request.x + readWidth, request.y + readHeight, 1};
        const auto sourceSubresource =
            D3D11CalcSubresource(request.mipLevel, request.layer, sourceDescription.MipLevels);
        context_->CopySubresourceRegion(staging, 0, 0, 0, 0, source, sourceSubresource, &sourceBox);
        // A readback is an explicit synchronization point. Flush the
        // immediate context before Map so diagnostics never observe a stale
        // staging allocation on a deferred driver/WARP path.
        context_->Flush();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const auto mapResult = context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(mapResult) || !mapped.pData || mapped.RowPitch < readWidth * pixelSize) {
            if (SUCCEEDED(mapResult))
                context_->Unmap(staging, 0);
            lastError_ = "D3D11 staging texture map failed for readback";
            return false;
        }
        result.width = readWidth;
        result.height = readHeight;
        result.rowPitch = packedPitch;
        const auto *pixels = static_cast<const std::uint8_t *>(mapped.pData);
        if (packedPitch == mapped.RowPitch) {
            result.data.insert(result.data.end(), pixels, pixels + totalBytes);
        } else {
            for (std::size_t y = 0; y < readHeight; ++y) {
                const auto *row = pixels + y * mapped.RowPitch;
                result.data.insert(result.data.end(), row, row + packedPitch);
            }
        }
        context_->Unmap(staging, 0);
        return true;
    }
    bool transition_resource(ResourceHandle handle, ResourceUsage usage) override {
        const auto it = resources_.find(handle.id);
        if (it == resources_.end() || it->second.kind != handle.kind || !context_ ||
            !it->second.resource) {
            lastError_ = "D3D11 resource transition handle or device is invalid";
            return false;
        }
        const auto state = resourceUsages_.find(it->second.resource);
        const auto previous =
            state == resourceUsages_.end() ? ResourceUsage::Unknown : state->second;
        if (previous == usage)
            return true;
        const bool write =
            is_color_attachment_usage(usage) || usage == ResourceUsage::DepthStencil ||
            usage == ResourceUsage::ShaderWrite || usage == ResourceUsage::StorageWrite ||
            usage == ResourceUsage::CopyDestination;
        static ID3D11ShaderResourceView *const nullSrvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        static ID3D11UnorderedAccessView *const nullUavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
        if (write) {
            // A previous motion draw may still have the next output in IA slot 1.
            if (previous == ResourceUsage::VertexBuffer && it->second.uav) {
                ID3D11Buffer *empty[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
                UINT zeros[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
                context_->IASetVertexBuffers(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT,
                                             empty, zeros, zeros);
                vertex0_ = nullptr;
            }
            if (vertexSrvs_) {
                context_->VSSetShaderResources(0, vertexSrvs_, nullSrvs);
                vertexSrvs_ = 0;
            }
            if (pixelComputeSrvs_) {
                context_->PSSetShaderResources(0, pixelComputeSrvs_, nullSrvs);
                context_->CSSetShaderResources(0, pixelComputeSrvs_, nullSrvs);
                pixelComputeSrvs_ = 0;
            }
        } else if (targetsBound_) {
            bind_targets(0, nullptr, nullptr);
        }
        if (uavsBound_) {
            context_->CSSetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, nullUavs,
                                                nullptr);
            uavsBound_ = false;
        }
        resourceUsages_[it->second.resource] = usage;
        ++stats_.barriers;
        return true;
    }
    void set_render_target(ResourceHandle target) override {
        if (!context_)
            return;
        if (target) {
            const auto it = resources_.find(target.id);
            if (target.kind != ResourceKind::Texture2D || it == resources_.end() ||
                !it->second.rtv) {
                lastError_ = "D3D11 render target handle has no valid render-target view";
                return;
            }
            bind_targets(1, &it->second.rtv, nullptr);
            currentRenderTarget_ = target.id;
            currentDepthTarget_ = 0;
            return;
        }
        if (renderTarget_) {
            bind_targets(1, &renderTarget_, depthView_);
            currentRenderTarget_ = 0;
            currentDepthTarget_ = 0;
        }
    }
    void set_render_targets(ResourceHandle color, ResourceHandle depth) override {
        if (!context_)
            return;
        // Present records an empty attachment pair to select the swapchain.
        // Depth-only passes also omit color, but must not write the backbuffer.
        if (!color && !depth) {
            currentRenderTarget_ = currentDepthTarget_ = 0;
            bind_targets(renderTarget_ ? 1u : 0u, renderTarget_ ? &renderTarget_ : nullptr, nullptr);
            // A previous bloom mip or scaled target can leave a smaller scissor.
            set_editor_viewport(editorViewport_);
            return;
        }
        const bool editorBackbuffer = editorViewport_.enabled && editorViewport_.strictTarget;
        if (editorViewport_.enabled && !editorBackbuffer && color) {
            // The native editor composites an explicit offscreen scene into
            // its docked viewport. Keep the graph target and full texture extent.
            bind_editor_render_target(color, depth, false);
            return;
        }
        ID3D11RenderTargetView *rtv =
            editorBackbuffer ? renderTarget_ : (color ? renderTarget_ : nullptr);
        ID3D11DepthStencilView *dsv = nullptr;
        const auto colorIt = resources_.find(color.id);
        const auto depthIt = resources_.find(depth.id);
        if (!editorBackbuffer && color && colorIt != resources_.end() && colorIt->second.rtv)
            rtv = colorIt->second.rtv;
        if (!editorBackbuffer && color &&
            (color.kind != ResourceKind::Texture2D || colorIt == resources_.end() ||
             !colorIt->second.rtv)) {
            lastError_ = "D3D11 color target handle has no valid render-target view";
            return;
        }
        if (depth) {
            if (depth.kind != ResourceKind::DepthStencil || depthIt == resources_.end() ||
                !depthIt->second.dsv) {
                lastError_ = "D3D11 depth target handle has no valid depth-stencil view";
                return;
            }
            dsv = depthIt->second.dsv;
        }
        currentRenderTarget_ = color ? color.id : 0;
        currentDepthTarget_ = depth ? depth.id : 0;
        bind_targets(rtv ? 1u : 0u, rtv ? &rtv : nullptr, dsv);
        if (!editorBackbuffer) {
            const auto target = colorIt != resources_.end() ? colorIt : depthIt;
            if (target != resources_.end()) {
                D3D11_VIEWPORT viewport{0,
                                        0,
                                        static_cast<float>(target->second.width),
                                        static_cast<float>(target->second.height),
                                        0,
                                        1};
                D3D11_RECT scissor{0, 0, static_cast<LONG>(target->second.width),
                                   static_cast<LONG>(target->second.height)};
                context_->RSSetViewports(1, &viewport);
                context_->RSSetScissorRects(1, &scissor);
            }
        }
    }
    bool bind_editor_render_target(ResourceHandle color, ResourceHandle depth,
                                   bool clearAttachments) override {
        if (!context_) {
            lastError_ = "D3D11 editor target bind has no device context";
            return false;
        }
        ID3D11RenderTargetView *rtv = renderTarget_;
        if (color) {
            const auto colorIt = resources_.find(color.id);
            if (color.kind != ResourceKind::Texture2D || colorIt == resources_.end() ||
                !colorIt->second.rtv) {
                lastError_ = "D3D11 editor target bind color resource is invalid";
                return false;
            }
            rtv = colorIt->second.rtv;
        }
        ID3D11DepthStencilView *dsv = nullptr;
        auto depthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        if (depth) {
            const auto depthIt = resources_.find(depth.id);
            if (depth.kind != ResourceKind::DepthStencil || depthIt == resources_.end() ||
                !depthIt->second.dsv) {
                lastError_ = "D3D11 editor target bind depth resource is invalid";
                return false;
            }
            dsv = depthIt->second.dsv;
            depthFormat = depthIt->second.format;
        }
        bind_targets(rtv ? 1u : 0u, rtv ? &rtv : nullptr, dsv);
        currentRenderTarget_ = color ? color.id : 0;
        currentDepthTarget_ = depth ? depth.id : 0;
        if (color) {
            const auto &target = resources_.at(color.id);
            const D3D11_VIEWPORT viewport{
                0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
            const D3D11_RECT scissor{0, 0, static_cast<LONG>(target.width),
                                     static_cast<LONG>(target.height)};
            context_->RSSetViewports(1, &viewport);
            context_->RSSetScissorRects(1, &scissor);
        } else if (editorViewport_.enabled) {
            set_editor_viewport(editorViewport_);
        }
        if (clearAttachments && rtv) {
            constexpr float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            context_->ClearRenderTargetView(rtv, clear);
        }
        if (clearAttachments && dsv) {
            context_->ClearDepthStencilView(dsv, depth_clear_flags(depthFormat), 1.0f, 0);
        }
        return true;
    }
    void set_render_targets(const std::vector<ResourceHandle> &colors, ResourceHandle depth,
                            bool clearAttachments) override {
        if (!context_)
            return;
        const bool editorBackbuffer = editorViewport_.enabled && editorViewport_.strictTarget;
        if (colors.size() <= 1) {
            set_render_targets(colors.empty() ? ResourceHandle{} : colors.front(), depth);
            if (clearAttachments) {
                constexpr float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                if (!colors.empty()) {
                    if (editorBackbuffer) {
                        if (renderTarget_)
                            context_->ClearRenderTargetView(renderTarget_, clear);
                    } else {
                        const auto color = resources_.find(colors.front().id);
                        if (color != resources_.end() && color->second.rtv)
                            context_->ClearRenderTargetView(color->second.rtv, clear);
                    }
                }
                if (depth) {
                    const auto depthResource = resources_.find(depth.id);
                    if (depthResource != resources_.end() && depthResource->second.dsv) {
                        context_->ClearDepthStencilView(
                            depthResource->second.dsv,
                            depth_clear_flags(depthResource->second.format), 1.0f, 0);
                    }
                }
            }
            return;
        }
        std::array<ID3D11RenderTargetView *, 8> rtvs{};
        if (editorBackbuffer && colors.size() > 1) {
            lastError_ = "D3D11 editor viewport supports one color attachment at a time";
            return;
        }
        for (std::size_t index = 0; index < colors.size() && index < rtvs.size(); ++index) {
            const auto it = resources_.find(colors[index].id);
            if (editorBackbuffer && index == 0) {
                rtvs[index] = renderTarget_;
            } else {
                if (colors[index].kind != ResourceKind::Texture2D || it == resources_.end() ||
                    !it->second.rtv) {
                    lastError_ = "D3D11 color attachment has no valid render-target view";
                    return;
                }
                rtvs[index] = it->second.rtv;
            }
        }
        ID3D11DepthStencilView *dsv = nullptr;
        auto depthFormat = DXGI_FORMAT_UNKNOWN;
        if (depth) {
            const auto it = resources_.find(depth.id);
            if (depth.kind != ResourceKind::DepthStencil || it == resources_.end() ||
                !it->second.dsv) {
                lastError_ = "D3D11 depth attachment has no valid depth-stencil view";
                return;
            }
            dsv = it->second.dsv;
            depthFormat = it->second.format;
        }
        bind_targets(
            static_cast<UINT>(std::min<std::size_t>(colors.size(), rtvs.size())), rtvs.data(), dsv);
        currentRenderTarget_ = colors.empty() ? 0 : colors.front().id;
        currentDepthTarget_ = depth ? depth.id : 0;
        if (!editorBackbuffer && !colors.empty()) {
            const auto &target = resources_.at(colors.front().id);
            D3D11_VIEWPORT viewport{
                0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
            D3D11_RECT scissor{0, 0, static_cast<LONG>(target.width),
                               static_cast<LONG>(target.height)};
            context_->RSSetViewports(1, &viewport);
            context_->RSSetScissorRects(1, &scissor);
        }
        if (clearAttachments) {
            constexpr float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            for (const auto rtv : rtvs)
                if (rtv)
                    context_->ClearRenderTargetView(rtv, clear);
            if (depth && dsv)
                context_->ClearDepthStencilView(dsv, depth_clear_flags(depthFormat), 1.0f, 0);
        }
    }
    bool clear_render_attachments(const std::vector<ResourceHandle> &colors, ResourceHandle depth,
                                  bool clearColors, bool clearDepth) override {
        if (!context_)
            return false;
        if (clearColors)
            for (const auto color : colors) {
                const auto found = resources_.find(color.id);
                if (found == resources_.end() || !found->second.rtv)
                    return false;
                constexpr float clear[]{0, 0, 0, 1};
                context_->ClearRenderTargetView(found->second.rtv, clear);
            }
        if (clearDepth && depth) {
            const auto found = resources_.find(depth.id);
            if (found == resources_.end() || !found->second.dsv)
                return false;
            context_->ClearDepthStencilView(found->second.dsv,
                                            depth_clear_flags(found->second.format), 1, 0);
        }
        return true;
    }
    void set_viewport(float x, float y, float width, float height, float minDepth,
                      float maxDepth) override {
        if (!context_)
            return;
        D3D11_VIEWPORT viewport{x, y, width, height, minDepth, maxDepth};
        context_->RSSetViewports(1, &viewport);
    }
    bool set_editor_viewport(const EditorViewportSeam &seam) override {
        if (!context_) {
            lastError_ = "D3D11 editor viewport seam has no device context";
            return false;
        }
        const auto clamp_long = [](float value, bool upper) -> LONG {
            if (!std::isfinite(value))
                return 0;
            const auto rounded =
                static_cast<long long>(upper ? std::ceil(value) : std::floor(value));
            return static_cast<LONG>(
                std::clamp<long long>(rounded, 0, std::numeric_limits<LONG>::max()));
        };
        if (!seam.enabled) {
            editorViewport_ = {};
            set_viewport(0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f,
                         1.0f);
            const D3D11_RECT full{
                0, 0,
                static_cast<LONG>(std::min<std::uint32_t>(
                    width_, static_cast<std::uint32_t>(std::numeric_limits<LONG>::max()))),
                static_cast<LONG>(std::min<std::uint32_t>(
                    height_, static_cast<std::uint32_t>(std::numeric_limits<LONG>::max())))};
            context_->RSSetScissorRects(1, &full);
            return true;
        }
        if (!seam.viewport.valid()) {
            lastError_ = "D3D11 editor viewport seam has an invalid viewport";
            return false;
        }
        const auto scissor = seam.scissor.valid() ? seam.scissor : seam.viewport;
        if (!scissor.valid()) {
            lastError_ = "D3D11 editor viewport seam has an invalid scissor";
            return false;
        }
        set_viewport(seam.viewport.x, seam.viewport.y, seam.viewport.width, seam.viewport.height,
                     0.0f, 1.0f);
        const D3D11_RECT nativeScissor{clamp_long(scissor.x, false), clamp_long(scissor.y, false),
                                       clamp_long(scissor.x + scissor.width, true),
                                       clamp_long(scissor.y + scissor.height, true)};
        if (nativeScissor.right <= nativeScissor.left ||
            nativeScissor.bottom <= nativeScissor.top) {
            lastError_ = "D3D11 editor viewport seam scissor is empty";
            return false;
        }
        context_->RSSetScissorRects(1, &nativeScissor);
        editorViewport_ = seam;
        return true;
    }
    void begin_frame() override {
        ++stats_.frames;
        reset_draw_cache();
        // All transient allocations precede begin_frame. Drop unused nodes
        // now so a smaller graph does not retain the previous scene's storage.
        if (spareUniformCount_) {
            for (auto &bin : spareUniforms_) {
                for (const auto &node : bin)
                    resourceUsages_.erase(node.mapped().resource);
                bin.clear();
            }
            spareUniformCount_ = 0;
        }
        spareMaterials_.clear();
        // The graph has acquired all its streams from this slot. Retire
        // them back to it after submission, rotating before the next graph.
        auto &pool = structuredSlots_[acquireStream_];
        for (const auto &node : pool) {
            resourceUsages_.erase(node.mapped().resource);
            spareStructuredBytes_ -= node.mapped().structuredCapacity * (node.mapped().uploadPage ? 2u : 1u);
        }
        pool.clear();
        retireStream_ = acquireStream_;
        acquireStream_ = (acquireStream_ + 1) % streamCount_;
        transientTextures_.begin_frame([this](auto &old) { evict_texture(old); });
        submittedQueueBatches_.clear();
        currentRenderTarget_ = 0;
        currentDepthTarget_ = 0;
        if (device_) {
            const auto reason = device_->GetDeviceRemovedReason();
            if (reason == DXGI_ERROR_DEVICE_REMOVED || reason == DXGI_ERROR_DEVICE_RESET) {
                lastError_ = "D3D11 device lost before frame begin hr=" +
                             std::to_string(static_cast<long long>(reason));
                capabilities_.deviceState = RenderDeviceState::Lost;
                return;
            }
        }
        if (context_) {
            D3D11_VIEWPORT viewport{
                0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
            context_->RSSetViewports(1, &viewport);
            const D3D11_RECT scissor{
                0, 0,
                static_cast<LONG>(std::min<std::uint32_t>(
                    width_, static_cast<std::uint32_t>(std::numeric_limits<LONG>::max()))),
                static_cast<LONG>(std::min<std::uint32_t>(
                    height_, static_cast<std::uint32_t>(std::numeric_limits<LONG>::max())))};
            context_->RSSetScissorRects(1, &scissor);
            if (editorViewport_.enabled)
                set_editor_viewport(editorViewport_);
            if (!renderTarget_)
                return;
            constexpr float clear[4] = {0.035f, 0.045f, 0.065f, 1.0f};
            bind_targets(1, &renderTarget_, depthView_);
            context_->ClearRenderTargetView(renderTarget_, clear);
            if (depthView_)
                context_->ClearDepthStencilView(depthView_, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                                1.0f, 0);
            if (editorViewport_.enabled)
                set_editor_viewport(editorViewport_);
        }
    }
    bool begin_queue(RenderQueue, std::uint32_t batchIndex,
                     const std::vector<std::uint32_t> &waitBatches) override {
        for (const auto waitBatch : waitBatches) {
            if (waitBatch >= submittedQueueBatches_.size() || !submittedQueueBatches_[waitBatch]) {
                lastError_ = "D3D11 queue batch wait references an unsignaled batch";
                return false;
            }
        }
        if (submittedQueueBatches_.size() <= batchIndex)
            submittedQueueBatches_.resize(batchIndex + 1, false);
        submittedQueueBatches_[batchIndex] = true;
        ++stats_.queueSubmissions;
        return context_ != nullptr;
    }
    void begin_debug_label(std::string_view) override {
        ++stats_.debugMarkers;
    }
    void end_debug_label() override {
    }
    void execute(const RenderPassContext &) override {
        ++stats_.passes;
    }
    void end_pass() override {
        if (!device_)
            return;
        const auto reason = device_->GetDeviceRemovedReason();
        if (reason == DXGI_ERROR_DEVICE_REMOVED || reason == DXGI_ERROR_DEVICE_RESET) {
            lastError_ =
                "D3D11 device lost after pass hr=" + std::to_string(static_cast<long long>(reason));
            capabilities_.deviceState = RenderDeviceState::Lost;
        }
    }
    void bind_pipeline(std::string_view name) override {
        for (auto &[id, resource] : resources_) {
            if (resource.kind == ResourceKind::Pipeline && resource.pipeline.name == name) {
                bind_pipeline(ResourceHandle{id, ResourceKind::Pipeline});
                return;
            }
        }
        boundPipeline_ = nullptr;
        lastError_ = "D3D11 pipeline name is invalid: " + std::string(name);
    }
    struct PipelineShaders {
        const ResourceRecord *vertex{}, *pixel{}, *compute{};
    };
    void bind_pipeline(ResourceHandle handle) override {
        PipelineShaders shaders;
        bind_pipeline_shaders(handle, shaders);
    }
    void bind_pipeline_shaders(ResourceHandle handle, PipelineShaders &shaders) {
        const auto pipeline = resources_.find(handle.id);
        if (pipeline == resources_.end() || pipeline->second.kind != ResourceKind::Pipeline ||
            handle.kind != ResourceKind::Pipeline) {
            boundPipeline_ = nullptr;
            lastError_ = "D3D11 pipeline handle is invalid";
            return;
        }
        const bool unchanged = pipelineCurrent_ && boundPipeline_ == &pipeline->second;
        boundPipeline_ = &pipeline->second;
        if (!boundPipeline_->pipeline.computeShader) {
            const auto colorTarget = resources_.find(currentRenderTarget_);
            const auto depthTarget = resources_.find(currentDepthTarget_);
            const auto expectedColorFormat =
                format_of(boundPipeline_->pipeline.colorFormats.empty()
                              ? std::string_view(boundPipeline_->pipeline.colorFormat)
                              : std::string_view(boundPipeline_->pipeline.colorFormats.front()));
            const auto expectedDepthFormat = format_of(boundPipeline_->pipeline.depthFormat);
            if (colorTarget != resources_.end() &&
                (colorTarget->second.kind != ResourceKind::Texture2D ||
                 colorTarget->second.format != expectedColorFormat ||
                 colorTarget->second.sampleCount != boundPipeline_->pipeline.sampleCount)) {
                lastError_ = "D3D11 pipeline color format or sample count does not match the "
                             "active render target";
                boundPipeline_ = nullptr;
                return;
            }
            if (depthTarget != resources_.end() &&
                (depthTarget->second.kind != ResourceKind::DepthStencil ||
                 depthTarget->second.format != expectedDepthFormat ||
                 depthTarget->second.sampleCount != boundPipeline_->pipeline.sampleCount)) {
                lastError_ = "D3D11 pipeline depth format or sample count does not match the "
                             "active depth target";
                boundPipeline_ = nullptr;
                return;
            }
        }
        const auto resolve = [this](std::uint32_t id) -> const ResourceRecord * {
            if (!id)
                return nullptr;
            const auto it = resources_.find(id);
            return it != resources_.end() ? &it->second : nullptr;
        };
        const auto &desc = boundPipeline_->pipeline;
        shaders = {resolve(desc.vertexShader), resolve(desc.fragmentShader),
                   resolve(desc.computeShader)};
        // Target formats and shader handles above are checked on every bind.
        if (unchanged)
            return;
        auto *vs = shaders.vertex ? shaders.vertex->vertexShader : nullptr;
        auto *ps = shaders.pixel ? shaders.pixel->pixelShader : nullptr;
        auto *cs = shaders.compute ? shaders.compute->computeShader : nullptr;
        context_->VSSetShader(vs, nullptr, 0);
        context_->PSSetShader(ps, nullptr, 0);
        context_->CSSetShader(cs, nullptr, 0);
        const auto constants = boundPipeline_->pipeline.blendConstants;
        const float blendFactor[4] = {constants.x, constants.y, constants.z, constants.w};
        context_->OMSetBlendState(boundPipeline_->blendState, blendFactor, 0xffffffffu);
        context_->OMSetDepthStencilState(
            boundPipeline_->depthState,
            resolve_depth_stencil(boundPipeline_->pipeline).stencilReference);
        context_->RSSetState(boundPipeline_->rasterState);
        context_->IASetInputLayout(boundPipeline_->inputLayout);
        context_->IASetPrimitiveTopology(topology(boundPipeline_->pipeline.topology));
        pipelineCurrent_ = true;
    }
    void bind_material(ResourceHandle handle) override {
        const auto material = resources_.find(handle.id);
        if (material == resources_.end() || material->second.kind != ResourceKind::Material ||
            handle.kind != ResourceKind::Material) {
            lastError_ = "D3D11 material handle is invalid";
            return;
        }
        ++stats_.materialBinds;
        PipelineShaders shaders;
        bind_pipeline_shaders(material->second.material.pipeline, shaders);
        if (!boundPipeline_)
            return;
        for (const auto &binding : material->second.material.bindings) {
            if (binding.space != 0) {
                lastError_ = "D3D11 does not support non-zero shader register spaces; binding '" +
                             binding.name + "' requested space=" + std::to_string(binding.space);
                return;
            }
            bool reflectionAvailable = false;
            bool found = false;
            for (const auto *shader : {shaders.vertex, shaders.pixel, shaders.compute}) {
                if (!shader || shader->shaderBindings.empty())
                    continue;
                reflectionAvailable = true;
                if (std::any_of(shader->shaderBindings.begin(), shader->shaderBindings.end(),
                                [&](const auto &reflected) {
                                    return shader_binding_matches(reflected, binding);
                                })) {
                    found = true;
                    break;
                }
            }
            if (reflectionAvailable && !found) {
                lastError_ = "D3D11 material '" + material->second.material.name + "' binding '" +
                             binding.name +
                             "' does not match shader slot=" + std::to_string(binding.slot) +
                             " space=" + std::to_string(binding.space) +
                             " type=" + descriptor_type_name(binding.type);
                return;
            }
        }
        for (const auto &binding : material->second.material.bindings) {
            const bool scalar = binding.resources.empty();
            const auto *handles = scalar ? &binding.resource : binding.resources.data();
            const auto count = scalar ? std::size_t{1} : binding.resources.size();
            if (count == 1 && !*handles)
                continue;
            const auto resolve = [&](auto &slots, auto get, const char *kind) {
                if (slots.size() < count)
                    slots.resize(count);
                for (std::size_t i = 0; i < count; ++i) {
                    const auto resource = resources_.find(handles[i].id);
                    auto *value = resource == resources_.end() ? nullptr : get(resource->second);
                    if (!value) {
                        lastError_ = std::string("D3D11 ") + kind + " array binding '" +
                                     binding.name + "' contains an invalid resource";
                        return false;
                    }
                    slots[i] = value;
                }
                return true;
            };
            const auto length = static_cast<UINT>(count);
            const auto type = binding.type;
            if (type == DescriptorType::Texture || type == DescriptorType::StructuredBuffer) {
                const bool structured = type == DescriptorType::StructuredBuffer;
                if (!resolve(bindingSrvs_, [](const auto &r) { return r.srv; },
                             structured ? "structured buffer" : "texture"))
                    return;
                if (binding.slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT ||
                    count > D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - binding.slot) {
                    lastError_ = "D3D11 shader resource array exceeds slot count";
                    return;
                }
                if (structured) {
                    vertexSrvs_ = std::max(vertexSrvs_, binding.slot + length);
                    context_->VSSetShaderResources(binding.slot, length, bindingSrvs_.data());
                }
                pixelComputeSrvs_ = std::max(pixelComputeSrvs_, binding.slot + length);
                context_->PSSetShaderResources(binding.slot, length, bindingSrvs_.data());
                context_->CSSetShaderResources(binding.slot, length, bindingSrvs_.data());
            } else if (type == DescriptorType::StorageTexture ||
                       type == DescriptorType::StorageBuffer) {
                const bool texture = type == DescriptorType::StorageTexture;
                if (!resolve(bindingUavs_, [](const auto &r) { return r.uav; },
                             texture ? "storage texture" : "storage buffer"))
                    return;
                context_->CSSetUnorderedAccessViews(binding.slot, length, bindingUavs_.data(),
                                                    nullptr);
                uavsBound_ = true;
            } else if (type == DescriptorType::UniformBuffer) {
                const auto buffer = [](const auto &r) {
                    return static_cast<ID3D11Buffer *>(r.resource);
                };
                if (!resolve(bindingBuffers_, buffer, "uniform buffer"))
                    return;
                context_->VSSetConstantBuffers(binding.slot, length, bindingBuffers_.data());
                context_->PSSetConstantBuffers(binding.slot, length, bindingBuffers_.data());
                context_->CSSetConstantBuffers(binding.slot, length, bindingBuffers_.data());
            } else if (type == DescriptorType::Sampler) {
                if (!resolve(bindingSamplers_, [](const auto &r) { return r.sampler; }, "sampler"))
                    return;
                context_->PSSetSamplers(binding.slot, length, bindingSamplers_.data());
                context_->CSSetSamplers(binding.slot, length, bindingSamplers_.data());
            } else {
                continue;
            }
            ++stats_.descriptorBinds;
        }
    }
    bool update_material(ResourceHandle handle, const MaterialDesc &description) override {
        const auto material = resources_.find(handle.id);
        if (handle.kind != ResourceKind::Material || material == resources_.end() ||
            material->second.kind != ResourceKind::Material) {
            lastError_ = "D3D11 material handle not found";
            return false;
        }
        material->second.material = description;
        if (boundPipeline_ == &material->second)
            boundPipeline_ = nullptr;
        return true;
    }
    void bind_uniform_buffer(ResourceHandle handle, std::uint32_t slot,
                             std::uint32_t space) override {
        if (space != 0) {
            lastError_ = "D3D11 does not support non-zero shader register spaces";
            return;
        }
        if (!context_ || slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT) {
            lastError_ = "D3D11 uniform buffer binding has invalid command state or slot";
            return;
        }
        const auto resource = resources_.find(handle.id);
        if (handle.kind != ResourceKind::Buffer || resource == resources_.end() ||
            resource->second.kind != ResourceKind::Buffer || !resource->second.resource) {
            lastError_ = "D3D11 uniform buffer handle is invalid";
            return;
        }
        auto *buffer = static_cast<ID3D11Buffer *>(resource->second.resource);
        context_->VSSetConstantBuffers(slot, 1, &buffer);
        context_->PSSetConstantBuffers(slot, 1, &buffer);
        context_->CSSetConstantBuffers(slot, 1, &buffer);
    }
    bool bind_uniform_range(ResourceHandle handle, std::uint32_t slot, std::uint32_t space,
                            std::uint32_t byteOffset, std::uint32_t byteSize) override {
        const auto it = resources_.find(handle.id);
        if (!capabilities_.supportsUniformBufferRanges || space ||
            slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ||
            handle.kind != ResourceKind::Buffer || it == resources_.end() ||
            !it->second.constantBuffer || !it->second.resource || !byteSize ||
            (byteOffset | byteSize) % 256 || byteOffset > it->second.logicalSize ||
            byteSize > it->second.logicalSize - byteOffset) {
            lastError_ = "D3D11 invalid constant buffer range";
            return false;
        }
        auto *buffer = static_cast<ID3D11Buffer *>(it->second.resource);
        const UINT first = byteOffset / 16, count = byteSize / 16;
        context1_->VSSetConstantBuffers1(slot, 1, &buffer, &first, &count);
        context1_->PSSetConstantBuffers1(slot, 1, &buffer, &first, &count);
        context1_->CSSetConstantBuffers1(slot, 1, &buffer, &first, &count);
        ++stats_.descriptorBinds;
        return true;
    }
    void bind_mesh_index(const ResourceRecord &record) {
        auto *buffer = static_cast<ID3D11Buffer *>(record.resource);
        if (index_ == buffer && indexFormat_ == record.format)
            return;
        context_->IASetIndexBuffer(buffer, record.format, 0);
        index_ = record.uav ? nullptr : buffer;
        indexFormat_ = record.format;
    }
    bool bind_mesh_vertices(ResourceHandle primary, const ResourceRecord &record,
                            const std::vector<VertexBufferBinding> &explicitBindings) {
        const auto &layout = boundPipeline_->pipeline.vertexLayout;
        if (explicitBindings.empty() && record.size && record.size <= UINT_MAX &&
            (layout.bindings.empty() ||
             (layout.bindings.size() == 1 && layout.bindings.front().binding == 0))) {
            const UINT stride = layout.bindings.empty() ? record.stride : layout.bindings.front().stride;
            auto *buffer = static_cast<ID3D11Buffer *>(record.resource);
            if (vertex0_ != buffer || vertexStride_ != stride) {
                constexpr UINT offset = 0;
                context_->IASetVertexBuffers(0, 1, &buffer, &stride, &offset);
                vertex0_ = record.uav ? nullptr : buffer;
                vertexStride_ = stride;
            }
            return true;
        }
        DrawVertexBindings bindings;
        if (!draw_vertex_bindings(boundPipeline_->pipeline, primary, explicitBindings, bindings,
                                  lastError_))
            return false;
        vertex0_ = nullptr;
        for (const auto &binding : bindings) {
            const auto found = resources_.find(binding.buffer.id);
            if (found == resources_.end() || found->second.kind != ResourceKind::Buffer ||
                binding.offset >= found->second.size ||
                found->second.size - binding.offset > UINT_MAX) {
                lastError_ = "vertex stream buffer or offset is invalid";
                return false;
            }
            const auto definition =
                std::find_if(layout.bindings.begin(), layout.bindings.end(),
                             [&](const auto &value) { return value.binding == binding.binding; });
            if (!found->second.resource) {
                lastError_ = "missing D3D11 vertex buffer";
                return false;
            }
            const UINT stride =
                definition == layout.bindings.end() ? found->second.stride : definition->stride;
            const UINT offset = static_cast<UINT>(binding.offset);
            auto *buffer = static_cast<ID3D11Buffer *>(found->second.resource);
            context_->IASetVertexBuffers(binding.binding, 1, &buffer, &stride, &offset);
        }
        return true;
    }
    void draw_sprite(const SpriteDraw &draw) override {
        ++stats_.drawCalls;
        ++stats_.spriteCalls;
        if (!context_ || !boundPipeline_) {
            lastError_ = "D3D11 sprite draw has invalid command state";
            return;
        }
        if (draw.texture) {
            const auto texture = resources_.find(draw.texture.id);
            if (draw.texture.kind != ResourceKind::Texture2D || texture == resources_.end() ||
                !texture->second.srv) {
                lastError_ = "D3D11 sprite draw texture is invalid";
                return;
            }
            auto *srv = texture->second.srv;
            context_->PSSetShaderResources(0, 1, &srv);
            pixelComputeSrvs_ = std::max(pixelComputeSrvs_, 1u);
        }
        context_->Draw(6, 0);
    }
    void draw_mesh(const MeshDraw &draw) override {
        ++stats_.drawCalls;
        ++stats_.meshCalls;
        if (!context_ || !boundPipeline_) {
            lastError_ = "D3D11 mesh draw has invalid command state";
            return;
        }
        auto vertex = resources_.find(draw.vertexBuffer.id);
        auto index = resources_.find(draw.indexBuffer.id);
        if (vertex != resources_.end() && index != resources_.end() &&
            draw.vertexBuffer.kind == ResourceKind::Buffer &&
            draw.indexBuffer.kind == ResourceKind::Buffer &&
            vertex->second.kind == ResourceKind::Buffer &&
            index->second.kind == ResourceKind::Buffer && vertex->second.resource &&
            index->second.resource && index->second.indexBuffer &&
            indexed_range_fits(index->second.size, draw.firstIndex, draw.indexCount,
                               index->second.stride)) {
            if (!bind_mesh_vertices(draw.vertexBuffer, vertex->second, draw.vertexBindings))
                return;
            bind_mesh_index(index->second);
            if (!draw.instanceCount) {
                lastError_ = "instance count must be non-zero";
                return;
            }
            context_->DrawIndexedInstanced(draw.indexCount, draw.instanceCount, draw.firstIndex,
                                           draw.vertexOffset, draw.firstInstance);
            return;
        }
        lastError_ = "D3D11 mesh draw buffers are invalid";
    }
    bool dispatch(const DispatchDesc &dispatch) override {
        if (!context_ || dispatch.groupCountX == 0 || dispatch.groupCountY == 0 ||
            dispatch.groupCountZ == 0) {
            lastError_ = "D3D11 dispatch has invalid command state or zero group count";
            return false;
        }
        const auto shader = boundPipeline_ ? resources_.find(boundPipeline_->pipeline.computeShader)
                                           : resources_.end();
        if (shader == resources_.end() || !shader->second.computeShader) {
            lastError_ = "D3D11 dispatch requires a compute shader pipeline";
            return false;
        }
        ++stats_.dispatchCalls;
        context_->Dispatch(dispatch.groupCountX, dispatch.groupCountY, dispatch.groupCountZ);
        return true;
    }
    void draw_mesh_indirect(const IndirectMeshDraw &draw) override {
        if (!context_ || !boundPipeline_ || !draw.argumentBuffer || !draw.vertexBuffer ||
            !draw.indexBuffer || draw.maxDrawCount == 0 ||
            draw.stride < sizeof(std::uint32_t) * 5) {
            lastError_ = "D3D11 indirect draw has invalid command state";
            return;
        }
        const auto vertex = resources_.find(draw.vertexBuffer.id);
        const auto index = resources_.find(draw.indexBuffer.id);
        const auto arguments = resources_.find(draw.argumentBuffer.id);
        if (vertex == resources_.end() || index == resources_.end() ||
            arguments == resources_.end() || draw.vertexBuffer.kind != ResourceKind::Buffer ||
            draw.indexBuffer.kind != ResourceKind::Buffer ||
            draw.argumentBuffer.kind != ResourceKind::Buffer ||
            vertex->second.kind != ResourceKind::Buffer ||
            index->second.kind != ResourceKind::Buffer ||
            arguments->second.kind != ResourceKind::Buffer || !vertex->second.resource ||
            !index->second.resource || !arguments->second.resource ||
            !index->second.indexBuffer ||
            index->second.size < index_element_bytes(index->second.stride) ||
            !indirect_arguments_fit(arguments->second.size, draw)) {
            lastError_ = "D3D11 indirect draw references an invalid buffer";
            return;
        }
        auto *args = static_cast<ID3D11Buffer *>(arguments->second.resource);
        if (!bind_mesh_vertices(draw.vertexBuffer, vertex->second, draw.vertexBindings))
            return;
        bind_mesh_index(index->second);
        for (std::uint32_t index = 0; index < draw.maxDrawCount; ++index) {
            const auto byteOffset =
                draw.argumentOffset + static_cast<std::size_t>(index) * draw.stride;
            context_->DrawIndexedInstancedIndirect(args, static_cast<UINT>(byteOffset));
            ++stats_.drawCalls;
            ++stats_.meshCalls;
            ++stats_.indirectDrawCalls;
        }
    }
    void end_frame() override {
        if (!swapChain_)
            return;
        capture_ui_surface_once();
        ui::UiTimer presentTimer(ui::UiStage::Present);
        const auto result = swapChain_->Present(vsync_ ? 1 : 0, 0);
        if (FAILED(result)) {
            lastError_ =
                "D3D11 present failed hr=" + std::to_string(static_cast<long long>(result));
#if defined(SHINKOU_PLATFORM_WINDOWS)
            append_debug_messages();
#endif
            capabilities_.deviceState =
                result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET
                    ? RenderDeviceState::Lost
                    : RenderDeviceState::NeedsResize;
        }
    }
    void discard_frame() override {
        ++stats_.discardedFrames;
        // D3D11 records directly into the immediate context. Unbind the
        // render targets so a failed graph cannot accidentally present them.
        if (context_)
            bind_targets(0, nullptr, nullptr);
    }
    void wait_idle() override {
        if (!context_)
            return;
        D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
        ID3D11Query *done = nullptr;
        if (device_ && SUCCEEDED(device_->CreateQuery(&desc, &done))) {
            context_->End(done);
            context_->Flush();
            while (context_->GetData(done, nullptr, 0, 0) == S_FALSE)
                SwitchToThread();
            done->Release();
        }
    }
    RenderPassCounters pass_counters() const noexcept override {
        return {stats_.drawCalls, stats_.barriers};
    }
    RenderStats stats() const noexcept override {
        return stats_;
    }
};

} // namespace
std::unique_ptr<IRenderBackend> create_directx11_backend() {
    return std::make_unique<DirectX11Backend>();
}
} // namespace shinkou::render
#endif
