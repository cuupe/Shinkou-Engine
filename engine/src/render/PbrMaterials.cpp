#include "shinkou/render/BuiltinShaders.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/TextureModel.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <cstring>

namespace shinkou::render {
namespace {
template <class T> BufferDesc uniform_description(const T &data) {
    BufferDesc result;
    result.size = sizeof(T);
    result.stride = 16;
    result.uniformBuffer = true;
    result.initialData.resize(sizeof(T));
    std::memcpy(result.initialData.data(), &data, sizeof(T));
    return result;
}
} // namespace

bool PbrMaterialLibrary::initialize(Renderer &renderer, std::string colorFormat,
                                    unsigned anisotropy, unsigned samples) {
    samples_ = samples;
    release(renderer);
    error_.clear();
    colorFormat_ = std::move(colorFormat);
    const auto own = [&](ResourceHandle handle) {
        if (handle)
            owned_.push_back(handle);
        else if (error_.empty())
            error_ = renderer.last_error();
        return handle;
    };
    vertex_ = own(renderer.acquire_shader(
        builtin_pbr_shader(renderer.capabilities().api, ShaderStage::Vertex)));
    fragment_ = own(renderer.acquire_shader(
        builtin_pbr_shader(renderer.capabilities().api, ShaderStage::Fragment)));
    sampler_ = own(renderer.create_sampler(
        {"linear", "repeat", "clamp", "repeat", static_cast<float>(anisotropy), false}));
    TextureDesc texture;
    texture.initialData = {255, 255, 255, 255};
    white_ = own(renderer.create_texture(texture));
    texture.initialData = {128, 128, 255, 255};
    normal_ = own(renderer.create_texture(texture));
    texture.initialData = {0, 0, 0, 255};
    black_ = own(renderer.create_texture(texture));
    scene_ = own(renderer.create_buffer(uniform_description(SceneFrameData{})));
    object_ = own(renderer.create_buffer(uniform_description(ObjectFrameData{})));
    shadowFrame_ = own(renderer.create_buffer(uniform_description(ShadowFrameData{})));
    const auto shadowFragment =
        own(renderer.acquire_shader(builtin_shadow_fragment_shader(renderer.capabilities().api)));
    PipelineDesc shadow;
    shadow.name = "pbr_shadow";
    shadow.vertexShader = vertex_.id;
    shadow.fragmentShader = shadowFragment.id;
    shadow.vertexLayout.bindings = {{0, sizeof(PbrMeshVertex), false, 1}};
    shadow.vertexLayout.attributes = {{"POSITION", 0, 0, 0, VertexFormat::Float3, 0},
                                      {"TEXCOORD", 0, 1, 0, VertexFormat::Float2, 12},
                                      {"NORMAL", 0, 2, 0, VertexFormat::Float3, 20}};
    shadow.cullMode = "none";
    shadowPipeline_ = shadowFragment ? own(renderer.acquire_pipeline(shadow)) : ResourceHandle{};
    depthPipelines_[0] = shadowPipeline_;
    BufferDesc lights;
    lights.size = lights.stride = 64;
    lights.structuredBuffer = true;
    lights.initialData.resize(64, 0);
    lights_ = own(renderer.create_buffer(lights));
    if (!vertex_ || !fragment_ || !sampler_ || !white_ || !normal_ || !black_ || !scene_ ||
        !object_ || !lights_ || !shadowFrame_ || !shadowPipeline_) {
        error_ = "PBR library initialization failed: " +
                 (error_.empty() ? renderer.last_error() : error_);
        release(renderer);
        return false;
    }
    return true;
}

ResourceHandle PbrMaterialLibrary::create_material(Renderer &renderer,
                                                   const PbrMaterialDesc &material,
                                                   const ForwardMaterialProgram &program) {
    error_.clear();
    if (!vertex_ || !fragment_) {
        error_ = "PBR library is not initialized";
        return {};
    }
    const auto validation = validate_pbr_material(material);
    if (!validation.valid()) {
        error_ = validation.errors.front();
        return {};
    }
    const auto valid_texture = [&](ResourceHandle handle) {
        if (!handle)
            return true;
        const auto *description = renderer.resource_description(handle);
        return description && std::holds_alternative<TextureDesc>(*description);
    };
    for (auto texture :
         {material.baseColorTexture, material.normalTexture, material.metallicRoughnessTexture,
          material.occlusionTexture, material.emissiveTexture, material.ibl.irradianceTexture,
          material.ibl.prefilteredEnvironment, material.ibl.brdfLut})
        if (!valid_texture(texture)) {
            error_ = "PBR material references an unknown texture";
            return {};
        }
    const bool transparent = material.blend != SurfaceBlend::Opaque;
    const bool aux = material.transmission > 0 || material.lightmap;
    const bool layered = aux || material.clearCoat > 0 || material.sheen > 0 || material.anisotropy != 0 ||
                         material.subsurface > 0 || !material.reflectionProbes.empty() ||
                         material.blend == SurfaceBlend::WeightedOIT;
    if (!valid_texture(material.lightmap) || (program.fragment && layered)) {
        error_ = "missing lightmap or unsupported layered custom program";
        return {};
    }
    if (!material.reflectionProbes.empty()) {
        const auto &atlas = std::get<TextureDesc>(*renderer.resource_description(
            material.ibl.prefilteredEnvironment));
        if (!atlas.width || atlas.width % material.reflectionProbes.size()) {
            error_ = "probe atlas width must be divisible by the number of probes";
            return {};
        }
    }
    // Bit 0 enables back-face culling, bit 1 selects alpha-tested coverage.
    const unsigned variant = (material.doubleSided ? 0u : 1u) | (material.alphaTest ? 2u : 0u);
    if (!depthPipelines_[variant]) {
        const auto *source = renderer.resource_description(shadowPipeline_);
        if (!source) {
            error_ = "PBR depth pipeline is unavailable";
            return {};
        }
        auto depth = std::get<PipelineDesc>(*source);
        depth.name += material.alphaTest ? "_mask" : "_opaque";
        depth.cullMode = material.doubleSided ? "none" : "back";
        depth.name += "_" + depth.cullMode;
        if (material.alphaTest) {
            if (!maskedFragment_) {
                maskedFragment_ = renderer.acquire_shader(
                    builtin_shadow_fragment_shader(renderer.capabilities().api, true));
                if (!maskedFragment_) {
                    error_ = renderer.last_error();
                    return {};
                }
                owned_.push_back(maskedFragment_);
            }
            depth.fragmentShader = maskedFragment_.id;
        }
        depthPipelines_[variant] = renderer.acquire_pipeline(depth);
        if (!depthPipelines_[variant]) {
            error_ = renderer.last_error();
            return {};
        }
        owned_.push_back(depthPipelines_[variant]);
    }
    // The single-sample depth surface is still needed for post processing.
    // Keep a second pair of depth states for early rejection on the MSAA target.
    const bool opaqueDepth = !transparent && !material.alphaTest && (!program.fragment || program.opaqueDepthCompatible);
    if (samples_ > 1 && opaqueDepth && !msaaDepthPipelines_[variant]) {
        const auto *source = renderer.resource_description(depthPipelines_[variant]);
        if (!source) {
            error_ = "PBR depth pipeline is unavailable";
            return {};
        }
        auto depth = std::get<PipelineDesc>(*source);
        depth.name += "_msaa_" + std::to_string(samples_);
        depth.sampleCount = samples_;
        msaaDepthPipelines_[variant] = renderer.acquire_pipeline(depth);
        if (!msaaDepthPipelines_[variant]) {
            error_ = renderer.last_error();
            return {};
        }
        owned_.push_back(msaaDepthPipelines_[variant]);
    }
    if ((!program.fragment && !program.constants.empty()) ||
        program.constants.size() > (65536 - sizeof(ForwardMaterialParameters)) / sizeof(math::Vec4)) {
        error_ = "invalid forward shader constant block";
        return {};
    }
    ForwardMaterialParameters values;
    values.baseColor = material.baseColorFactor;
    values.emissiveMetallic = {material.emissiveFactor.x * material.emissiveStrength,
                               material.emissiveFactor.y * material.emissiveStrength,
                               material.emissiveFactor.z * material.emissiveStrength,
                               material.metallic};
    values.surface = {material.roughness, material.normalScale, material.occlusionStrength,
                      material.alphaCutoff};
    float maxLod = 0;
    if (material.ibl.prefilteredEnvironment) {
        const auto *description =
            renderer.resource_description(material.ibl.prefilteredEnvironment);
        maxLod =
            static_cast<float>(std::max(1u, std::get<TextureDesc>(*description).mipLevels) - 1);
    }
    values.ibl = {material.ibl.intensity, material.ibl.rotation, maxLod,
                  material.ibl.irradianceTexture ? 1.0f : 0.0f};
    const auto hardwareSrgb=[](const TextureDesc &t) {
        switch (texture_format_of(t)) {
        case TextureFormat::BC1RGBASrgb:
        case TextureFormat::BC2RGBASrgb:
        case TextureFormat::BC3RGBASrgb:
        case TextureFormat::BC7RGBASrgb: return true;
        default: return false;
        }
    };
    const bool linearEmission=material.emissiveTexture &&
        hardwareSrgb(std::get<TextureDesc>(*renderer.resource_description(material.emissiveTexture)));
    float srgb = 0;
    if (material.baseColorTexture) {
        const auto &texture =
            std::get<TextureDesc>(*renderer.resource_description(material.baseColorTexture));
        srgb = !hardwareSrgb(texture) && (texture.colorSpace=="srgb" || texture.colorSpace=="sRGB")
            ? 1.0f : 0.0f;
    }
    values.flags = {material.normalTexture ? 1.0f : 0.0f,
                    material.alphaTest ? float(samples_) : 0.0f, srgb, linearEmission ? 1.f : 0.f};
    PipelineDesc description;
    description.name =
        "pbr_" + colorFormat_ + (material.doubleSided ? "_double_sided" : "_back_culled");
    description.vertexShader = vertex_.id;
    if (material.instanced) {
        if (!instancedVertex_) {
            instancedVertex_ = renderer.acquire_shader(
                builtin_instanced_pbr_vertex(renderer.capabilities().api));
            if (instancedVertex_) owned_.push_back(instancedVertex_);
        }
        if (!instanceIdentity_) {
            auto fallback = uniform_description(ObjectFrameData{});
            fallback.stride = sizeof(math::Mat4);
            fallback.uniformBuffer = false;
            fallback.structuredBuffer = true;
            instanceIdentity_ = renderer.create_buffer(fallback);
            if (instanceIdentity_) owned_.push_back(instanceIdentity_);
        }
        if (!instancedVertex_ || !instanceIdentity_) {
            error_ = renderer.last_error();
            return {};
        }
        description.vertexShader = instancedVertex_.id;
        description.name += "_instanced";
        const auto createDepth = [&](ResourceHandle source, ResourceHandle &target,
                                     ResourceHandle vertex) {
            if (target) return true;
            const auto *base = renderer.resource_description(source);
            if (!base) {
                error_ = "PBR depth pipeline is unavailable";
                return false;
            }
            auto depth = std::get<PipelineDesc>(*base);
            depth.vertexShader = vertex.id;
            depth.name += vertex.id == instancedVertex_.id ? "_instanced" : "_translated";
            target = renderer.acquire_pipeline(depth);
            if (!target) {
                error_ = renderer.last_error();
                return false;
            }
            owned_.push_back(target);
            return true;
        };
        if (!transparent && !createDepth(depthPipelines_[variant], instancedDepth_[variant], instancedVertex_))
            return {};
        if (samples_ > 1 && opaqueDepth &&
            !createDepth(msaaDepthPipelines_[variant], instancedMsaaDepth_[variant], instancedVertex_))
            return {};
        if (!transparent && material.castsShadow) {
            if (!translationVertex_) {
                translationVertex_ = renderer.acquire_shader(builtin_translation_vertex(renderer.capabilities().api));
                if (!translationVertex_) {
                    error_ = renderer.last_error();
                    return {};
                }
                owned_.push_back(translationVertex_);
            }
            if (!createDepth(depthPipelines_[variant], translationDepth_[variant], translationVertex_))
                return {};
            translatedPipelines_[instancedDepth_[variant].id] = translationDepth_[variant];
            if (samples_ > 1 && opaqueDepth) {
                if (!createDepth(msaaDepthPipelines_[variant], translationMsaaDepth_[variant], translationVertex_))
                    return {};
                translatedPipelines_[instancedMsaaDepth_[variant].id] = translationMsaaDepth_[variant];
            }
        }
    }
    description.fragmentShader = fragment_.id;
    const bool coverage = material.alphaTest && samples_ > 1;
    const bool solid = !transparent && !material.alphaTest;
    // The opaque layered shader uses a negative coverage sentinel for
    // the library's exact white fallbacks. Preserve zero for custom programs.
    if (layered && solid && !aux && !material.baseColorTexture && !material.metallicRoughnessTexture &&
        !material.emissiveTexture && !program.fragment)
        values.flags.y = material.occlusionTexture ? -1.f : -2.f;
    const auto factory = layered ? (aux ? builtin_layered_aux_pbr :
                                      (solid ? builtin_opaque_layered_pbr : builtin_layered_pbr))
                                 : program.fragment;
    if (factory) {
        auto &shader = programs_[factory][coverage ? 1 : 0];
        if (!shader) {
            const auto desc = factory(renderer.capabilities().api, coverage);
            if (desc.stage != ShaderStage::Fragment ||
                (desc.source.empty() && desc.bytecode.empty())) {
                error_ = "invalid or missing forward fragment program: " + desc.name;
                return {};
            }
            shader = renderer.acquire_shader(desc);
            if (!shader) {
                error_ = renderer.last_error();
                return {};
            }
            owned_.push_back(shader);
        }
        description.fragmentShader = shader.id;
        description.name = "forward_" + std::to_string(shader.id) + "_" + description.name;
    } else if (coverage) {
        if (!coverageFragment_) {
            coverageFragment_=renderer.acquire_shader(builtin_coverage_shader(renderer.capabilities().api));
            if (!coverageFragment_) {
                error_="MSAA cutout shader: "+renderer.last_error();
                return {};
            }
            owned_.push_back(coverageFragment_);
        }
        description.fragmentShader=coverageFragment_.id;
        description.name+="_coverage";
    }
    description.colorFormat = colorFormat_;
    description.sampleCount = transparent ? 1u : samples_;
    if (transparent) {
        description.depthWrite = false;
        description.name += "_blend_" + std::to_string(unsigned(material.blend));
        BlendAttachmentState state;
        state.enabled = true;
        state.dstAlpha = BlendFactor::OneMinusSrcAlpha;
        if (material.blend != SurfaceBlend::Alpha) {
            state.dstColor = BlendFactor::One;
            state.dstAlpha = BlendFactor::One;
            if (material.blend == SurfaceBlend::WeightedOIT)
                state.srcColor = BlendFactor::One;
            else
                state.srcAlpha = BlendFactor::Zero;
        }
        description.blendAttachments.push_back(state);
    }
    description.cullMode = material.doubleSided ? "none" : "back";
    description.vertexLayout.bindings = {{0, sizeof(PbrMeshVertex), false, 1}};
    description.vertexLayout.attributes = {{"POSITION", 0, 0, 0, VertexFormat::Float3, 0},
                                           {"TEXCOORD", 0, 1, 0, VertexFormat::Float2, 12},
                                           {"NORMAL", 0, 2, 0, VertexFormat::Float3, 20}};
    const auto pipeline = renderer.acquire_pipeline(description);
    if (pipeline && material.instanced && translationVertex_ && !translatedPipelines_.count(pipeline.id)) {
        auto translated = description;
        translated.vertexShader = translationVertex_.id;
        translated.name += "_translated";
        if (const auto state = renderer.acquire_pipeline(translated)) {
            owned_.push_back(state);
            translatedPipelines_.emplace(pipeline.id, state);
        }
    }
    auto buffer = uniform_description(values);
    if (layered) {
        std::array<math::Vec4,12> extra{};
        extra[0] = {material.clearCoat,material.clearCoatRoughness,material.anisotropy,material.subsurface};
        extra[1] = {material.scatterColor.x,material.scatterColor.y,material.scatterColor.z,material.thickness};
        extra[2] = {material.transmission,material.indexOfRefraction,
                    material.blend==SurfaceBlend::WeightedOIT ? 1.f : 0.f,
                    float(material.reflectionProbes.size())};
        extra[3] = material.lightmapScaleOffset;
        // Lightmaps and transmission are mutually exclusive on t15. Reuse the
        // lightmap transform for absorption and the dielectric reflectance.
        if (material.transmission > 0) {
            const float ior = material.indexOfRefraction;
            const float f = (ior - 1.f) / (ior + 1.f);
            const auto &sigma = material.absorption;
            extra[3] = {sigma.x, sigma.y, sigma.z, f*f};
        }
        for (std::size_t i=0; i<material.reflectionProbes.size(); ++i) {
            const auto &p = material.reflectionProbes[i];
            extra[4+i] = {p.center.x,p.center.y,p.center.z,p.blendDistance};
            extra[8+i] = {p.halfSize.x,p.halfSize.y,p.halfSize.z,0};
        }
        // Probe boxes use xyz only. Store the weighted fabric tint and its
        // normal-incidence response in the four existing padding components.
        if (material.sheen > 0) {
            extra[8].w = material.sheenColor.x * material.sheen;
            extra[9].w = material.sheenColor.y * material.sheen;
            extra[10].w = material.sheenColor.z * material.sheen;
            extra[11].w = .02f + .23f * material.sheenRoughness;
        }
        buffer.size += sizeof(extra);
        buffer.initialData.resize(buffer.size);
        std::memcpy(buffer.initialData.data()+sizeof(values),extra.data(),sizeof(extra));
    } else if (!program.constants.empty()) {
        const auto bytes = program.constants.size() * sizeof(math::Vec4);
        buffer.size += bytes;
        buffer.initialData.resize(buffer.size);
        std::memcpy(buffer.initialData.data() + sizeof(values), program.constants.data(), bytes);
    }
    const auto parameters = renderer.create_buffer(buffer);
    if (!pipeline || !parameters) {
        error_ = renderer.last_error();
        if (parameters)
            renderer.destroy_resource(parameters);
        if (pipeline)
            renderer.release_resource(pipeline);
        return {};
    }
    owned_.push_back(pipeline);
    owned_.push_back(parameters);
    const auto choose = [](ResourceHandle texture, ResourceHandle fallback) {
        return texture ? texture : fallback;
    };
    MaterialDesc draw{material.name,
         pipeline,
         {{"BaseColor", choose(material.baseColorTexture, white_), DescriptorType::Texture, 0},
          {"MaterialSampler", sampler_, DescriptorType::Sampler, 1},
          {"SceneFrame", scene_, DescriptorType::UniformBuffer, 2},
          {"ObjectFrame", object_, DescriptorType::UniformBuffer, 3},
          {"MaterialParameters", parameters, DescriptorType::UniformBuffer, 4},
          {!program.fragment || program.tiledLights ? "tiledLights" : "lights",
           lights_, DescriptorType::StructuredBuffer, 5},
          {"NormalMap", choose(material.normalTexture, normal_), DescriptorType::Texture, 6},
          {"MetallicRoughness", choose(material.metallicRoughnessTexture, white_),
           DescriptorType::Texture, 7},
          {"Occlusion", choose(material.occlusionTexture, white_), DescriptorType::Texture, 8},
          {"Emissive", choose(material.emissiveTexture, white_), DescriptorType::Texture, 9},
          {"Irradiance", choose(material.ibl.irradianceTexture, black_), DescriptorType::Texture,
           10},
          {"PrefilteredEnvironment", choose(material.ibl.prefilteredEnvironment, black_),
           DescriptorType::Texture, 11},
          {"BrdfLut", choose(material.ibl.brdfLut, white_), DescriptorType::Texture, 12},
          {"ShadowAtlas", white_, DescriptorType::Texture, 14},
          {"ShadowFrame", shadowFrame_, DescriptorType::UniformBuffer, 13}},
         false};
    draw.blend = material.blend;
    if (aux)
        draw.bindings.push_back({material.lightmap ? "LayerMap" : "SceneRefraction",
                                 choose(material.lightmap,black_),DescriptorType::Texture,15});
    if (material.instanced)
        draw.bindings[3] = {"pbrInstances", instanceIdentity_, DescriptorType::StructuredBuffer, 15};
    if (program.fragment) {
        // The compiler can eliminate any unused texture, light or uniform
        // binding. Keep validation strict for all slots the shader does use.
        const auto *layout = renderer.pipeline_bindings(pipeline);
        if (layout && !layout->empty()) {
            const auto unused = [&](const DescriptorBinding &slot) {
                return std::none_of(layout->begin(), layout->end(), [&](const ShaderBinding &entry) {
                    return entry.space == slot.space && entry.slot == slot.slot;
                });
            };
            auto &bindings = draw.bindings;
            bindings.erase(std::remove_if(bindings.begin(), bindings.end(), unused), bindings.end());
        }
    }
    const auto result = renderer.create_material(draw);
    if (result) {
        depthVariants_[result.id] = variant | (material.castsShadow && !transparent ? 0u : 4u) |
                                    (opaqueDepth ? 8u : 0u) | (material.instanced ? 16u : 0u);
        owned_.push_back(result);
    } else {
        error_ = renderer.last_error();
        renderer.destroy_resource(parameters);
        renderer.release_resource(pipeline);
        owned_.pop_back();
        owned_.pop_back();
    }
    return result;
}

bool PbrMaterialLibrary::prepare_surface(Renderer &renderer, ResourceHandle material) {
    const auto *resource = renderer.resource_description(material);
    const auto *draw = resource ? std::get_if<MaterialDesc>(resource) : nullptr;
    if (!draw || samples_ != 1 || draw->blend != SurfaceBlend::Opaque) return false;
    if (surface_pipeline(draw->pipeline)) return true;
    const auto *state = renderer.resource_description(draw->pipeline);
    const auto *base = state ? std::get_if<PipelineDesc>(state) : nullptr;
    if (!base) return false;
    const auto matches = [&](ForwardMaterialProgram::Factory factory) {
        const auto it = programs_.find(factory);
        return it != programs_.end() && it->second[0].id == base->fragmentShader;
    };
    const unsigned kind = base->fragmentShader == fragment_.id ? 0u
        : (matches(builtin_layered_pbr) || matches(builtin_opaque_layered_pbr)) ? 1u : matches(builtin_layered_aux_pbr) ? 2u : 3u;
    if (kind >= surfaceFragments_.size()) return false;
    auto &shader = surfaceFragments_[kind];
    if (!shader) {
        shader = renderer.acquire_shader(builtin_surface_pbr(renderer.capabilities().api,
                                                            kind != 0, kind == 2));
        if (!shader) return false;
        owned_.push_back(shader);
    }
    auto desc = *base;
    desc.name += "_surface";
    desc.fragmentShader = shader.id;
    desc.colorFormats = {colorFormat_, "rgba8"};
    const auto pipeline = renderer.acquire_pipeline(desc);
    if (!pipeline) return false;
    owned_.push_back(pipeline);
    surfacePipelines_.emplace(draw->pipeline.id, pipeline);
    return true;
}

ResourceHandle PbrMaterialLibrary::depth_pipeline(ResourceHandle material,
                                                  bool &alphaTest) const noexcept {
    const auto it = depthVariants_.find(material.id);
    alphaTest = it != depthVariants_.end() && (it->second & 2u) != 0;
    return it == depthVariants_.end() ? ResourceHandle{} : depthPipelines_[it->second & 3u];
}

ResourceHandle PbrMaterialLibrary::translation_depth_pipeline(ResourceHandle surface) const noexcept {
    const auto it = depthVariants_.find(surface.id);
    if (it == depthVariants_.end() || !(it->second & 16u) || (it->second & 4u))
        return {};
    return translationDepth_[it->second & 3u];
}

ResourceHandle PbrMaterialLibrary::instanced_depth_pipeline(ResourceHandle surface) const noexcept {
    const auto it = depthVariants_.find(surface.id);
    if (it == depthVariants_.end() || !(it->second & 16u) || (it->second & 4u))
        return {};
    return instancedDepth_[it->second & 3u];
}

ResourceHandle PbrMaterialLibrary::instanced_prepass_pipeline(ResourceHandle material,
                                                              unsigned samples) const noexcept {
    const auto it = depthVariants_.find(material.id);
    if (it == depthVariants_.end() || !(it->second & 16u))
        return {};
    if (samples == 1)
        return instancedDepth_[it->second & 3u];
    if (samples != samples_ || !(it->second & 8u))
        return {};
    return instancedMsaaDepth_[it->second & 1u];
}

ResourceHandle PbrMaterialLibrary::msaa_depth_pipeline(ResourceHandle material,
                                                       unsigned samples) const noexcept {
    const auto it = depthVariants_.find(material.id);
    if (samples != samples_ || it == depthVariants_.end() || !(it->second & 8u))
        return {};
    return msaaDepthPipelines_[it->second & 1u];
}

void PbrMaterialLibrary::release(Renderer &renderer) {
    // Each material acquires one reference, even when pipelines are shared.
    // Destroy by dependency tier rather than relying on creation order.
    for (const auto kind : {ResourceKind::Material, ResourceKind::Pipeline, ResourceKind::Buffer,
                            ResourceKind::Texture2D, ResourceKind::Sampler, ResourceKind::Shader})
        for (auto it = owned_.rbegin(); it != owned_.rend(); ++it)
            if (it->kind == kind)
                renderer.release_resource(*it);
    owned_.clear();
    depthVariants_.clear();
    programs_.clear();
    surfaceFragments_ = {};
    surfacePipelines_.clear();
    depthPipelines_ = {};
    instancedDepth_ = {};
    translationDepth_ = {};
    translationMsaaDepth_ = {};
    translatedPipelines_.clear();
    translationVertex_ = {};
    instancedMsaaDepth_ = {};
    msaaDepthPipelines_ = {};
    maskedFragment_ = coverageFragment_ = {};
    instancedVertex_ = instanceIdentity_ = {};
    vertex_ = fragment_ = sampler_ = white_ = normal_ = black_ = scene_ = object_ = lights_ =
        shadowFrame_ = shadowPipeline_ = {};
}
} // namespace shinkou::render
