#pragma once
#include <filesystem>
#ifdef SHINKOU_FSR
#include "amd/api/include/dx12/ffx_api_dx12.h"
#include "amd/upscalers/include/ffx_upscale.h"
#endif
#ifdef SHINKOU_XESS
#include "intel/inc/xess/xess_d3d12.h"
#endif
#ifdef SHINKOU_PLATFORM_WINDOWS
namespace shinkou::render {
// One temporal history per device. A successful SDK initialization, not a PCI
// vendor test, determines if a given quality and output size can run.
class Dx12Upscalers {
    HMODULE module_{};
    AntiAliasing active_{AntiAliasing::Off};
    unsigned width_{}, height_{}, inputW_{}, inputH_{};
    static std::filesystem::path path(const wchar_t *name) {
        wchar_t file[32768];
        auto n = GetModuleFileNameW(nullptr, file, 32768);
        if (!n || n >= 32768)
            return {};
        return std::filesystem::path(file).parent_path() / name;
    }
    template <class T> bool bind(T &api, const char *name) {
        auto proc = GetProcAddress(module_, name);
        static_assert(sizeof(api) == sizeof(proc));
        std::memcpy(&api, &proc, sizeof(proc));
        return api != nullptr;
    }
#ifdef SHINKOU_FSR
    ffxContext fsr_{};
    PfnFfxCreateContext create_{};
    PfnFfxDestroyContext destroy_{};
    PfnFfxQuery query_{};
    PfnFfxDispatch dispatch_{};
    ffxCreateBackendDX12Desc backend_{};
    ffxCreateContextDescUpscaleVersion version_{};
    ffxCreateContextDescUpscale desc_{};
#endif
#ifdef SHINKOU_XESS
    xess_context_handle_t xess_{};
    decltype(&xessD3D12CreateContext) createXe_{};
    decltype(&xessDestroyContext) destroyXe_{};
    decltype(&xessGetInputResolution) resolutionXe_{};
    decltype(&xessD3D12Init) initXe_{};
    decltype(&xessSetVelocityScale) scaleXe_{};
    decltype(&xessD3D12Execute) executeXe_{};
#endif
  public:
    void probe(HardwareFeatures &hw) {
        std::error_code ec;
#ifdef SHINKOU_FSR
        hw.fsrRuntime =
            std::filesystem::is_regular_file(path(L"amd_fidelityfx_upscaler_dx12.dll"), ec);
#endif
#ifdef SHINKOU_XESS
        hw.xessRuntime = std::filesystem::is_regular_file(path(L"libxess.dll"), ec);
#endif
    }
    void release() {
#ifdef SHINKOU_FSR
        if (fsr_)
            destroy_(&fsr_, nullptr);
        fsr_ = nullptr;
#endif
#ifdef SHINKOU_XESS
        if (xess_)
            destroyXe_(xess_);
        xess_ = nullptr;
#endif
        if (module_)
            FreeLibrary(module_);
        module_ = nullptr;
        active_ = AntiAliasing::Off;
    }
    bool prepare(ID3D12Device *device, AntiAliasing provider, UpscaleQuality quality,
                 unsigned width, unsigned height, unsigned &w, unsigned &h, std::string &error) {
        error.clear();
        if (!width || !height || quality > UpscaleQuality::UltraPerformance ||
            (provider != AntiAliasing::FSR && provider != AntiAliasing::XeSS))
            return false;
        HardwareFeatures hw;
        probe(hw);
        const bool fsr = provider == AntiAliasing::FSR;
        if (!(fsr ? hw.fsrRuntime : hw.xessRuntime)) {
            error = "upscale SDK missing at build or runtime";
            return false;
        }
        release();
        auto fail = [&](const char *step, int code = -1) {
            error = std::string(to_string(provider)) + " " + step + " failed (" +
                    std::to_string(code) + ")";
            release();
            return false;
        };
        module_ = LoadLibraryExW(
            path(fsr ? L"amd_fidelityfx_upscaler_dx12.dll" : L"libxess.dll").c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module_)
            return fail("load", GetLastError());
        w = h = 0;
#ifdef SHINKOU_FSR
        if (fsr) {
            if (!bind(create_, "ffxCreateContext") || !bind(destroy_, "ffxDestroyContext") ||
                !bind(dispatch_, "ffxDispatch") || !bind(query_, "ffxQuery"))
                return fail("exports");
            ffxQueryDescUpscaleGetRenderResolutionFromQualityMode q{};
            q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
            q.displayWidth = width;
            q.displayHeight = height;
            q.qualityMode = static_cast<unsigned>(quality);
            q.pOutRenderWidth = &w;
            q.pOutRenderHeight = &h;
            if (auto rc = query_(nullptr, &q.header))
                return fail("resolution", rc);
            backend_ = {{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, nullptr}, device};
            version_ = {{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &backend_.header},
                        FFX_UPSCALER_VERSION};
            desc_ = {};
            desc_.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &version_.header};
            desc_.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
                          FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
            desc_.maxRenderSize = {w, h};
            desc_.maxUpscaleSize = {width, height};
            if (auto rc = create_(&fsr_, &desc_.header, nullptr))
                return fail("context", rc);
        }
#endif
#ifdef SHINKOU_XESS
        if (!fsr) {
            if (!bind(createXe_, "xessD3D12CreateContext") ||
                !bind(destroyXe_, "xessDestroyContext") || !bind(initXe_, "xessD3D12Init") ||
                !bind(resolutionXe_, "xessGetInputResolution") ||
                !bind(scaleXe_, "xessSetVelocityScale") || !bind(executeXe_, "xessD3D12Execute"))
                return fail("exports");
            if (auto rc = createXe_(device, &xess_); rc < 0)
                return fail("context", rc);
            const xess_quality_settings_t modes[] = {
                XESS_QUALITY_SETTING_AA, XESS_QUALITY_SETTING_QUALITY,
                XESS_QUALITY_SETTING_BALANCED, XESS_QUALITY_SETTING_PERFORMANCE,
                XESS_QUALITY_SETTING_ULTRA_PERFORMANCE};
            xess_d3d12_init_params_t p{};
            p.outputResolution = {width, height};
            p.qualitySetting = modes[static_cast<unsigned>(quality)];
            p.initFlags = XESS_INIT_FLAG_JITTERED_MV | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
            xess_2d_t input{};
            if (auto rc = resolutionXe_(xess_, &p.outputResolution, p.qualitySetting, &input);
                rc < 0)
                return fail("resolution", rc);
            w = input.x;
            h = input.y;
            if (auto rc = initXe_(xess_, &p); rc < 0)
                return fail("init", rc);
            if (auto rc = scaleXe_(xess_, float(w), float(h)); rc < 0)
                return fail("velocity", rc);
        }
#endif
        if (!w || !h || w > width || h > height)
            return fail("dimensions");
        active_ = provider;
        width_ = width;
        height_ = height;
        inputW_ = w;
        inputH_ = h;
        return true;
    }
    template <class Lookup>
    bool evaluate(ID3D12GraphicsCommandList *cmd, const UpscaleFrame &f, Lookup resource,
                  std::string &error) {
        if (!cmd || active_ != f.provider || f.outputWidth != width_ || f.outputHeight != height_ ||
            f.width != inputW_ || f.height != inputH_) {
            error = "stale temporal upscale context";
            return false;
        }
#ifdef SHINKOU_FSR
        if (f.provider == AntiAliasing::FSR && fsr_) {
            ffxDispatchDescUpscale d{};
            d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            d.commandList = cmd;
            d.color =
                ffxApiGetResourceDX12(resource(f.color), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
            d.depth =
                ffxApiGetResourceDX12(resource(f.depth), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
            d.motionVectors = ffxApiGetResourceDX12(resource(f.motion),
                                                    FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
            d.output =
                ffxApiGetResourceDX12(resource(f.output), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            d.jitterOffset = {f.jitterX, f.jitterY};
            d.motionVectorScale = {float(f.width), float(f.height)};
            d.renderSize = {f.width, f.height};
            d.upscaleSize = {f.outputWidth, f.outputHeight};
            d.frameTimeDelta = f.deltaSeconds * 1000.f;
            d.preExposure = 1;
            d.reset = f.reset;
            d.cameraNear = f.cameraNear;
            d.cameraFar = f.cameraFar;
            d.cameraFovAngleVertical = f.verticalFov;
            d.viewSpaceToMetersFactor = 1;
            auto rc = dispatch_(&fsr_, &d.header);
            if (!rc)
                return true;
            error = "ffxDispatch " + std::to_string(rc);
        }
#endif
#ifdef SHINKOU_XESS
        if (f.provider == AntiAliasing::XeSS && xess_) {
            xess_d3d12_execute_params_t p{};
            p.pColorTexture = resource(f.color);
            p.pDepthTexture = resource(f.depth);
            p.pVelocityTexture = resource(f.motion);
            p.pOutputTexture = resource(f.output);
            p.jitterOffsetX = f.jitterX;
            p.jitterOffsetY = -f.jitterY;
            p.exposureScale = 1;
            p.resetHistory = f.reset;
            p.inputWidth = f.width;
            p.inputHeight = f.height;
            auto rc = executeXe_(xess_, cmd, &p);
            if (rc >= 0)
                return true;
            error = "xessD3D12Execute " + std::to_string(rc);
        }
#endif
        return false;
    }
};
} // namespace shinkou::render
#endif
