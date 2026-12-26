#include "shinkou/anime/AnimePipeline.h"
#include "shinkou/render/BuiltinShaders.h"
#include "shinkou/render/Renderer.h"
#include "AnimeSource.h"
#include <cstring>

#ifdef SHINKOU_ANIME_SPIRV
namespace {
constexpr std::uint32_t fragmentWords[] =
#include "AnimeFragment.inc"
;
constexpr std::uint32_t coverageWords[] =
#include "AnimeCoverage.inc"
;
constexpr std::uint32_t linearWords[] =
#include "AnimeLinearFragment.inc"
;
constexpr std::uint32_t linearCoverageWords[] =
#include "AnimeLinearCoverage.inc"
;
} // namespace
#endif

namespace shinkou::anime {
using namespace render;
namespace {
struct alignas(16) MaterialUniform {
    ForwardMaterialParameters common;
    math::Vec4 style, faceOrigin, faceInverse;
};
static_assert(sizeof(MaterialUniform) == sizeof(ForwardMaterialParameters) + 3 * 16);

template<bool linear> ShaderDesc fragment(BackendApi api, bool coverage) {
    ShaderDesc shader;
    shader.name = coverage ? "anime_coverage" : "anime_fragment";
    if (linear) shader.name += "_linear";
    shader.stage = ShaderStage::Fragment;
    shader.profile = "ps_5_0";
    if (api == BackendApi::Vulkan) {
        shader.sourceKind = ShaderSourceKind::SpirV;
#ifdef SHINKOU_ANIME_SPIRV
        const auto copy = [&](const auto &words) {
            shader.bytecode.resize(sizeof(words));
            std::memcpy(shader.bytecode.data(), words, sizeof(words));
        };
        if constexpr (linear) {
            if (coverage) copy(linearCoverageWords);
            else copy(linearWords);
        } else {
            if (coverage) copy(coverageWords);
            else copy(fragmentWords);
        }
#endif
    } else {
        if (coverage)
            shader.source = "#define SHINKOU_PBR_COVERAGE 1\n";
        if (linear)
            shader.source += "#define SHINKOU_ANIME_LINEAR 1\n";
        shader.source += pbr_shader_library();
        shader.source += animeSource;
    }
    return shader;
}
} // namespace

ForwardMaterialProgram forward_program(SurfaceShading mode, LightSelection selection) {
    const bool linear = selection == LightSelection::Linear;
    return {linear ? fragment<true> : fragment<false>,
            {{static_cast<float>(mode), 0, 0, 0}, {}, {}}, true, !linear};
}

ResourceHandle create_material(Renderer &renderer, StandardRenderPipeline &pipeline,
                               PbrMaterialDesc surface, SurfaceShading mode, LightSelection selection) {
    if (mode == SurfaceShading::Ink) {
        surface.castsShadow = false;
        surface.visibleInRays = false;
    } else if (mode == SurfaceShading::Face)
        surface.indirectDiffuseScale *= .48f;
    else if (mode == SurfaceShading::Feature)
        surface.indirectDiffuseScale *= .18f;
    return pipeline.create_material(renderer, surface, forward_program(mode, selection));
}

bool AnimeFaceBinding::bind(const Renderer &renderer, ResourceHandle material) {
    update_ = {};
    const auto *desc = renderer.resource_description(material);
    const auto *surface = desc ? std::get_if<MaterialDesc>(desc) : nullptr;
    if (!surface)
        return false;
    const auto *pipeline = renderer.resource_description(surface->pipeline);
    const auto *program = pipeline ? std::get_if<PipelineDesc>(pipeline) : nullptr;
    if (!program)
        return false;
    const auto *resource = renderer.resource_description({program->fragmentShader, ResourceKind::Shader});
    const auto *shader = resource ? std::get_if<ShaderDesc>(resource) : nullptr;
    if (!shader || (shader->name != "anime_fragment" && shader->name != "anime_coverage" &&
                    shader->name != "anime_fragment_linear" && shader->name != "anime_coverage_linear"))
        return false;
    for (const auto &slot : surface->bindings) {
        if (slot.name != "MaterialParameters")
            continue;
        const auto *info = renderer.resource_description(slot.resource);
        const auto *buffer = info ? std::get_if<BufferDesc>(info) : nullptr;
        if (!buffer || !buffer->uniformBuffer || buffer->initialData.size() != sizeof(MaterialUniform))
            return false;
        MaterialUniform data;
        std::memcpy(&data,buffer->initialData.data(),sizeof(data));
        if (data.style.x != static_cast<float>(SurfaceShading::Face))
            return false;
        update_ = {slot.resource,0,buffer->initialData};
        return true;
    }
    return false;
}

bool AnimeFaceBinding::update(Renderer &renderer, const AnimeFacePose &pose) {
    if (!update_.buffer || update_.data.size() != sizeof(MaterialUniform) ||
        !math::IsFinite(pose.eyeCenter.x) || !math::IsFinite(pose.eyeCenter.y) ||
        !math::IsFinite(pose.eyeCenter.z) || !math::IsFinite(pose.eyeSpacing))
        return false;
    const auto inv = math::Conjugate(math::Normalize(pose.rotation));
    const math::Vec4 frame[2] = {
        {pose.eyeCenter.x,pose.eyeCenter.y,pose.eyeCenter.z,
         pose.eyeSpacing > math::Epsilon ? 1.f/pose.eyeSpacing : 0.f},
        {inv.x,inv.y,inv.z,inv.w}};
    auto *bytes = update_.data.data() + offsetof(MaterialUniform,faceOrigin);
    if (std::memcmp(bytes,frame,sizeof(frame)) == 0)
        return true;
    std::memcpy(bytes,frame,sizeof(frame));
    if (renderer.update_buffer(update_))
        return true;
    update_ = {};
    return false;
}
} // namespace shinkou::anime
