#include "shinkou/render/GraphicsSettings.h"
#include "shinkou/data/Json.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <type_traits>

namespace shinkou::render {
bool parse_graphics_settings(std::string_view json, GraphicsSettings &settings,
                             std::string &error) {
    data::JsonLimits limits;
    limits.maxInputBytes = 65536;
    auto parsed = data::parse_json(json, limits);
    if (!parsed) {
        error = parsed.error().describe();
        return false;
    }
    using Value = data::Value;
    auto &root = parsed.value();
    if (root.kind() != Value::Kind::Object) {
        error = "expected a graphics settings object";
        return false;
    }
    auto &fields = root.object_items();
    error.clear();
    auto number = [&](const char *key, auto &output, double low, double high) {
        auto field = fields.find(key);
        if (field == fields.end() || !error.empty())
            return;
        const auto value = field->second.number_or(low - 1);
        using T = std::decay_t<decltype(output)>;
        if (!(value >= low && value <= high) ||
            (std::is_integral_v<T> && value != std::floor(value)))
            error = std::string("invalid graphics value for ") + key;
        else
            output = static_cast<T>(value);
        fields.erase(field);
    };
    auto boolean = [&](const char *key, bool &output) {
        auto field = fields.find(key);
        if (field == fields.end() || !error.empty())
            return;
        if (field->second.kind() != Value::Kind::Boolean)
            error = std::string("expected boolean for ") + key;
        else
            output = field->second.bool_or();
        fields.erase(field);
    };
    auto choice = [&](const char *key, auto &output,
                      std::initializer_list<std::string_view> choices) {
        auto field = fields.find(key);
        if (field == fields.end() || !error.empty())
            return;
        const auto &name = field->second.string_or();
        const auto it = std::find(choices.begin(), choices.end(), name);
        if (it == choices.end())
            error = std::string("invalid graphics mode for ") + key;
        else
            output = static_cast<std::decay_t<decltype(output)>>(it - choices.begin());
        fields.erase(field);
    };
    GraphicsSettings next;
    auto preset = QualityPreset::High;
    choice("quality", preset, {"low", "medium", "high", "ultra"});
    auto &p = next.pipeline;
    p = quality_preset(preset);
    p.sky.enabled = true;
    p.exposureParameters.metering = ExposureMetering::Histogram;
    number("width", p.width, 1, 16384);
    number("height", p.height, 1, 16384);
    number("frameLimit", next.frameLimit, 0, 1000);
    boolean("vsync", next.vsync);
    boolean("hdr", next.hdr);
    choice("dlss", p.dlss,
           {"off", "quality", "balanced", "performance", "ultraPerformance", "dlaa"});
    auto &aa = p.antiAliasing;
    choice("antiAliasing", aa.mode,
           {"default", "off", "fxaa", "smaa", "msaa", "ssaa", "taa", "dlaa", "dlss", "taau", "fsr",
            "xess"});
    choice("upscaleQuality", aa.quality,
           {"nativeAA", "quality", "balanced", "performance", "ultraPerformance"});
    number("msaaSamples", aa.samples, 1, 8);
    boolean("halfResolutionFog", p.halfResolutionFog);
    number("ssaaScale", aa.supersampleScale, 1.01, 2);
    number("fxaaThreshold", aa.fxaaThreshold, 0.001, 1);
    number("fxaaMinThreshold", aa.fxaaMinThreshold, 0, 1);
    number("smaaThreshold", aa.smaaThreshold, 0.001, 1);
    boolean("allowAAFallback", aa.allowFallback);
    boolean("enableRayTracing", next.enableRayTracing);
    auto &rt = p.rayLighting;
    const bool bothRayKeys = fields.count("realtimeDxr") && fields.count("realtimeHardware");
    boolean("realtimeDxr", rt.realtimeDxr);
    boolean("realtimeHardware", rt.realtimeHardware);
    if (bothRayKeys &&
        rt.realtimeDxr != rt.realtimeHardware && error.empty())
        error = "conflicting realtimeDxr and realtimeHardware settings";
    number("rayLocalSpecularStrength", rt.localSpecularStrength, 0, 16);
    boolean("rayReflections", rt.reflections);
    boolean("rayGI", rt.globalIllumination);
    boolean("rayDenoise", rt.denoise);
    number("rayMaxDimension", rt.maxDimension, 1, rt.uses_realtime() ? 2560 : 1024);
    number("raySamples", rt.samples, 1, 16);
    number("rayDistance", rt.maxDistance, 0.001, 1e6);
    number("rayBias", rt.bias, 1e-7, 100);
    number("rayReflectionStrength", rt.reflectionStrength, 0, 16);
    number("rayIndirectStrength", rt.indirectStrength, 0, 16);
    choice("rayPolicy", rt.policy, {"hardware", "preferHardware", "cpu"});
    if (error.empty() && !RayLighting::validate(rt, error))
        return false;
    if (rt.enabled() && rt.policy == RayPolicy::RequireHardware && !next.enableRayTracing &&
        error.empty())
        error = "hardware ray lighting requires enableRayTracing";
    choice("gpuVendor", next.adapter.vendor, {"any", "nvidia", "amd", "intel"});
    number("gpuDeviceId", next.adapter.deviceId, 0, 65535);
    // LUIDs are decimal strings to preserve all 64 bits in JSON tools.
    if (auto field = fields.find("gpuLuid"); error.empty() && field != fields.end()) {
        const auto text = field->second.string_or();
        const auto end = text.data() + text.size();
        const auto parsedId = std::from_chars(text.data(), end, next.adapter.luid);
        if (parsedId.ec != std::errc{} || parsedId.ptr != end || !next.adapter.luid)
            error = "gpuLuid must be a nonzero unsigned decimal string";
        fields.erase(field);
    }
    if (error.empty() && aa.samples != 2 && aa.samples != 4 && aa.samples != 8 &&
        !(aa.samples == 1 && aa.mode != AntiAliasing::MSAA))
        error = "msaaSamples must be 2, 4 or 8 for MSAA, or 1 for single-sample rendering";
    if (error.empty() && aa.mode != AntiAliasing::Default && p.dlss != DlssMode::Off &&
        !(aa.mode == AntiAliasing::DLAA && p.dlss == DlssMode::DLAA) &&
        !(aa.mode == AntiAliasing::DLSS && p.dlss != DlssMode::DLAA))
        error = "conflicting antiAliasing and dlss settings";
    number("renderScale", p.renderScale, 0.25, 2);
    boolean("dynamicResolution", p.dynamicResolution.enabled);
    number("minRenderScale", p.dynamicResolution.minScale, 0.25, 1);
    number("targetGpuMs", p.dynamicResolution.targetGpuMs, 1, 100);
    if (error.empty() && !p.valid_dynamic_resolution())
        error = "dynamic resolution requires minRenderScale <= renderScale <= 1 and "
                "off, FXAA, SMAA, TAA or TAAU";
    if (error.empty() && aa.mode == AntiAliasing::TAAU && p.renderScale > 1)
        error = "TAAU needs renderScale <= 1";
    number("anisotropy", p.anisotropy, 1, 16);
    boolean("depthPrepass", p.depthPrepass);
    boolean("shadows", p.shadows.enabled);
    boolean("reuseStaticAtlas", p.shadows.reuseStaticAtlas);
    boolean("retainOfflineMaterials", p.retainOfflineMaterials);
    number("shadowAtlas", p.shadows.atlasSize, 128, 16384);
    number("shadowCascades", p.shadows.cascadeCount, 1, 8);
    number("shadowTiles", p.shadows.maxTiles, 1, MaxShadowTiles);
    number("shadowDistance", p.shadows.maxDistance, 1, 100000);
    boolean("sky", p.sky.enabled);
    number("skyIntensity", p.sky.intensity, 0, 100);
    const bool explicitSsao = fields.find("ssao") != fields.end();
    boolean("ssao", p.ssao);
    // Preserve explicit conflicts for validation, but don't let preset defaults
    // prevent a single setting from being switched on or off.
    if (fields.find("ssr") == fields.end() && !p.ssao)
        p.ssr = false;
    boolean("ssr", p.ssr);
    boolean("hierarchicalReflections", p.hierarchicalReflections);
    boolean("tileMotionBlur", p.tileMotionBlur);
    boolean("layeredDof", p.film.layeredDof);
    if (!explicitSsao && p.ssr)
        p.ssao = true;
    boolean("bloom", p.bloom);
    boolean("taa", p.taa);
    boolean("motionBlur", p.motionBlur);
    number("dofFocusDistance", p.film.focusDistance, .001, 1000000);
    number("dofHalfRange", p.film.focusHalfRange, 0, 1000000);
    number("dofRadius", p.film.maxBlurPixels, 0, 64);
    number("dofAperture", p.film.aperture, 0, 64);
    number("dofSamples", p.film.samples, 1, 64);
    number("vignette", p.film.vignette, 0, 1);
    number("chromaticAberration", p.film.chromaticAberrationPixels, 0, 32);
    bool autoExposure = true;
    boolean("autoExposure", autoExposure);
    choice("metering", p.exposureParameters.metering, {"average", "histogram"});
    number("exposureEV", p.exposureParameters.compensation, -16, 16);
    if (!autoExposure) {
        p.exposure = false;
        PostProcessStageDesc tone;
        tone.kind = PostProcessStageKind::ToneMap;
        tone.exposure = std::exp2(p.exposureParameters.compensation);
        p.imageParameters.push_back(tone);
    }
    choice("toneMapper", p.display.toneMapper, {"aces", "reinhard", "linear", "pbrNeutral"});
    number("paperWhiteNits", p.display.paperWhiteNits, 80, 500);
    number("peakNits", p.display.peakNits, 80, 10000);
    number("sharpness", p.display.sharpness, 0, 1);
    number("contrast", p.display.contrast, 0, 2);
    number("saturation", p.display.saturation, 0, 2);
    if (error.empty() && !fields.empty())
        error = "unknown graphics setting " + fields.begin()->first;
    if (error.empty() && p.display.peakNits < p.display.paperWhiteNits)
        error = "peakNits must be at least paperWhiteNits";
    if (error.empty() && p.ssr && !p.ssao)
        error = "SSR requires SSAO in the standard pipeline";
    if (!error.empty())
        return false;
    settings = std::move(next);
    return true;
}
} // namespace shinkou::render
