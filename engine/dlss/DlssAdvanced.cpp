#include "DlssApiV2.h"
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <nvsdk_ngx_helpers_dlssd.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <cmath>
#include <cstring>
#include <new>

namespace shinkou::ngx {
using Microsoft::WRL::ComPtr;
extern "C" __declspec(dllexport) const Interface *shinkou_dlss_v1();
void **advanced_slot(void *, ID3D12Device **);

namespace {
constexpr NVSDK_NGX_PerfQuality_Value qualityModes[] = {
    NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_Balanced,
    NVSDK_NGX_PerfQuality_Value_MaxPerf, NVSDK_NGX_PerfQuality_Value_UltraPerformance,
    NVSDK_NGX_PerfQuality_Value_DLAA};

struct Flight {
    ComPtr<ID3D12Fence> fence;
    std::uint64_t value{};
    ComPtr<ID3D12Resource> images[10];
    float view[16]{}, projection[16]{};
    NVSDK_NGX_DLSSG_Opt_Eval_Params camera{};
};

struct Key {
    unsigned width{}, height{}, outputWidth{}, outputHeight{}, quality{}, flags{};
    DXGI_FORMAT format{};
    bool operator==(const Key &r) const {
        return width == r.width && height == r.height && outputWidth == r.outputWidth &&
               outputHeight == r.outputHeight && quality == r.quality && flags == r.flags &&
               format == r.format;
    }
};

struct Stage {
    NVSDK_NGX_Parameter *params{};
    NVSDK_NGX_Handle *handle{};
    Key key{};
    Flight slots[4];
    Flight *pending{};
    bool invalid{};

    bool collect(bool wait = false) {
        bool idle = !pending;
        for (auto &f : slots) {
            if (!f.fence)
                continue;
            if (wait && f.fence->GetCompletedValue() < f.value) {
                // A null event blocks until completion. Device removal returns UINT64_MAX.
                if (FAILED(f.fence->SetEventOnCompletion(f.value, nullptr)))
                    while (f.fence->GetCompletedValue() < f.value)
                        Sleep(1);
            }
            if (f.fence->GetCompletedValue() >= f.value)
                f = {};
            else
                idle = false;
        }
        return idle;
    }

    void reset() {
        if (handle)
            NVSDK_NGX_D3D12_ReleaseFeature(handle);
        if (params)
            NVSDK_NGX_D3D12_DestroyParameters(params);
        handle = nullptr;
        params = nullptr;
        invalid = false;
    }
    ~Stage() {
        // The host must discard any unsubmitted pending list before destruction.
        collect(true);
        reset();
    }
};

struct Advanced {
    ComPtr<ID3D12Device> device;
    NVSDK_NGX_Parameter *caps{};
    unsigned mask{};
    Stage generation, reconstruction;
    explicit Advanced(ID3D12Device *d) : device(d) {
        if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)) || !caps)
            return;
        int available = 0;
        if (NVSDK_NGX_SUCCEED(
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available)) &&
            available)
            mask |= unsigned(Feature::Generation);
        available = 0;
        if (NVSDK_NGX_SUCCEED(
                caps->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &available)) &&
            available)
            mask |= unsigned(Feature::Reconstruction);
    }
    Stage *stage(Feature feature) {
        if (feature == Feature::Generation)
            return &generation;
        if (feature == Feature::Reconstruction)
            return &reconstruction;
        return nullptr;
    }
    ~Advanced() {
        if (caps)
            NVSDK_NGX_D3D12_DestroyParameters(caps);
    }
};

Advanced *get(void *context) {
    ID3D12Device *device = nullptr;
    auto slot = advanced_slot(context, &device);
    if (!slot)
        return nullptr;
    if (!*slot)
        *slot = new (std::nothrow) Advanced(device);
    return static_cast<Advanced *>(*slot);
}

std::uint32_t capabilities(void *context) {
    auto a = get(context);
    return a ? a->mask : 0;
}

bool resolution(void *context, unsigned quality, unsigned width, unsigned height, unsigned *w,
                unsigned *h) {
    auto a = get(context);
    if (!a || !(a->mask & unsigned(Feature::Reconstruction)) || !quality || quality > 5 || !w ||
        !h || width < 32 || height < 32)
        return false;
    unsigned minW{}, minH{}, maxW{}, maxH{}, x{}, y{};
    float sharpness{};
    if (NVSDK_NGX_FAILED(NGX_DLSSD_GET_OPTIMAL_SETTINGS(a->caps, width, height,
                                                        qualityModes[quality - 1], &x, &y, &maxW,
                                                        &maxH, &minW, &minH, &sharpness)) ||
        !x || !y || x > width || y > height)
        return false;
    *w = x;
    *h = y;
    return true;
}

bool same_device(ID3D12DeviceChild *child, ID3D12Device *device) {
    ComPtr<ID3D12Device> from;
    return child && SUCCEEDED(child->GetDevice(IID_PPV_ARGS(&from))) && from.Get() == device;
}

template <size_t N> bool finite(const float (&v)[N]) {
    for (float x : v)
        if (!std::isfinite(x))
            return false;
    return true;
}

bool matrix(const float (&v)[16]) {
    if (!finite(v))
        return false;
    for (unsigned i = 0; i < 16; i += 4)
        if (v[i] == 0 && v[i + 1] == 0 && v[i + 2] == 0 && v[i + 3] == 0)
            return false;
    return true;
}

ID3D12Resource *image(void *p) {
    return static_cast<ID3D12Resource *>(p);
}
ID3D12GraphicsCommandList *commands(const D3D12Inputs &i) {
    return static_cast<ID3D12GraphicsCommandList *>(i.commands);
}

Result prepare(Advanced &a, Stage &stage, const D3D12Inputs &i, bool generation,
               void *const (&images)[10], unsigned quality, Flight *&out) {
    if (stage.pending)
        return Result::Busy;
    if (!i.width || !i.height || !i.outputWidth || !i.outputHeight || !i.color || !i.depth ||
        !i.motion || !i.output || !finite(i.motionScale) || !finite(i.jitter) ||
        !i.motionScale[0] || !i.motionScale[1] || !same_device(commands(i), a.device.Get()) ||
        commands(i)->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return Result::BadInput;
    for (unsigned n = 0; n < 10; ++n) {
        if (!images[n])
            continue;
        auto resource = image(images[n]);
        if (!same_device(resource, a.device.Get()) || (n != 3 && resource == image(i.output)))
            return Result::BadInput;
        const bool full = n == 3 || (generation && (n == 0 || n >= 4));
        const auto d = resource->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 ||
            d.SampleDesc.Count != 1 || d.Width != (full ? i.outputWidth : i.width) ||
            d.Height != (full ? i.outputHeight : i.height) ||
            (n == 3 ? !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                    : (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0))
            return Result::BadInput;
    }
    const auto format = image(i.color)->GetDesc().Format;
    if (generation && image(i.output)->GetDesc().Format != format)
        return Result::BadInput;
    auto flags = i.flags & (Hdr | JitteredMotion | InvertedDepth);
    if (!generation && !images[7])
        flags |= (1u << 16); // packed roughness
    Key key{i.width, i.height, i.outputWidth, i.outputHeight, quality, flags, format};
    const bool idle = stage.collect();
    if (stage.invalid || !(stage.key == key)) {
        if (!idle)
            return Result::Busy;
        stage.reset();
        stage.key = key;
    }
    for (auto &f : stage.slots) {
        if (f.fence)
            continue;
        if (!stage.params &&
            (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_AllocateParameters(&stage.params)) || !stage.params))
            return Result::DriverError;
        for (unsigned n = 0; n < 10; ++n)
            f.images[n] = image(images[n]);
        out = &f;
        return Result::Recorded;
    }
    return Result::Busy;
}

// A failed SDK call may have appended work. The caller must discard this list.
Result finish(Stage &stage, Flight &slot, NVSDK_NGX_Result result) {
    if (NVSDK_NGX_FAILED(result) || !stage.handle) {
        stage.invalid = true;
        slot = {};
        return Result::DriverError;
    }
    stage.pending = &slot;
    return Result::Recorded;
}

bool complete(void *context, Feature feature, void *fence, std::uint64_t value) {
    auto a = get(context);
    auto s = a ? a->stage(feature) : nullptr;
    if (!s || !s->pending)
        return false;
    if (fence) {
        auto native = static_cast<ID3D12Fence *>(fence);
        if (!value || value == UINT64_MAX || !same_device(native, a->device.Get()))
            return false;
        s->pending->fence = native;
        s->pending->value = value;
    } else {
        if (value)
            return false;
        *s->pending = {};
        s->invalid = true; // a discarded create/evaluate invalidates the feature's history
    }
    s->pending = nullptr;
    return true;
}

bool release(void *context, Feature feature) {
    auto a = get(context);
    auto s = a ? a->stage(feature) : nullptr;
    if (!s || !s->collect())
        return false;
    s->reset();
    return true;
}

Result generate(void *context, const GenerationFrame *frame) {
    auto a = get(context);
    if (!a || !(a->mask & unsigned(Feature::Generation)))
        return Result::Unsupported;
    if (!frame)
        return Result::BadInput;
    const auto &f = *frame;
    const auto &i = f.inputs;
    if (!matrix(f.viewToClip) || !matrix(f.clipToView) || !matrix(f.clipToPreviousClip) ||
        !matrix(f.previousClipToClip) || !finite(f.position) || !finite(f.right) || !finite(f.up) ||
        !finite(f.forward) || !(f.nearPlane > 0 && f.farPlane > f.nearPlane) ||
        !(f.verticalFov > 0 && f.verticalFov < 3.141593f && f.aspect > 0) ||
        !std::isfinite(f.farPlane) || !std::isfinite(f.aspect))
        return Result::BadInput;
    auto &stage = a->generation;
    void *images[10]{i.color, i.depth, i.motion, i.output, f.hudless, f.ui};
    Flight *slot = nullptr;
    auto ready = prepare(*a, stage, i, true, images, 0, slot);
    if (ready != Result::Recorded)
        return ready;
    const bool first = !stage.handle;
    if (first) {
        NVSDK_NGX_DLSSG_Create_Params config{};
        config.Width = i.outputWidth;
        config.Height = i.outputHeight;
        config.NativeBackbufferFormat = unsigned(stage.key.format);
        config.RenderWidth = i.width;
        config.RenderHeight = i.height;
        auto result =
            NGX_D3D12_CREATE_DLSSG(commands(i), 1, 1, &stage.handle, stage.params, &config);
        if (NVSDK_NGX_FAILED(result) || !stage.handle)
            return finish(stage, *slot, result);
    }
    NVSDK_NGX_D3D12_DLSSG_Eval_Params p{};
    p.pBackbuffer = image(i.color);
    p.pDepth = image(i.depth);
    p.pMVecs = image(i.motion);
    p.pOutputInterpFrame = image(i.output);
    p.pHudless = image(f.hudless);
    p.pUI = image(f.ui);
    auto &c = slot->camera;
    std::memcpy(c.cameraViewToClip, f.viewToClip, sizeof(f.viewToClip));
    std::memcpy(c.clipToCameraView, f.clipToView, sizeof(f.clipToView));
    std::memcpy(c.clipToPrevClip, f.clipToPreviousClip, sizeof(f.clipToPreviousClip));
    std::memcpy(c.prevClipToClip, f.previousClipToClip, sizeof(f.previousClipToClip));
    for (unsigned n = 0; n < 4; ++n)
        c.clipToLensClip[n][n] = 1;
    std::memcpy(c.jitterOffset, i.jitter, sizeof(i.jitter));
    std::memcpy(c.mvecScale, i.motionScale, sizeof(i.motionScale));
    std::memcpy(c.cameraPos, f.position, sizeof(f.position));
    std::memcpy(c.cameraRight, f.right, sizeof(f.right));
    std::memcpy(c.cameraUp, f.up, sizeof(f.up));
    std::memcpy(c.cameraFwd, f.forward, sizeof(f.forward));
    c.cameraNear = f.nearPlane;
    c.cameraFar = f.farPlane;
    c.cameraFOV = f.verticalFov;
    c.cameraAspectRatio = f.aspect;
    c.colorBuffersHDR = (i.flags & Hdr) != 0;
    c.depthInverted = (i.flags & InvertedDepth) != 0;
    c.cameraMotionIncluded = (i.flags & CameraMotion) != 0;
    c.reset = first || (i.flags & ResetHistory) != 0;
    c.orthoProjection = (i.flags & Orthographic) != 0;
    c.motionVectorsDilated = (i.flags & DilatedMotion) != 0;
    c.motionVectorsInvalidValue = f.invalidMotion;
    c.mvecsSubrectSize = c.depthSubrectSize = {i.width, i.height};
    c.backbufferSubrectSize = {i.outputWidth, i.outputHeight};
    if (f.hudless)
        c.hudLessSubrectSize = c.backbufferSubrectSize;
    if (f.ui)
        c.uiSubrectSize = c.backbufferSubrectSize;
    return finish(stage, *slot,
                  NGX_D3D12_EVALUATE_DLSSG(commands(i), stage.handle, stage.params, &p, &c));
}

Result reconstruct(void *context, const ReconstructionFrame *frame) {
    auto a = get(context);
    if (!a || !(a->mask & unsigned(Feature::Reconstruction)))
        return Result::Unsupported;
    if (!frame)
        return Result::BadInput;
    const auto &f = *frame;
    const auto &i = f.inputs;
    if (!f.quality || f.quality > 5 || !f.diffuseAlbedo || !f.specularAlbedo || !f.normals ||
        !matrix(f.worldToView) || !matrix(f.viewToClip) ||
        !(f.milliseconds >= 0 && f.preExposure > 0 && f.exposureScale > 0) ||
        !std::isfinite(f.milliseconds) || !std::isfinite(f.preExposure) ||
        !std::isfinite(f.exposureScale))
        return Result::BadInput;
    auto &stage = a->reconstruction;
    void *images[10]{i.color,
                     i.depth,
                     i.motion,
                     i.output,
                     f.diffuseAlbedo,
                     f.specularAlbedo,
                     f.normals,
                     f.roughness,
                     f.specularHitDistance,
                     f.diffuseHitDistance};
    Flight *slot = nullptr;
    auto ready = prepare(*a, stage, i, false, images, f.quality, slot);
    if (ready != Result::Recorded)
        return ready;
    const bool first = !stage.handle;
    if (first) {
        NVSDK_NGX_DLSSD_Create_Params config{};
        config.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
        config.InRoughnessMode = f.roughness ? NVSDK_NGX_DLSS_Roughness_Mode_Unpacked
                                             : NVSDK_NGX_DLSS_Roughness_Mode_Packed;
        config.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_HW;
        config.InWidth = i.width;
        config.InHeight = i.height;
        config.InTargetWidth = i.outputWidth;
        config.InTargetHeight = i.outputHeight;
        config.InPerfQualityValue = qualityModes[f.quality - 1];
        config.InFeatureCreateFlags =
            NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        if (i.flags & Hdr)
            config.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
        if (i.flags & InvertedDepth)
            config.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        if (i.flags & JitteredMotion)
            config.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
        auto result =
            NGX_D3D12_CREATE_DLSSD_EXT(commands(i), 1, 1, &stage.handle, stage.params, &config);
        if (NVSDK_NGX_FAILED(result) || !stage.handle)
            return finish(stage, *slot, result);
    }
    NVSDK_NGX_D3D12_DLSSD_Eval_Params p{};
    p.pInColor = image(i.color);
    p.pInOutput = image(i.output);
    p.pInDepth = image(i.depth);
    p.pInMotionVectors = image(i.motion);
    p.pInDiffuseAlbedo = image(f.diffuseAlbedo);
    p.pInSpecularAlbedo = image(f.specularAlbedo);
    p.pInNormals = image(f.normals);
    p.pInRoughness = image(f.roughness);
    p.pInDiffuseHitDistance = image(f.diffuseHitDistance);
    p.pInSpecularHitDistance = image(f.specularHitDistance);
    p.InJitterOffsetX = i.jitter[0];
    p.InJitterOffsetY = i.jitter[1];
    p.InMVScaleX = i.motionScale[0];
    p.InMVScaleY = i.motionScale[1];
    p.InReset = first || (i.flags & ResetHistory) != 0;
    p.InRenderSubrectDimensions = {i.width, i.height};
    p.InFrameTimeDeltaInMsec = f.milliseconds;
    p.InPreExposure = f.preExposure;
    p.InExposureScale = f.exposureScale;
    std::memcpy(slot->view, f.worldToView, sizeof(slot->view));
    std::memcpy(slot->projection, f.viewToClip, sizeof(slot->projection));
    p.pInWorldToViewMatrix = slot->view;
    p.pInViewToClipMatrix = slot->projection;
    return finish(stage, *slot,
                  NGX_D3D12_EVALUATE_DLSSD_EXT(commands(i), stage.handle, stage.params, &p));
}
} // namespace

void destroy_advanced(void *state) {
    delete static_cast<Advanced *>(state);
}

extern "C" __declspec(dllexport) const InterfaceV2 *shinkou_dlss_v2() {
    static const InterfaceV2 api{
        2,        sizeof(InterfaceV2), shinkou_dlss_v1(), capabilities, resolution,
        generate, reconstruct,         complete,          release};
    return &api;
}
} // namespace shinkou::ngx
