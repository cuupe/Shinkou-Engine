#pragma once
#include "shinkou/render/ShaderCompiler.h"
#include <string_view>
namespace shinkou::render {
std::string_view pbr_shader_library() noexcept;
ShaderDesc builtin_fullscreen_vertex_shader(BackendApi api);
ShaderDesc builtin_pbr_shader(BackendApi api, ShaderStage stage);
// ForwardMaterialProgram factory for rigs with a known small light count.
ShaderDesc builtin_linear_pbr_fragment(BackendApi api, bool coverage);
ShaderDesc builtin_layered_pbr(BackendApi api, bool coverage);
ShaderDesc builtin_layered_aux_pbr(BackendApi api, bool coverage);
ShaderDesc builtin_surface_pbr(BackendApi api, bool layered, bool auxiliary);
ShaderDesc builtin_instanced_pbr_vertex(BackendApi api);
ShaderDesc builtin_translation_vertex(BackendApi api);
ShaderDesc builtin_opaque_layered_pbr(BackendApi api, bool coverage);
ShaderDesc builtin_fog_shader(BackendApi api);
ShaderDesc builtin_coverage_shader(BackendApi api);
ShaderDesc builtin_shadow_fragment_shader(BackendApi api, bool alphaTest = false);
} // namespace shinkou::render
