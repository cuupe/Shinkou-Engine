#include "shinkou/render/BuiltinShaders.h"
#include "BuiltinShaderSources.h"
#include <fstream>
namespace shinkou::render {
std::string_view pbr_shader_library() noexcept {
    return detail::pbrSource;
}
namespace {
ShaderDesc pbr_shader(BackendApi api, ShaderStage stage, const char *variant) {
    ShaderDesc shader;
    shader.stage = stage;
    shader.name = std::string("builtin_") + variant;
    shader.profile = stage == ShaderStage::Vertex ? "vs_5_0" : "ps_5_0";
    if (api == BackendApi::Vulkan) {
        std::ifstream stream(std::string(SHINKOU_BUILTIN_SHADER_OUTPUT_DIR) + "/" + variant +
                                 ".spv",
                             std::ios::binary);
        shader.bytecode.assign(std::istreambuf_iterator<char>(stream), {});
        shader.sourceKind = ShaderSourceKind::SpirV;
    } else
        shader.source = std::string("#define SHINKOU_") + variant + " 1\n" +
                        std::string(detail::pbrSource) + std::string(detail::forwardSource);
    return shader;
}
} // namespace
ShaderDesc builtin_pbr_shader(BackendApi api, ShaderStage stage) {
    return pbr_shader(api, stage, stage == ShaderStage::Vertex ? "PBR_VERTEX" : "PBR_FRAGMENT");
}
ShaderDesc builtin_linear_pbr_fragment(BackendApi api, bool coverage) {
    return pbr_shader(api, ShaderStage::Fragment,
                      coverage ? "PBR_LINEAR_COVERAGE" : "PBR_LINEAR_FRAGMENT");
}
ShaderDesc builtin_layered_pbr(BackendApi api, bool coverage) {
    return pbr_shader(api, ShaderStage::Fragment, coverage ? "PBR_LAYERED_COVERAGE" : "PBR_LAYERED");
}
ShaderDesc builtin_layered_aux_pbr(BackendApi api, bool coverage) {
    // Source reflection also reads disabled branches. Only AUX programs declare t15.
    auto shader = pbr_shader(api, ShaderStage::Fragment,
        coverage ? "PBR_LAYERED_AUX_COVERAGE" : "PBR_LAYERED_AUX");
    if (api != BackendApi::Vulkan)
        shader.source.insert(0, "Texture2D LayerMap : register(t15);\n");
    return shader;
}
ShaderDesc builtin_surface_pbr(BackendApi api, bool layered, bool auxiliary) {
    auto shader = pbr_shader(api, ShaderStage::Fragment, auxiliary ? "PBR_LAYERED_AUX_SURFACE"
                                   : layered ? "PBR_LAYERED_SURFACE" : "PBR_SURFACE");
    if (auxiliary && api != BackendApi::Vulkan)
        shader.source.insert(0, "Texture2D LayerMap : register(t15);\n");
    return shader;
}
ShaderDesc builtin_instanced_pbr_vertex(BackendApi api) {
    auto shader = pbr_shader(api, ShaderStage::Vertex, "PBR_INSTANCED_VERTEX");
    // Source reflection reads all register declarations, including disabled
    // branches. Only expose this SRV to the variant that consumes it.
    if (api != BackendApi::Vulkan)
        shader.source.insert(0, "StructuredBuffer<float4x4> pbrInstances : register(t15);\n");
    return shader;
}
ShaderDesc builtin_translation_vertex(BackendApi api) {
    auto shader = pbr_shader(api, ShaderStage::Vertex, "PBR_TRANSLATION_VERTEX");
    if (api != BackendApi::Vulkan)
        shader.source.insert(0, "StructuredBuffer<float4> pbrInstances : register(t15);\n");
    return shader;
}
ShaderDesc builtin_opaque_layered_pbr(BackendApi api, bool coverage) {
    return pbr_shader(api, ShaderStage::Fragment, coverage ? "PBR_LAYERED_COVERAGE" : "PBR_LAYERED_OPAQUE");
}
ShaderDesc builtin_fog_shader(BackendApi api) {
    return pbr_shader(api, ShaderStage::Fragment, "PBR_FOG");
}
ShaderDesc builtin_coverage_shader(BackendApi api) {
    return pbr_shader(api, ShaderStage::Fragment, "PBR_COVERAGE");
}
ShaderDesc builtin_shadow_fragment_shader(BackendApi api, bool alphaTest) {
    return pbr_shader(api, ShaderStage::Fragment,
                      alphaTest ? "PBR_MASK_FRAGMENT" : "SHADOW_FRAGMENT");
}
} // namespace shinkou::render
