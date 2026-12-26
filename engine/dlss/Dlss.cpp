#include "DlssApi.h"
#ifdef _WIN32
#include <d3d11.h>
#include <d3d12.h>
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif
#include <vulkan/vulkan.h>
#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <cstdio>
#include <new>

namespace shinkou::ngx {
#ifdef SHINKOU_NGX_ADVANCED
void destroy_advanced(void *state);
#endif
namespace {
constexpr auto engine = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
constexpr auto version = "1.0";
constexpr auto cache = L"./";
constexpr NVSDK_NGX_PerfQuality_Value qualities[] = {
    NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_Balanced,
    NVSDK_NGX_PerfQuality_Value_MaxPerf, NVSDK_NGX_PerfQuality_Value_UltraPerformance,
    NVSDK_NGX_PerfQuality_Value_DLAA};

bool ok(NVSDK_NGX_Result value, const char *step) {
    if (NVSDK_NGX_SUCCEED(value))
        return true;
    std::fprintf(stderr, "NGX %s failed (0x%x)\n", step, static_cast<unsigned>(value));
    return false;
}

int extensions(void *instance, void *gpu, const char **names, unsigned capacity) {
    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    info.Identifier.v.ProjectDesc = {NGX_PROJECT_ID, engine, version};
    info.ApplicationDataPath = cache;
    VkExtensionProperties *properties = nullptr;
    unsigned count = 0;
    const auto result =
        instance
            ? NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(
                  static_cast<VkInstance>(instance), static_cast<VkPhysicalDevice>(gpu), &info,
                  &count, &properties)
            : NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&info, &count, &properties);
    if (!ok(result, "Vulkan extension query") || count > capacity || (count && !properties))
        return -1;
    for (unsigned i = 0; i < count; ++i)
        names[i] = properties[i].extensionName;
    return static_cast<int>(count);
}

struct Context {
    Api api;
    void *device;
#ifdef SHINKOU_NGX_ADVANCED
    void *advanced{};
#endif
    NVSDK_NGX_Parameter *params{};
    NVSDK_NGX_Handle *feature{};
    unsigned width{}, height{}, quality{};
    void release() {
        if (!feature)
            return;
#ifdef _WIN32
        if (api == Api::D3D11)
            NVSDK_NGX_D3D11_ReleaseFeature(feature);
        if (api == Api::D3D12)
            NVSDK_NGX_D3D12_ReleaseFeature(feature);
#endif
        if (api == Api::Vulkan)
            NVSDK_NGX_VULKAN_ReleaseFeature(feature);
        feature = nullptr;
    }
};

void destroy(void *context) {
    auto *c = static_cast<Context *>(context);
    if (!c) return;
#ifdef SHINKOU_NGX_ADVANCED
    destroy_advanced(c->advanced);
#endif
    c->release();
#ifdef _WIN32
    if (c->api == Api::D3D11) {
        if (c->params)
            NVSDK_NGX_D3D11_DestroyParameters(c->params);
        NVSDK_NGX_D3D11_Shutdown1(static_cast<ID3D11Device *>(c->device));
    } else if (c->api == Api::D3D12) {
        if (c->params)
            NVSDK_NGX_D3D12_DestroyParameters(c->params);
        NVSDK_NGX_D3D12_Shutdown1(static_cast<ID3D12Device *>(c->device));
    } else
#endif
    {
        if (c->params)
            NVSDK_NGX_VULKAN_DestroyParameters(c->params);
        NVSDK_NGX_VULKAN_Shutdown1(static_cast<VkDevice>(c->device));
    }
    delete c;
}

void *create(Api api, void *device, void *instance, void *gpu, bool *supported) {
    *supported = false;
    auto *c = new (std::nothrow) Context{api, device};
    if (!c)
        return nullptr;
    bool initialized = false;
    bool queried = false;
#ifdef _WIN32
    if (api == Api::D3D11) {
        initialized = ok(NVSDK_NGX_D3D11_Init_with_ProjectID(NGX_PROJECT_ID, engine, version, cache,
                                                             static_cast<ID3D11Device *>(device)),
                         "DX11 init");
        queried =
            initialized && ok(NVSDK_NGX_D3D11_GetCapabilityParameters(&c->params), "DX11 query");
    } else if (api == Api::D3D12) {
        initialized = ok(NVSDK_NGX_D3D12_Init_with_ProjectID(NGX_PROJECT_ID, engine, version, cache,
                                                             static_cast<ID3D12Device *>(device)),
                         "DX12 init");
        queried =
            initialized && ok(NVSDK_NGX_D3D12_GetCapabilityParameters(&c->params), "DX12 query");
    } else
#endif
        if (api == Api::Vulkan) {
        initialized =
            ok(NVSDK_NGX_VULKAN_Init_with_ProjectID(
                   NGX_PROJECT_ID, engine, version, cache, static_cast<VkInstance>(instance),
                   static_cast<VkPhysicalDevice>(gpu), static_cast<VkDevice>(device),
                   vkGetInstanceProcAddr, vkGetDeviceProcAddr),
               "Vulkan init");
        queried =
            initialized && ok(NVSDK_NGX_VULKAN_GetCapabilityParameters(&c->params), "Vulkan query");
    }
    if (!initialized) {
        delete c;
        return nullptr;
    }
    int available = 0;
    *supported = queried && c->params &&
                 ok(c->params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available),
                    "availability") &&
                 available;
    return c;
}

// Host waits for all outstanding GPU work before changing the feature dimensions.
bool resolution(void *context, unsigned quality, unsigned width, unsigned height, unsigned *w,
                unsigned *h) {
    auto &c = *static_cast<Context *>(context);
    if (!quality || quality > 5 || width < 32 || height < 32)
        return false;
    unsigned minW{}, minH{}, maxW{}, maxH{};
    float sharpness{};
    if (!ok(NGX_DLSS_GET_OPTIMAL_SETTINGS(c.params, width, height, qualities[quality - 1], w, h,
                                          &maxW, &maxH, &minW, &minH, &sharpness),
            "optimal settings") ||
        !*w || !*h || *w > width || *h > height)
        return false;
    if (width != c.width || height != c.height || quality != c.quality)
        c.release();
    c.width = width;
    c.height = height;
    c.quality = quality;
    return true;
}

template <class Params, class Resource>
void prepare(Params &p, const Frame &f, Resource *color, Resource *depth, Resource *motion,
             Resource *output) {
    p.Feature.pInColor = color;
    p.Feature.pInOutput = output;
    p.pInDepth = depth;
    p.pInMotionVectors = motion;
    p.InRenderSubrectDimensions = {f.width, f.height};
    p.InJitterOffsetX = f.jitterX;
    p.InJitterOffsetY = f.jitterY;
    p.InMVScaleX = static_cast<float>(f.width);
    p.InMVScaleY = static_cast<float>(f.height);
    p.InReset = f.reset;
    p.InPreExposure = 1;
    p.InExposureScale = 1;
    p.InFrameTimeDeltaInMsec = f.milliseconds;
}

bool evaluate(void *context, const Frame *frame) {
    auto &c = *static_cast<Context *>(context);
    const auto &f = *frame;
    if (!c.quality || c.quality != f.quality || c.width != f.outputWidth ||
        c.height != f.outputHeight)
        return false;
    NVSDK_NGX_DLSS_Create_Params desc{};
    desc.Feature.InWidth = f.width;
    desc.Feature.InHeight = f.height;
    desc.Feature.InTargetWidth = f.outputWidth;
    desc.Feature.InTargetHeight = f.outputHeight;
    desc.Feature.InPerfQualityValue = qualities[f.quality - 1];
    desc.InFeatureCreateFlags =
        NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
        NVSDK_NGX_DLSS_Feature_Flags_MVJittered | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
#ifdef _WIN32
    if (c.api == Api::D3D11) {
        auto cmd = static_cast<ID3D11DeviceContext *>(f.commands);
        if (!c.feature &&
            !ok(NGX_D3D11_CREATE_DLSS_EXT(cmd, &c.feature, c.params, &desc), "DX11 create"))
            return false;
        NVSDK_NGX_D3D11_DLSS_Eval_Params p{};
        prepare(p, f, static_cast<ID3D11Resource *>(f.color.resource),
                static_cast<ID3D11Resource *>(f.depth.resource),
                static_cast<ID3D11Resource *>(f.motion.resource),
                static_cast<ID3D11Resource *>(f.output.resource));
        return ok(NGX_D3D11_EVALUATE_DLSS_EXT(cmd, c.feature, c.params, &p), "DX11 evaluate");
    }
    if (c.api == Api::D3D12) {
        auto cmd = static_cast<ID3D12GraphicsCommandList *>(f.commands);
        if (!c.feature &&
            !ok(NGX_D3D12_CREATE_DLSS_EXT(cmd, 1, 1, &c.feature, c.params, &desc), "DX12 create"))
            return false;
        NVSDK_NGX_D3D12_DLSS_Eval_Params p{};
        prepare(p, f, static_cast<ID3D12Resource *>(f.color.resource),
                static_cast<ID3D12Resource *>(f.depth.resource),
                static_cast<ID3D12Resource *>(f.motion.resource),
                static_cast<ID3D12Resource *>(f.output.resource));
        return ok(NGX_D3D12_EVALUATE_DLSS_EXT(cmd, c.feature, c.params, &p), "DX12 evaluate");
    }
#endif
    auto cmd = static_cast<VkCommandBuffer>(f.commands);
    if (!c.feature && !ok(NGX_VULKAN_CREATE_DLSS_EXT1(static_cast<VkDevice>(c.device), cmd, 1, 1,
                                                      &c.feature, c.params, &desc),
                          "Vulkan create"))
        return false;
    const auto wrap = [&](Image image, bool depth, bool output) {
        VkImageSubresourceRange range{};
        range.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        range.levelCount = range.layerCount = 1;
        return NVSDK_NGX_Create_ImageView_Resource_VK(
            static_cast<VkImageView>(image.view), static_cast<VkImage>(image.resource), range,
            static_cast<VkFormat>(image.format), output ? f.outputWidth : f.width,
            output ? f.outputHeight : f.height, output);
    };
    auto color = wrap(f.color, false, false), depth = wrap(f.depth, true, false);
    auto motion = wrap(f.motion, false, false), output = wrap(f.output, false, true);
    NVSDK_NGX_VK_DLSS_Eval_Params p{};
    prepare(p, f, &color, &depth, &motion, &output);
    return ok(NGX_VULKAN_EVALUATE_DLSS_EXT(cmd, c.feature, c.params, &p), "Vulkan evaluate");
}
} // namespace

#ifdef SHINKOU_NGX_ADVANCED
void **advanced_slot(void *context, ID3D12Device **device) {
    auto *c = static_cast<Context *>(context);
    if (!c || c->api != Api::D3D12 || !c->device || !c->params)
        return nullptr;
    *device = static_cast<ID3D12Device *>(c->device);
    return &c->advanced;
}
#endif

extern "C" EXPORT const Interface *shinkou_dlss_v1() {
    static const Interface api{extensions, create, destroy, resolution, evaluate};
    return &api;
}
} // namespace shinkou::ngx
