#include "shinkou/render/Renderer.h"
#include "TextureTransfer.h"
#include "shinkou/render/ShaderCompiler.h"
#include "shinkou/ui/Render.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <unordered_set>

namespace shinkou::render {
namespace {
bool is_color_attachment_usage(ResourceUsage usage) {
    return usage >= ResourceUsage::ColorAttachment0 && usage <= ResourceUsage::ColorAttachment7;
}

bool graph_has_color_writes(const RenderGraph &graph) {
    return std::any_of(graph.passes().begin(), graph.passes().end(),
                       [](const RenderGraph::Pass &pass) {
                           return std::any_of(pass.accesses.begin(), pass.accesses.end(),
                                              [](const ResourceAccess &access) {
                                                  return is_color_attachment_usage(access.usage);
                                              });
                       });
}

std::size_t graph_present_access_count(const RenderGraph &graph) {
    std::size_t count = 0;
    for (const auto &pass : graph.passes()) {
        count += static_cast<std::size_t>(std::count_if(
            pass.accesses.begin(), pass.accesses.end(),
            [](const ResourceAccess &access) { return access.usage == ResourceUsage::Present; }));
    }
    return count;
}

bool finite_rect(const EditorViewportRect &rect) {
    return std::isfinite(rect.x) && std::isfinite(rect.y) && std::isfinite(rect.width) &&
           std::isfinite(rect.height) && rect.valid();
}

bool rect_inside(const EditorViewportRect &child, const EditorViewportRect &parent) {
    constexpr float epsilon = 0.01f;
    return child.x + epsilon >= parent.x && child.y + epsilon >= parent.y &&
           child.x + child.width <= parent.x + parent.width + epsilon &&
           child.y + child.height <= parent.y + parent.height + epsilon;
}

std::string pipeline_cache_key(const PipelineDesc &description) {
    std::string key;
    // Pipeline names are identity, not presentation metadata: Vulkan binds a
    // native pipeline to the active render pass, so two separately named
    // logical pipelines must not alias even when their fixed state matches.
    key += description.name;
    key.push_back(':');
    key += std::to_string(description.vertexShader);
    key.push_back(':');
    key += std::to_string(description.fragmentShader);
    key.push_back(':');
    key += std::to_string(description.computeShader);
    key.push_back(':');
    key += description.depthTest ? '1' : '0';
    key += description.depthWrite ? '1' : '0';
    key += description.alphaBlend ? '1' : '0';
    key += description.vertexInput ? '1' : '0';
    key += description.vertexTextureCoordinates ? '1' : '0';
    key += description.vertexNormals ? '1' : '0';
    key.push_back(':');
    key += description.cullMode;
    key.push_back(':');
    key += description.fillMode;
    key.push_back(':');
    key += description.topology;
    key.push_back(':');
    key += description.colorFormat;
    key.push_back(':');
    key += description.depthFormat;
    key.push_back(':');
    key += std::to_string(description.sampleCount);
    key.push_back(':');
    for (const auto &format : description.colorFormats) {
        key += format;
        key.push_back(',');
    }
    key += ':' + pipeline_state_key(description);
    return key;
}

std::string shader_cache_key(const ShaderDesc &description, BackendApi backend) {
    return std::to_string(shader_variant_hash(description, backend));
}

// A shader reload may supersede another handle with the same cache key.
void erase_cached_program(std::unordered_map<std::string, ResourceHandle> &cache,
                          const std::string &key, ResourceHandle handle) {
    const auto it = cache.find(key);
    if (it != cache.end() && it->second.id == handle.id)
        cache.erase(it);
}

void retain_buffer_update(BufferDesc &description, const BufferUpdate &update) {
    if (!description.retainCpuCopy)
        return;
    if (description.initialData.size() != description.size)
        description.initialData.resize(description.size, 0);
    std::copy(update.data.begin(), update.data.end(),
              description.initialData.begin() + static_cast<std::ptrdiff_t>(update.offset));
}

std::size_t texture_bytes_per_pixel(const TextureDesc &description) {
    return texture_format_bytes_per_pixel(texture_format_of(description));
}

bool retain_cpu_generated_mips(TextureDesc &description) {
    if (!description.retainCpuCopy || texture_format_of(description) != TextureFormat::RGBA8Unorm ||
        description.layers != 1 || description.mipLevels <= 1)
        return false;
    const auto baseWidth = description.width;
    const auto baseHeight = description.height;
    const auto baseSize = static_cast<std::size_t>(baseWidth) * baseHeight * 4u;
    std::vector<std::uint8_t> source;
    if (description.initialData.size() == baseSize)
        source = description.initialData;
    else {
        const auto base = std::find_if(
            description.initialSubresources.begin(), description.initialSubresources.end(),
            [](const TextureDesc::SubresourceData &subresource) {
                return subresource.mipLevel == 0 && subresource.layer == 0;
            });
        if (base == description.initialSubresources.end() || base->width != baseWidth ||
            base->height != baseHeight ||
            base->rowPitch < static_cast<std::size_t>(baseWidth) * 4u ||
            base->data.size() < static_cast<std::size_t>(baseHeight) * base->rowPitch)
            return false;
        source.resize(baseSize);
        for (std::uint32_t row = 0; row < baseHeight; ++row) {
            std::copy_n(base->data.begin() + static_cast<std::ptrdiff_t>(row * base->rowPitch),
                        static_cast<std::size_t>(baseWidth) * 4u,
                        source.begin() + static_cast<std::ptrdiff_t>(row * baseWidth * 4u));
        }
    }
    auto sourceWidth = baseWidth;
    auto sourceHeight = baseHeight;
    for (std::uint32_t level = 1; level < description.mipLevels; ++level) {
        const auto destinationWidth = std::max(1u, sourceWidth / 2u);
        const auto destinationHeight = std::max(1u, sourceHeight / 2u);
        std::vector<std::uint8_t> destination(static_cast<std::size_t>(destinationWidth) *
                                              destinationHeight * 4u);
        for (std::uint32_t y = 0; y < destinationHeight; ++y) {
            for (std::uint32_t x = 0; x < destinationWidth; ++x) {
                for (std::uint32_t channel = 0; channel < 4; ++channel) {
                    std::uint32_t sum = 0;
                    for (std::uint32_t sampleY = 0; sampleY < 2; ++sampleY) {
                        for (std::uint32_t sampleX = 0; sampleX < 2; ++sampleX) {
                            const auto sourceX = std::min(sourceWidth - 1u, x * 2u + sampleX);
                            const auto sourceY = std::min(sourceHeight - 1u, y * 2u + sampleY);
                            sum +=
                                source[(static_cast<std::size_t>(sourceY) * sourceWidth + sourceX) *
                                           4u +
                                       channel];
                        }
                    }
                    destination[(static_cast<std::size_t>(y) * destinationWidth + x) * 4u +
                                channel] = static_cast<std::uint8_t>(sum / 4u);
                }
            }
        }
        const auto existing = std::find_if(
            description.initialSubresources.begin(), description.initialSubresources.end(),
            [level](const TextureDesc::SubresourceData &subresource) {
                return subresource.mipLevel == level && subresource.layer == 0;
            });
        TextureDesc::SubresourceData generated{level,
                                               0,
                                               destinationWidth,
                                               destinationHeight,
                                               static_cast<std::size_t>(destinationWidth) * 4u,
                                               destination};
        if (existing == description.initialSubresources.end())
            description.initialSubresources.push_back(std::move(generated));
        else
            *existing = std::move(generated);
        source = std::move(destination);
        sourceWidth = destinationWidth;
        sourceHeight = destinationHeight;
    }
    return true;
}

void retain_texture_update(TextureDesc &description, const TextureUpdate &update) {
    if (!description.retainCpuCopy)
        return;
    const auto mipWidth = std::max(1u, description.width >> update.mipLevel);
    const auto mipHeight = std::max(1u, description.height >> update.mipLevel);
    const auto format = texture_format_of(description);
    const auto layout = render_detail::transfer_layout(format, description.width, description.height, update);
    if (!layout) return;
    const auto block = texture_format_block_bytes(format);
    const auto step = block ? 4u : 1u;
    const auto unit = block ? block : texture_format_bytes_per_pixel(format);
    const auto fullPitch = std::size_t(1 + (mipWidth - 1) / step) * unit;
    const auto fullRows = 1 + (mipHeight - 1) / step;
    const auto existing = std::find_if(
        description.initialSubresources.begin(), description.initialSubresources.end(),
        [&](const TextureDesc::SubresourceData &s) {
            return s.mipLevel == update.mipLevel && s.layer == update.layer;
        });
    TextureDesc::SubresourceData retained{update.mipLevel, update.layer, mipWidth, mipHeight, fullPitch, {}};
    retained.data.resize(fullRows * fullPitch);
    if (!update.mipLevel && !update.layer && description.initialData.size() == retained.data.size())
        retained.data = description.initialData;
    const auto oldPitch = existing != description.initialSubresources.end() && existing->rowPitch
                            ? existing->rowPitch : fullPitch;
    if (existing != description.initialSubresources.end() && existing->width == mipWidth &&
        existing->height == mipHeight && oldPitch >= fullPitch && existing->data.size() / fullRows >= oldPitch) {
        for (std::uint32_t row = 0; row < fullRows; ++row)
            std::copy_n(existing->data.data() + row * oldPitch, fullPitch, retained.data.data() + row * fullPitch);
    }
    for (std::uint32_t row = 0; row < layout.rows; ++row)
        std::copy_n(update.data.data() + row * layout.pitch, layout.rowBytes,
                    retained.data.data() + (update.y / step + row) * fullPitch + update.x / step * unit);
    if (!update.mipLevel && !update.layer) {
        if (block)
            description.initialData.clear(); // The retained subresource now owns mip zero.
        else if (unit == 4u)
            description.initialData = retained.data;
    }
    if (existing == description.initialSubresources.end())
        description.initialSubresources.push_back(std::move(retained));
    else
        *existing = std::move(retained);
}

bool is_supported_color_format(std::string_view format) {
    return format == "rgba8" || format == "bgra8" || format == "rgba16f" || format == "rg16f" ||
           format == "rgb10a2" || format == "r32f";
}
} // namespace

const std::vector<ShaderBinding> *Renderer::pipeline_bindings(ResourceHandle handle) {
    if (!handle || handle.kind != ResourceKind::Pipeline) {
        lastError_ = "material pipeline handle is invalid";
        return nullptr;
    }
    const auto *pipeline = find_persistent_resource(handle);
    if (!pipeline) {
        lastError_ = "material references an unknown pipeline resource";
        return nullptr;
    }
    auto layout = pipelineBindings_.find(handle.id);
    if (layout == pipelineBindings_.end()) {
        std::vector<ShaderBinding> merged;
        std::string reflectionError;
        const auto *pipelineDescription = std::get_if<PipelineDesc>(&pipeline->description);
        if (!pipelineDescription) {
            lastError_ = "material requires a graphics or compute pipeline";
            return nullptr;
        }
        const auto compiler = create_shader_compiler();
        for (const auto shaderId :
             {pipelineDescription->vertexShader, pipelineDescription->fragmentShader,
              pipelineDescription->computeShader}) {
            if (shaderId == 0)
                continue;
            const auto *shader = find_persistent_resource({shaderId, ResourceKind::Shader});
            if (!shader)
                continue;
            const auto shaderDescription = std::get_if<ShaderDesc>(&shader->description);
            if (!shaderDescription)
                continue;
            const auto compiled = compiler->compile(*shaderDescription, api_);
            if (!compiled.valid) {
                lastError_ = compiled.diagnostics.empty() ? "shader reflection or compilation failed"
                                                     : compiled.diagnostics;
                return nullptr;
            }
            if (!merge_shader_bindings(compiled.bindings, merged, reflectionError)) {
                lastError_ = reflectionError;
                return nullptr;
            }
        }
        layout = pipelineBindings_.emplace(handle.id, std::move(merged)).first;
    }
    return &layout->second;
}

bool Renderer::validate_material_bindings(const MaterialDesc &description, std::string &error) {
    const auto *layout = pipeline_bindings(description.pipeline);
    if (!layout) {
        error = lastError_;
        return false;
    }
    const auto &shaderBindings = *layout;
    const bool reflectionAvailable = !shaderBindings.empty();
    std::unordered_set<std::uint64_t> locations;
    const auto resource_count = [](const DescriptorBinding &binding) {
        return binding.resources.empty() ? (binding.resource ? 1u : 0u)
                                         : static_cast<std::uint32_t>(binding.resources.size());
    };
    const auto resource_at = [](const DescriptorBinding &binding, std::uint32_t index) {
        return binding.resources.empty() ? binding.resource : binding.resources[index];
    };
    for (const auto &binding : description.bindings) {
        if (binding.count == 0 && !binding.unbounded) {
            error = "material descriptor count must be greater than zero unless unbounded=true";
            return false;
        }
        if (binding.unbounded && !description.bindless) {
            error = "unbounded material descriptors require bindless=true";
            return false;
        }
        if (binding.unbounded && api_ == BackendApi::DirectX11) {
            error = "DirectX 11 does not support unbounded material descriptors";
            return false;
        }
        if (binding.slot >= 16 || binding.space >= 16) {
            error = "material binding slot or space exceeds the portable limit of 16";
            return false;
        }
        const auto location = (static_cast<std::uint64_t>(binding.space) << 32) | binding.slot;
        if (!locations.insert(location).second) {
            error = "material contains duplicate descriptor slot and space";
            return false;
        }
        const auto resourceCount = resource_count(binding);
        if (!binding.unbounded && resourceCount != binding.count) {
            error = "material descriptor resource count does not match the reflected/fixed "
                    "descriptor count";
            return false;
        }
        for (std::uint32_t index = 0; index < resourceCount; ++index) {
            const auto handle = resource_at(binding, index);
            if (!handle) {
                error = "material contains an empty descriptor resource handle";
                return false;
            }
            const auto *resource = find_persistent_resource(handle);
            if (!resource) {
                error = "material binding references an unknown resource";
                return false;
            }
            if (binding.type == DescriptorType::Sampler && handle.kind != ResourceKind::Sampler) {
                error = "sampler descriptor must reference a sampler resource";
                return false;
            }
            if ((binding.type == DescriptorType::Texture ||
                 binding.type == DescriptorType::StorageTexture) &&
                handle.kind != ResourceKind::Texture2D) {
                error = "texture descriptor must reference a texture resource";
                return false;
            }
            if ((binding.type == DescriptorType::UniformBuffer ||
                 binding.type == DescriptorType::StorageBuffer ||
                 binding.type == DescriptorType::StructuredBuffer) &&
                handle.kind != ResourceKind::Buffer) {
                error = "buffer descriptor must reference a buffer resource";
                return false;
            }
            if (binding.type == DescriptorType::StorageTexture) {
                const auto *texture = std::get_if<TextureDesc>(&resource->description);
                if (!texture || !texture->storage) {
                    error =
                        "storage texture descriptor requires a texture created with storage=true";
                    return false;
                }
            }
            if (binding.type == DescriptorType::StorageBuffer) {
                const auto *buffer = std::get_if<BufferDesc>(&resource->description);
                if (!buffer || !buffer->storageBuffer) {
                    error = "storage buffer descriptor requires a buffer created with "
                            "storageBuffer=true";
                    return false;
                }
            }
            if (binding.type == DescriptorType::StructuredBuffer) {
                const auto *buffer = std::get_if<BufferDesc>(&resource->description);
                if (!buffer || !buffer->structuredBuffer || buffer->stride == 0) {
                    error = "structured buffer descriptor requires structuredBuffer=true and a "
                            "non-zero stride";
                    return false;
                }
            }
        }
        if (reflectionAvailable) {
            const auto matched = std::any_of(shaderBindings.begin(), shaderBindings.end(),
                                             [&binding](const ShaderBinding &reflected) {
                                                 const auto type = [&]() {
                                                     switch (binding.type) {
                                                     case DescriptorType::Texture:
                                                         return std::string("texture");
                                                     case DescriptorType::UniformBuffer:
                                                         return std::string("uniform_buffer");
                                                     case DescriptorType::StorageBuffer:
                                                         return std::string("storage_buffer");
                                                     case DescriptorType::Sampler:
                                                         return std::string("sampler");
                                                     case DescriptorType::StorageTexture:
                                                         return std::string("storage_texture");
                                                     case DescriptorType::StructuredBuffer:
                                                         return std::string("structured_buffer");
                                                     }
                                                     return std::string("unknown");
                                                 }();
                                                 return reflected.slot == binding.slot &&
                                                        reflected.space == binding.space &&
                                                        reflected.type == type &&
                                                        reflected.count == binding.count &&
                                                        reflected.unbounded == binding.unbounded;
                                             });
            if (!matched) {
                error = "material binding '" + binding.name +
                        "' at space=" + std::to_string(binding.space) +
                        " slot=" + std::to_string(binding.slot) +
                        " does not match the reflected shader descriptor layout";
                return false;
            }
        }
    }
    if (reflectionAvailable) {
        for (const auto &reflected : shaderBindings) {
            // Frame/object constant buffers may be supplied by the render
            // pass through bind_uniform_buffer instead of being owned by a
            // material descriptor set.
            if (reflected.type == "uniform_buffer")
                continue;
            if (reflected.unbounded && !description.bindless) {
                error = "unbounded shader descriptors require a bindless material at space=" +
                        std::to_string(reflected.space) + " slot=" + std::to_string(reflected.slot);
                return false;
            }
            const auto matched =
                std::any_of(description.bindings.begin(), description.bindings.end(),
                            [&reflected](const DescriptorBinding &binding) {
                                const auto type = [&]() {
                                    switch (binding.type) {
                                    case DescriptorType::Texture:
                                        return std::string("texture");
                                    case DescriptorType::UniformBuffer:
                                        return std::string("uniform_buffer");
                                    case DescriptorType::StorageBuffer:
                                        return std::string("storage_buffer");
                                    case DescriptorType::Sampler:
                                        return std::string("sampler");
                                    case DescriptorType::StorageTexture:
                                        return std::string("storage_texture");
                                    case DescriptorType::StructuredBuffer:
                                        return std::string("structured_buffer");
                                    }
                                    return std::string("unknown");
                                }();
                                return reflected.slot == binding.slot &&
                                       reflected.space == binding.space && reflected.type == type &&
                                       reflected.count == binding.count &&
                                       reflected.unbounded == binding.unbounded;
                            });
            if (!matched) {
                error = "material is missing the reflected shader descriptor array at space=" +
                        std::to_string(reflected.space) + " slot=" + std::to_string(reflected.slot);
                return false;
            }
        }
    }
    return true;
}

Renderer::Renderer(BackendApi api, RenderBackendConfig config)
    : backend_(create_backend(api)), api_(api), config_(config) {
}

ResourceHandle Renderer::allocate_persistent_resource(ResourceKind kind) noexcept {
    constexpr std::uint32_t first = 0x40000000u;
    constexpr std::uint32_t limit = 0x80000000u;
    for (std::uint64_t attempt = 0; attempt < static_cast<std::uint64_t>(limit - first);
         ++attempt) {
        if (nextPersistentResource_ < first || nextPersistentResource_ >= limit)
            nextPersistentResource_ = first;
        const auto id = nextPersistentResource_++;
        if (!persistentIndex_.count(id))
            return {id, kind};
    }
    return {};
}

Renderer::PersistentResource *Renderer::find_persistent_resource(ResourceHandle handle) noexcept {
    const auto found = persistentIndex_.find(handle.id);
    if (found == persistentIndex_.end())
        return nullptr;
    auto &resource = *found->second;
    return resource.handle.kind == handle.kind ? &resource : nullptr;
}

const Renderer::PersistentResource *
Renderer::find_persistent_resource(ResourceHandle handle) const noexcept {
    const auto found = persistentIndex_.find(handle.id);
    if (found == persistentIndex_.end())
        return nullptr;
    const auto &resource = *found->second;
    return resource.handle.kind == handle.kind ? &resource : nullptr;
}

void Renderer::track_dependencies(PersistentResource &owner, bool add) noexcept {
    const auto &description = owner.description;
    const auto mark = [&](ResourceHandle handle) {
        if (auto *resource = find_persistent_resource(handle)) {
            if (add)
                ++resource->incomingReferences;
            else
                --resource->incomingReferences;
            return true;
        }
        return false;
    };
    if (const auto *pipeline = std::get_if<PipelineDesc>(&description)) {
        // The Null backend permits symbolic shader IDs. A real shader may
        // acquire such an ID later, after this pipeline was registered.
        std::uint8_t bit = 1;
        for (const auto shader :
             {pipeline->vertexShader, pipeline->fragmentShader, pipeline->computeShader}) {
            const ResourceHandle handle{shader, ResourceKind::Shader};
            if (add) {
                if (shader && mark(handle))
                    owner.trackedShaderSlots |= bit;
            } else if (owner.trackedShaderSlots & bit) {
                mark(handle);
            }
            bit <<= 1;
        }
    } else if (const auto *material = std::get_if<MaterialDesc>(&description)) {
        mark(material->pipeline);
        for (const auto &binding : material->bindings) {
            if (binding.resources.empty())
                mark(binding.resource);
            for (auto resource : binding.resources)
                mark(resource);
        }
    }
}

ResourceHandle Renderer::register_resource(ResourceKind kind, ResourceDesc description) {
    const auto handle = allocate_persistent_resource(kind);
    if (!handle) {
        lastError_ = "persistent resource handle space is exhausted";
        return {};
    }
    persistentResources_.push_back({handle, std::move(description)});
    persistentResources_.back().dataRevision = nextDataRevision_++;
    try {
        persistentIndex_.emplace(handle.id, std::prev(persistentResources_.end()));
    } catch (...) {
        persistentResources_.pop_back();
        throw;
    }
    if (backend_ && initialized_ &&
        !backend_->create_resource(handle, persistentResources_.back().description)) {
        lastError_ = backend_->last_error();
        backend_->destroy_resource(handle);
        persistentIndex_.erase(handle.id);
        persistentResources_.pop_back();
        return {};
    }
    track_dependencies(persistentResources_.back(), true);
    return handle;
}

bool Renderer::restore_persistent_state(IRenderBackend &backend) {
    std::vector<ResourceHandle> createdResources;
    createdResources.reserve(persistentResources_.size());
    std::vector<BindlessTableHandle> createdTables;
    createdTables.reserve(persistentBindlessTables_.size());
    const auto rollback = [&]() {
        for (auto it = createdTables.rbegin(); it != createdTables.rend(); ++it) {
            backend.destroy_bindless_table(*it);
        }
        for (auto it = createdResources.rbegin(); it != createdResources.rend(); ++it) {
            backend.destroy_resource(*it);
        }
        for (auto &table : persistentBindlessTables_)
            table.backendHandle = {};
    };
    for (const auto &resource : persistentResources_) {
        if (!backend.create_resource(resource.handle, resource.description)) {
            lastError_ = backend.last_error().empty() ? "persistent resource restoration failed"
                                                      : backend.last_error();
            createdResources.push_back(resource.handle);
            rollback();
            return false;
        }
        createdResources.push_back(resource.handle);
    }
    for (auto &table : persistentBindlessTables_) {
        table.backendHandle = backend.create_bindless_table(table.description);
        if (!table.backendHandle) {
            lastError_ = backend.last_error().empty()
                             ? "persistent bindless table restoration failed"
                             : backend.last_error();
            rollback();
            return false;
        }
        createdTables.push_back(table.backendHandle);
        for (const auto &[slot, resource] : table.entries) {
            if (!backend.update_bindless(table.backendHandle, slot, resource,
                                         table.description.type)) {
                lastError_ = backend.last_error().empty()
                                 ? "persistent bindless descriptor restoration failed"
                                 : backend.last_error();
                rollback();
                return false;
            }
        }
    }
    return true;
}

Renderer::~Renderer() {
    shutdown();
}

void Renderer::shutdown() {
    if (backend_) {
        // Wait for GPU work before releasing resources and the swapchain.
        backend_->wait_idle();
        if (imguiReady_)
            backend_->shutdown_imgui();
        for (auto &table : persistentBindlessTables_) {
            if (table.backendHandle)
                backend_->destroy_bindless_table(table.backendHandle);
            table.backendHandle = {};
        }
        if (initialized_) {
            for (auto resource = persistentResources_.rbegin(); resource != persistentResources_.rend();
                 ++resource)
                backend_->destroy_resource(resource->handle);
        }
        backend_.reset();
    }
    imguiDrawData_ = nullptr;
    imguiReady_ = false;
    editorFrameActive_ = false;
    editorViewport_ = {};
    initialized_ = false;
    graph_.reset();
}

void Renderer::begin_graph() {
    graph_.reset();
    if (backend_ && initialized_)
        backend_->begin_upload_batch();
}

void Renderer::begin_editor_frame() noexcept {
    editorFrameActive_ = true;
    editorViewport_ = {};
    if (backend_ && initialized_)
        backend_->set_editor_viewport(editorViewport_);
}

bool Renderer::set_editor_viewport(EditorViewportSeam seam) {
    if (!seam.enabled) {
        clear_editor_viewport();
        return true;
    }
    if (!finite_rect(seam.viewport)) {
        lastError_ = "editor viewport seam requires a finite, non-empty viewport rect";
        return false;
    }
    if (seam.scissor.width <= 0.0f || seam.scissor.height <= 0.0f)
        seam.scissor = seam.viewport;
    if (!finite_rect(seam.scissor) || !rect_inside(seam.scissor, seam.viewport)) {
        lastError_ = "editor viewport seam scissor must be finite and contained by viewport";
        return false;
    }
    if (!seam.colorTarget) {
        // The editor seam owns presentation, while the scene graph owns the
        // actual color target. Resolve the first color attachment here so a
        // caller cannot accidentally reintroduce a full-window present pass.
        for (const auto &pass : graph_.passes()) {
            for (const auto &access : pass.accesses) {
                if (access.usage >= ResourceUsage::ColorAttachment0 &&
                    access.usage <= ResourceUsage::ColorAttachment7) {
                    seam.colorTarget = access.resource;
                    break;
                }
            }
            if (seam.colorTarget)
                break;
        }
    }
    if (config_.width == 0 || config_.height == 0 ||
        seam.viewport.x + seam.viewport.width > static_cast<float>(config_.width) + 0.01f ||
        seam.viewport.y + seam.viewport.height > static_cast<float>(config_.height) + 0.01f) {
        lastError_ = "editor viewport seam is outside the renderer client dimensions";
        return false;
    }
    if (seam.colorTarget && seam.colorTarget.kind != ResourceKind::Texture2D) {
        lastError_ = "editor viewport seam color target must be a texture or the swapchain";
        return false;
    }
    if (seam.depthTarget && seam.depthTarget.kind != ResourceKind::DepthStencil) {
        lastError_ = "editor viewport seam depth target must be a depth-stencil resource";
        return false;
    }
    editorFrameActive_ = true;
    editorViewport_ = seam;
    if (!backend_ || !initialized_)
        return true;
    const auto capabilities = backend_->capabilities();
    if (!capabilities.supportsEditorViewportScissor) {
        lastError_ = "editor viewport seam is not supported by the active backend";
        return false;
    }
    if (!backend_->set_editor_viewport(editorViewport_)) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "backend rejected the editor viewport seam";
        return false;
    }
    return true;
}

void Renderer::clear_editor_viewport() noexcept {
    editorViewport_ = {};
    if (backend_ && initialized_)
        backend_->set_editor_viewport(editorViewport_);
}

bool Renderer::initialize() {
    lastError_.clear();
    if (initialized_)
        return true;
    if (!backend_)
        backend_ = create_backend(api_);
    if (!backend_ || !backend_->initialize(config_)) {
        lastError_ = backend_ ? backend_->last_error() : "render backend is unavailable";
        if (lastError_.empty())
            lastError_ = "render backend initialization failed";
        backend_.reset();
        return false;
    }
    const auto device = backend_->capabilities();
    if (!device.deviceReady || device.deviceState == RenderDeviceState::Lost) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "render backend did not produce a ready device";
        backend_.reset();
        return false;
    }
    initialized_ = true;
    if (!restore_persistent_state(*backend_)) {
        initialized_ = false;
        backend_->wait_idle();
        backend_.reset();
        return false;
    }
    ++deviceGeneration_;
    return true;
}

bool Renderer::initialize_imgui() {
    imguiReady_ = backend_ && initialized_ && backend_->initialize_imgui();
    return imguiReady_;
}
bool Renderer::new_imgui_frame() {
    if (!imguiReady_ && !initialize_imgui())
        return false;
    backend_->new_imgui_frame();
    return true;
}
void Renderer::invalidate_imgui_fonts() {
    if (backend_ && imguiReady_) {
        backend_->wait_idle();
        backend_->invalidate_imgui_fonts();
    }
}
std::uint64_t Renderer::imgui_texture(ResourceHandle texture) {
    return imguiReady_ && backend_ ? backend_->imgui_texture(texture) : 0;
}

void Renderer::shutdown_imgui() {
    if (backend_ && imguiReady_)
        backend_->wait_idle();
    if (backend_ && imguiReady_)
        backend_->shutdown_imgui();
    imguiReady_ = false;
    imguiDrawData_ = nullptr;
}

bool Renderer::recover() {
    const bool restoreImgui = imguiReady_;
    shutdown();
    if (!initialize())
        return false;
    if (restoreImgui)
        initialize_imgui();
    return true;
}

void Renderer::set_config(RenderBackendConfig config) {
    const bool dimensionsChanged = config.width != config_.width || config.height != config_.height;
    config_ = config;
    if (dimensionsChanged)
        clear_editor_viewport();
    if (initialized_ && dimensionsChanged && backend_ &&
        !backend_->resize(config_.width, config_.height)) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "render backend rejected the new dimensions";
    }
}

bool Renderer::resize(std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0) {
        lastError_ = "renderer dimensions must be non-zero";
        return false;
    }
    config_.width = width;
    config_.height = height;
    clear_editor_viewport();
    if (!initialized_ || !backend_)
        return true;
    const bool success = backend_->resize(width, height);
    if (!success)
        lastError_ = backend_->last_error();
    return success;
}

ResourceHandle Renderer::create_texture(const TextureDesc &description) {
    if (description.width == 0 || description.height == 0 || description.layers == 0) {
        lastError_ = "texture dimensions and layers must be non-zero";
        return {};
    }
    if (texture_format_is_compressed(texture_format_of(description)) &&
        (!validate_texture_desc(description, TextureCapabilities::common()) ||
         !render_detail::valid_bc_payload(description))) {
        lastError_ = "invalid BC texture description or block payload";
        return {};
    }
    auto persistentDescription = description;
    const auto fullMipCount = texture_full_mip_count(persistentDescription);
    if (persistentDescription.mipLevels > fullMipCount) {
        lastError_ = "texture mip count exceeds the full mip chain";
        return {};
    }
    if (persistentDescription.mipLevels == 0)
        persistentDescription.mipLevels = fullMipCount;
    if (persistentDescription.generateMips)
        retain_cpu_generated_mips(persistentDescription);
    return register_resource(ResourceKind::Texture2D, std::move(persistentDescription));
}

ResourceHandle Renderer::create_sampler(const SamplerDesc &description) {
    if (!(description.maxAnisotropy >= 1 && description.maxAnisotropy <= 16)) {
        lastError_ = "sampler anisotropy must be in [1,16]";
        return {};
    }
    return register_resource(ResourceKind::Sampler, description);
}

ResourceHandle Renderer::create_depth_stencil(const TextureDesc &description) {
    if (description.width == 0 || description.height == 0 || description.layers == 0) {
        lastError_ = "depth-stencil dimensions and layers must be non-zero";
        return {};
    }
    auto persistentDescription = description;
    persistentDescription.depthStencil = true;
    const auto fullMipCount = texture_full_mip_count(persistentDescription);
    if (persistentDescription.mipLevels > fullMipCount) {
        lastError_ = "depth-stencil mip count exceeds the full mip chain";
        return {};
    }
    if (persistentDescription.mipLevels == 0)
        persistentDescription.mipLevels = fullMipCount;
    return register_resource(ResourceKind::DepthStencil, std::move(persistentDescription));
}

ResourceHandle Renderer::create_buffer(const BufferDesc &description) {
    if (description.size == 0 || (description.structuredBuffer && description.stride == 0)) {
        lastError_ = "buffer size must be non-zero and structured buffers require a stride";
        return {};
    }
    return register_resource(ResourceKind::Buffer, description);
}

ResourceHandle Renderer::claim_program(ResourceHandle handle, bool shared) {
    if (auto *resource = find_persistent_resource(handle)) {
        if (shared)
            ++resource->sharedOwners;
        else
            resource->cachedOwner = true;
    }
    return handle;
}

ResourceHandle Renderer::create_shader(const ShaderDesc &description) {
    return claim_program(cached_shader(description), false);
}

ResourceHandle Renderer::acquire_shader(const ShaderDesc &description) {
    return claim_program(cached_shader(description), true);
}

ResourceHandle Renderer::cached_shader(const ShaderDesc &description) {
    const auto key = shader_cache_key(description, api_);
    const auto cached = shaderCache_.find(key);
    if (cached != shaderCache_.end())
        return cached->second;
    const auto handle = register_resource(ResourceKind::Shader, description);
    if (handle)
        shaderCache_.emplace(key, handle);
    return handle;
}

bool Renderer::reload_shader(ResourceHandle shader, const ShaderDesc &description) {
    auto *found = find_persistent_resource(shader);
    if (!found || shader.kind != ResourceKind::Shader) {
        lastError_ = "shader handle is invalid";
        return false;
    }
    const auto *currentShader = std::get_if<ShaderDesc>(&found->description);
    if (!currentShader || description.stage != currentShader->stage) {
        lastError_ = "shader stage cannot change during reload";
        return false;
    }
    const ShaderDesc oldShader = *currentShader;
    std::vector<ResourceHandle> dependentPipelines;
    for (const auto &resource : persistentResources_) {
        const auto pipeline = std::get_if<PipelineDesc>(&resource.description);
        if (pipeline &&
            (pipeline->vertexShader == shader.id || pipeline->fragmentShader == shader.id ||
             pipeline->computeShader == shader.id)) {
            dependentPipelines.push_back(resource.handle);
        }
    }
    std::vector<ResourceHandle> dependentMaterials;
    for (const auto &resource : persistentResources_) {
        const auto material = std::get_if<MaterialDesc>(&resource.description);
        if (material && std::find_if(dependentPipelines.begin(), dependentPipelines.end(),
                                     [material](ResourceHandle pipeline) {
                                         return material->pipeline.id == pipeline.id;
                                     }) != dependentPipelines.end()) {
            dependentMaterials.push_back(resource.handle);
        }
    }
    std::vector<std::pair<ResourceHandle, ResourceDesc>> pipelineDescriptions;
    std::vector<std::pair<ResourceHandle, ResourceDesc>> materialDescriptions;
    for (const auto pipeline : dependentPipelines) {
        if (const auto *resource = resource_description(pipeline))
            pipelineDescriptions.push_back({pipeline, *resource});
    }
    for (const auto material : dependentMaterials) {
        if (const auto *resource = resource_description(material))
            materialDescriptions.push_back({material, *resource});
    }
    if (backend_ && initialized_) {
        backend_->wait_idle();
        const auto rollback = [&]() {
            backend_->destroy_resource(shader);
            backend_->create_resource(shader, oldShader);
            for (const auto &[handle, resource] : pipelineDescriptions) {
                backend_->destroy_resource(handle);
                backend_->create_resource(handle, resource);
            }
            for (const auto &[handle, resource] : materialDescriptions) {
                backend_->destroy_resource(handle);
                backend_->create_resource(handle, resource);
            }
        };
        backend_->destroy_resource(shader);
        if (!backend_->create_resource(shader, description)) {
            lastError_ = backend_->last_error();
            rollback();
            return false;
        }
        for (const auto &[handle, resource] : pipelineDescriptions) {
            backend_->destroy_resource(handle);
            if (!backend_->create_resource(handle, resource)) {
                lastError_ = backend_->last_error();
                rollback();
                return false;
            }
        }
    }
    for (const auto &[handle, resource] : materialDescriptions) {
        if (!backend_ || !initialized_)
            break;
        backend_->destroy_resource(handle);
        if (!backend_->create_resource(handle, resource)) {
            lastError_ = backend_->last_error();
            if (backend_ && initialized_) {
                backend_->destroy_resource(shader);
                backend_->create_resource(shader, oldShader);
                for (const auto &[pipelineHandle, pipelineResource] : pipelineDescriptions) {
                    backend_->destroy_resource(pipelineHandle);
                    backend_->create_resource(pipelineHandle, pipelineResource);
                }
                for (const auto &[materialHandle, materialResource] : materialDescriptions) {
                    backend_->destroy_resource(materialHandle);
                    backend_->create_resource(materialHandle, materialResource);
                }
            }
            return false;
        }
    }
    found->description = description;
    found->dataRevision = nextDataRevision_++;
    for (const auto pipeline : dependentPipelines)
        pipelineBindings_.erase(pipeline.id);
    erase_cached_program(shaderCache_, shader_cache_key(oldShader, api_), shader);
    shaderCache_[shader_cache_key(description, api_)] = shader;
    lastError_.clear();
    return true;
}

ResourceHandle Renderer::create_pipeline(const PipelineDesc &description) {
    return claim_program(cached_pipeline(description), false);
}

ResourceHandle Renderer::acquire_pipeline(const PipelineDesc &description) {
    return claim_program(cached_pipeline(description), true);
}

ResourceHandle Renderer::cached_pipeline(const PipelineDesc &description) {
    if (!validate_pipeline_state(description, lastError_))
        return {};
    if (description.colorFormats.size() > 8 ||
        !is_supported_color_format(description.colorFormat) ||
        std::any_of(description.colorFormats.begin(), description.colorFormats.end(),
                    [](const std::string &format) { return !is_supported_color_format(format); })) {
        lastError_ = "pipeline must declare between 0 and 8 non-empty color attachment formats";
        return {};
    }
    const auto key = pipeline_cache_key(description);
    const auto cached = pipelineCache_.find(key);
    if (cached != pipelineCache_.end())
        return cached->second;
    if (description.computeShader == 0 &&
        (description.vertexShader == 0 || description.fragmentShader == 0)) {
        lastError_ = "graphics pipeline requires both vertex and fragment shaders";
        return {};
    }
    if (description.computeShader != 0 &&
        (description.vertexShader != 0 || description.fragmentShader != 0)) {
        lastError_ = "compute pipeline cannot also declare graphics shaders";
        return {};
    }
    const auto findShader = [&](std::uint32_t id, ShaderStage stage) {
        const auto *found = find_persistent_resource({id, ResourceKind::Shader});
        if (!found)
            return false;
        const auto *shader = std::get_if<ShaderDesc>(&found->description);
        return shader && shader->stage == stage;
    };
    if (api_ != BackendApi::Null && description.computeShader != 0) {
        if (!findShader(description.computeShader, ShaderStage::Compute)) {
            lastError_ = "compute pipeline references an invalid or non-compute shader";
            return {};
        }
    } else if (api_ != BackendApi::Null &&
               (!findShader(description.vertexShader, ShaderStage::Vertex) ||
                !findShader(description.fragmentShader, ShaderStage::Fragment))) {
        lastError_ = "graphics pipeline references an invalid vertex or fragment shader";
        return {};
    }
    const auto handle = register_resource(ResourceKind::Pipeline, description);
    if (handle)
        pipelineCache_.emplace(key, handle);
    return handle;
}

ResourceHandle Renderer::create_material(const MaterialDesc &description) {
    if (!validate_material_bindings(description, lastError_))
        return {};
    return register_resource(ResourceKind::Material, description);
}

bool Renderer::update_material(ResourceHandle material, const MaterialDesc &description) {
    if (!validate_material_bindings(description, lastError_))
        return false;
    auto *found = find_persistent_resource(material);
    if (!found || material.kind != ResourceKind::Material) {
        lastError_ = "material handle is invalid";
        return false;
    }
    const auto current = std::get_if<MaterialDesc>(&found->description);
    if (!current || description.pipeline.id != current->pipeline.id) {
        lastError_ = "material pipeline cannot be changed after creation";
        return false;
    }
    for (const auto &oldBinding : current->bindings) {
        const auto replacement = std::find_if(
            description.bindings.begin(), description.bindings.end(),
            [&oldBinding](const DescriptorBinding &binding) {
                return binding.slot == oldBinding.slot && binding.space == oldBinding.space;
            });
        if (replacement != description.bindings.end() && replacement->type != oldBinding.type) {
            lastError_ = "material descriptor type cannot change for an existing shader slot";
            return false;
        }
    }
    ResourceDesc replacement = description;
    if (backend_ && initialized_ && !backend_->update_material(material, description)) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "backend rejected material update";
        return false;
    }
    track_dependencies(*found, false);
    found->description = std::move(replacement);
    found->dataRevision = nextDataRevision_++;
    track_dependencies(*found, true);
    return true;
}

bool Renderer::update_material_binding(ResourceHandle material, const DescriptorBinding &binding) {
    const auto *found = find_persistent_resource(material);
    if (!found || material.kind != ResourceKind::Material) {
        lastError_ = "material handle is invalid";
        return false;
    }
    const auto current = std::get_if<MaterialDesc>(&found->description);
    if (!current) {
        lastError_ = "material description is invalid";
        return false;
    }
    auto updated = *current;
    const auto existing =
        std::find_if(updated.bindings.begin(), updated.bindings.end(),
                     [&binding](const DescriptorBinding &candidate) {
                         return candidate.slot == binding.slot && candidate.space == binding.space;
                     });
    if (existing == updated.bindings.end())
        updated.bindings.push_back(binding);
    else
        *existing = binding;
    return update_material(material, updated);
}

std::uint64_t Renderer::last_gpu_write(ResourceHandle handle) const noexcept {
    const auto *resource = find_persistent_resource(handle);
    return resource ? resource->gpuWrite : 0;
}

void Renderer::track_graph_writes(const RenderGraph &graph) noexcept {
    // Record before dispatch. Even a failed submission may have modified
    // earlier targets. No resource transitions or readback are required.
    for (const auto &pass : graph.passes()) {
        // Writes preserve declaration order. Read-only passes and the (often
        // very long) material/geometry tail after the last writer need no scan.
        auto remaining = pass.writes.size();
        if (!remaining) continue;
        for (const auto &access : pass.accesses) {
            const auto use = access.usage;
            const bool dataWrite = use == ResourceUsage::CopyDestination ||
                                   use == ResourceUsage::ShaderWrite ||
                                   use == ResourceUsage::StorageWrite;
            if (!dataWrite && use != ResourceUsage::DepthStencil && !is_color_attachment_usage(use))
                continue;
            if (access.resource.id < 0x80000000u) {
                if (auto *resource = find_persistent_resource(access.resource)) {
                    resource->gpuWrite = nextDataRevision_++;
                    if (dataWrite) resource->dataRevision = resource->gpuWrite;
                }
            }
            if (!--remaining) break;
        }
    }
}

std::uint64_t Renderer::retained_data_revision(ResourceHandle handle) const noexcept {
    const auto *resource = find_persistent_resource(handle);
    return resource ? resource->dataRevision : 0;
}

const ResourceDesc *Renderer::resource_description(ResourceHandle handle) const noexcept {
    const auto resource = find_persistent_resource(handle);
    return resource ? &resource->description : nullptr;
}

void Renderer::release_resource(ResourceHandle handle) {
    if (handle && (handle.kind == ResourceKind::Shader || handle.kind == ResourceKind::Pipeline)) {
        auto *resource = find_persistent_resource(handle);
        if (!resource || !resource->sharedOwners) {
            lastError_ = "release_resource requires an acquired program";
            return;
        }
        if (--resource->sharedOwners || resource->cachedOwner)
            return;
    }
    // Non-cached resources already have unique ownership. The last owner
    // still goes through the usual dependency and bindless-table checks.
    destroy_resource(handle);
}

void Renderer::destroy_resource(ResourceHandle handle) {
    if (!handle)
        return;
    const auto found = find_persistent_resource(handle);
    if (!found) {
        lastError_ = "destroy_resource received an unknown persistent resource handle";
        return;
    }
    if (found->sharedOwners) {
        if (!found->cachedOwner) {
            lastError_ = "cannot destroy a program owned by active renderers";
            return;
        }
        found->cachedOwner = false;
        return;
    }
    if (found->incomingReferences) {
        lastError_ = "cannot destroy persistent resource " + std::to_string(handle.id) +
                     " while it is referenced by another renderer resource";
        return;
    }
    if (initialized_ && backend_)
        backend_->destroy_resource(handle);
    track_dependencies(*found, false);
    if (const auto *pipeline = std::get_if<PipelineDesc>(&found->description)) {
        pipelineBindings_.erase(handle.id);
        erase_cached_program(pipelineCache_, pipeline_cache_key(*pipeline), handle);
    } else if (const auto *shader = std::get_if<ShaderDesc>(&found->description)) {
        erase_cached_program(shaderCache_, shader_cache_key(*shader, api_), handle);
    }
    const auto node = persistentIndex_.find(handle.id);
    persistentResources_.erase(node->second);
    persistentIndex_.erase(node);
}

BufferDesc *Renderer::upload_buffer(const BufferUpdate &update, bool exchange) {
    auto *found = find_persistent_resource(update.buffer);
    if (!found || update.buffer.kind != ResourceKind::Buffer) {
        lastError_ = "buffer update references an unknown persistent buffer";
        return nullptr;
    }
    auto *buffer = std::get_if<BufferDesc>(&found->description);
    if (!buffer || update.offset > buffer->size || update.data.empty() ||
        update.data.size() > buffer->size - update.offset) {
        lastError_ = "buffer update exceeds persistent buffer description";
        return nullptr;
    }
    if (exchange && (update.offset || update.data.size() != buffer->size ||
                     !buffer->retainCpuCopy || buffer->initialData.size() != buffer->size)) {
        lastError_ = "buffer exchange requires a full update and a complete retained CPU copy";
        return nullptr;
    }
    if (initialized_ && backend_ && !backend_->update_buffer(update)) {
        lastError_ = backend_->last_error();
        return nullptr;
    }
    found->dataRevision = nextDataRevision_++;
    return buffer;
}

bool Renderer::update_buffer(const BufferUpdate &update) {
    auto *buffer = upload_buffer(update, false);
    if (!buffer)
        return false;
    retain_buffer_update(*buffer, update);
    return true;
}

bool Renderer::update_buffer_and_swap(BufferUpdate &update) {
    auto *buffer = upload_buffer(update, true);
    if (!buffer)
        return false;
    buffer->initialData.swap(update.data);
    return true;
}

bool Renderer::replace_texture_mips(ResourceHandle texture, TextureDesc description) {
    auto *live = find_persistent_resource(texture);
    const auto *image = live ? std::get_if<TextureDesc>(&live->description) : nullptr;
    if (!image || texture.kind != ResourceKind::Texture2D ||
        !texture_format_is_compressed(texture_format_of(*image)) ||
        texture_format_of(*image) != texture_format_of(description) ||
        image->layers != description.layers || image->dimension != description.dimension ||
        !description.mipLevels || !description.initialData.empty() ||
        !validate_texture_desc(description, TextureCapabilities::common()) ||
        !render_detail::valid_bc_payload(description) ||
        description.initialSubresources.size() != std::size_t(description.mipLevels) * description.layers) {
        lastError_ = "streamed texture requires a complete matching BC mip chain";
        return false;
    }
    std::vector<bool> initialized(description.initialSubresources.size());
    for (const auto &sub : description.initialSubresources) {
        const auto index = sub.layer * description.mipLevels + sub.mipLevel;
        if (initialized[index]) {
            lastError_ = "duplicate streamed texture subresource";
            return false;
        }
        initialized[index] = true;
    }
    for (const auto &table : persistentBindlessTables_)
        for (const auto &entry : table.entries)
            if (entry.second.id == texture.id) {
                lastError_ = "cannot replace an image published in a bindless table";
                return false;
            }
    const auto next = register_resource(ResourceKind::Texture2D, std::move(description));
    if (!next) return false;
    if (initialized_ && backend_ && !backend_->exchange_texture_mips(texture, next)) {
        destroy_resource(next);
        lastError_ = "backend cannot exchange streamed images in this state";
        return false;
    }
    std::swap(live->description, find_persistent_resource(next)->description);
    live->dataRevision = nextDataRevision_++;
    destroy_resource(next);
    return true;
}

bool Renderer::update_texture(const TextureUpdate &update) {
    auto *found = find_persistent_resource(update.texture);
    if (!found || update.texture.kind != ResourceKind::Texture2D) {
        lastError_ = "texture update references an unknown persistent texture";
        return false;
    }
    auto *texture = std::get_if<TextureDesc>(&found->description);
    if (!texture || update.mipLevel >= texture->mipLevels || update.layer >= texture->layers) {
        lastError_ = "texture update exceeds persistent texture description";
        return false;
    }
    if (texture->sampleCount != 1 ||
        !render_detail::transfer_layout(texture_format_of(*texture), texture->width,
                                        texture->height, update)) {
        lastError_ = "texture update exceeds persistent texture description";
        return false;
    }
    if (initialized_ && backend_ && !backend_->update_texture(update)) {
        lastError_ = backend_->last_error();
        return false;
    }
    found->dataRevision = nextDataRevision_++;
    retain_texture_update(*texture, update);
    return true;
}

bool Renderer::read_texture(const TextureReadbackRequest &request, TextureReadback &result) {
    // Preserve caller-owned capacity across captures of the same viewport.
    result.width = result.height = 0;
    result.rowPitch = 0;
    result.data.clear();
    const auto *found = find_persistent_resource(request.texture);
    if (!found || request.texture.kind != ResourceKind::Texture2D) {
        lastError_ = "texture readback references an unknown persistent texture";
        return false;
    }
    const auto *texture = std::get_if<TextureDesc>(&found->description);
    if (!texture || request.mipLevel >= texture->mipLevels || request.layer >= texture->layers ||
        request.maxBytes == 0) {
        lastError_ = "texture readback request exceeds persistent texture description";
        return false;
    }
    const auto mipWidth = std::max(1u, texture->width >> request.mipLevel);
    const auto mipHeight = std::max(1u, texture->height >> request.mipLevel);
    const auto readWidth = request.width == 0 ? mipWidth : request.width;
    const auto readHeight = request.height == 0 ? mipHeight : request.height;
    const auto bytesPerPixel = texture_bytes_per_pixel(*texture);
    if (bytesPerPixel == 0 || request.x > mipWidth || request.y > mipHeight || readWidth == 0 ||
        readHeight == 0 || readWidth > mipWidth - request.x || readHeight > mipHeight - request.y ||
        readWidth > std::numeric_limits<std::size_t>::max() / bytesPerPixel ||
        readWidth * bytesPerPixel > std::numeric_limits<std::size_t>::max() / readHeight ||
        readWidth * bytesPerPixel * readHeight > request.maxBytes) {
        lastError_ = "texture readback request exceeds region or byte limit";
        return false;
    }
    if (!initialized_ || !backend_) {
        lastError_ = "texture readback requires an initialized render backend";
        return false;
    }
    backend_->clear_error();
    const bool success = backend_->read_texture(request, result);
    if (!success) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "texture readback is not supported by the active backend";
        result = {};
        return false;
    }
    if (!result.valid()) {
        lastError_ = "render backend returned an invalid texture readback result";
        result = {};
        return false;
    }
    return true;
}

bool Renderer::generate_mips(ResourceHandle texture) {
    if (!initialized_ || !backend_)
        return false;
    const auto *resource = resource_description(texture);
    const auto *image = resource ? std::get_if<TextureDesc>(resource) : nullptr;
    if (image && texture_format_is_compressed(texture_format_of(*image))) {
        lastError_ = "BC textures require precomputed mip levels";
        return false;
    }
    const bool success = backend_->generate_mips(texture);
    if (!success) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ =
                "texture mip generation is not supported by the active backend or resource";
    } else {
        auto *found = find_persistent_resource(texture);
        if (found) {
            if (auto *description = std::get_if<TextureDesc>(&found->description)) {
                found->dataRevision = nextDataRevision_++;
                description->generateMips = true;
                retain_cpu_generated_mips(*description);
            }
        }
    }
    return success;
}

BindlessTableHandle Renderer::create_bindless_table(const BindlessTableDesc &description) {
    if (description.capacity == 0 || description.type != DescriptorType::Texture) {
        lastError_ = "portable bindless tables currently require a non-zero texture capacity";
        return {};
    }
    if (!initialized_ || !backend_)
        return {};
    const auto backendTable = backend_->create_bindless_table(description);
    if (!backendTable) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "bindless descriptor tables are not supported by the active backend";
    }
    if (!backendTable)
        return {};
    const auto first = nextPersistentBindlessTable_;
    do {
        if (nextPersistentBindlessTable_ == 0)
            nextPersistentBindlessTable_ = 0x40000000u;
        const auto id = nextPersistentBindlessTable_++;
        const auto used = std::any_of(
            persistentBindlessTables_.begin(), persistentBindlessTables_.end(),
            [id](const PersistentBindlessTable &table) { return table.handle.id == id; });
        if (!used) {
            const BindlessTableHandle handle{id, 0, description.capacity};
            persistentBindlessTables_.push_back({description, handle, backendTable, {}});
            return handle;
        }
    } while (nextPersistentBindlessTable_ != first);
    backend_->destroy_bindless_table(backendTable);
    lastError_ = "persistent bindless table handle space is exhausted";
    return {};
}

bool Renderer::update_bindless(BindlessTableHandle table, std::uint32_t slot,
                               ResourceHandle resource, DescriptorType type) {
    const auto tableIt =
        std::find_if(persistentBindlessTables_.begin(), persistentBindlessTables_.end(),
                     [table](const PersistentBindlessTable &candidate) {
                         return candidate.handle.id == table.id;
                     });
    if (tableIt == persistentBindlessTables_.end() || slot >= tableIt->description.capacity) {
        lastError_ = "bindless update references an invalid table or slot";
        return false;
    }
    if (type != tableIt->description.type) {
        lastError_ = "bindless update descriptor type does not match the table type";
        return false;
    }
    auto *resourceDescription = find_persistent_resource(resource);
    if (!resourceDescription) {
        lastError_ = "bindless update references an unknown persistent resource";
        return false;
    }
    const auto *buffer = std::get_if<BufferDesc>(&resourceDescription->description);
    const auto *texture = std::get_if<TextureDesc>(&resourceDescription->description);
    const bool compatible =
        (type == DescriptorType::Sampler && resource.kind == ResourceKind::Sampler) ||
        (type == DescriptorType::Texture && resource.kind == ResourceKind::Texture2D) ||
        (type == DescriptorType::StorageTexture && resource.kind == ResourceKind::Texture2D &&
         texture && texture->storage) ||
        (type == DescriptorType::UniformBuffer && resource.kind == ResourceKind::Buffer) ||
        (type == DescriptorType::StorageBuffer && resource.kind == ResourceKind::Buffer && buffer &&
         buffer->storageBuffer) ||
        (type == DescriptorType::StructuredBuffer && resource.kind == ResourceKind::Buffer &&
         buffer && buffer->structuredBuffer && buffer->stride != 0);
    if (!compatible) {
        lastError_ = "bindless resource type is incompatible with the table descriptor type";
        return false;
    }
    if (!initialized_ || !backend_)
        return false;
    const bool success = backend_->update_bindless(tableIt->backendHandle, slot, resource, type);
    if (!success) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "bindless descriptors are not supported by the active backend";
    }
    if (success) {
        auto &previous = tableIt->entries[slot];
        if (auto *old = find_persistent_resource(previous))
            --old->incomingReferences;
        previous = resource;
        ++resourceDescription->incomingReferences;
    }
    return success;
}

void Renderer::destroy_bindless_table(BindlessTableHandle table) {
    const auto found =
        std::find_if(persistentBindlessTables_.begin(), persistentBindlessTables_.end(),
                     [table](const auto &persistent) { return persistent.handle.id == table.id; });
    if (found == persistentBindlessTables_.end())
        return;
    if (backend_ && found->backendHandle)
        backend_->destroy_bindless_table(found->backendHandle);
    for (const auto &entry : found->entries)
        if (auto *resource = find_persistent_resource(entry.second))
            --resource->incomingReferences;
    persistentBindlessTables_.erase(found);
}

void Renderer::bind_bindless_table(BindlessTableHandle table) {
    const auto found =
        std::find_if(persistentBindlessTables_.begin(), persistentBindlessTables_.end(),
                     [table](const auto &persistent) { return persistent.handle.id == table.id; });
    if (backend_ && found != persistentBindlessTables_.end())
        backend_->bind_bindless_table(found->backendHandle);
}

const RenderCapabilities Renderer::capabilities() const noexcept {
    return backend_ ? backend_->capabilities() : RenderCapabilities{};
}

const RenderStats Renderer::stats() const noexcept {
    return backend_ ? backend_->stats() : RenderStats{};
}

bool Renderer::execute_graph(RenderGraph &graph, std::string *error,
                             jobs::JobSystem *recordingJobs) {
    if (error)
        error->clear();
    if (!backend_ || !initialized_) {
        const auto reason =
            lastError_.empty() ? std::string("renderer is not initialized") : lastError_;
        if (error)
            *error = reason;
        lastError_ = reason;
        return false;
    }
    lastError_.clear();
    // The explicit backends order uploads after transient allocation and
    // before graphics consumption, so both sets can share a submission.
    if (api_ != BackendApi::DirectX12 && api_ != BackendApi::Vulkan &&
        !backend_->flush_upload_batch()) {
        lastError_ = backend_->last_error();
        if (error)
            *error = lastError_;
        return false;
    }
    std::string executionError;
    track_graph_writes(graph);
    graph.execute(*backend_, &executionError, {}, recordingJobs);
    if (!executionError.empty() || graph.diagnostics().executionFailed) {
        lastError_ = executionError.empty() ? graph.diagnostics().lastError : executionError;
        if (error)
            *error = lastError_;
        return false;
    }
    if (!backend_->last_error().empty()) {
        lastError_ = backend_->last_error();
        if (error)
            *error = lastError_;
        return false;
    }
    return true;
}

void Renderer::request_ui_capture() noexcept {
    if (backend_ && initialized_)
        backend_->request_ui_capture();
}

void Renderer::wait_idle() noexcept {
    if (backend_ && initialized_)
        backend_->wait_idle();
}

void Renderer::submit(jobs::JobSystem *recordingJobs) {
    lastError_.clear();
    const auto clear_overlay_submission = [this]() {
        imguiDrawData_ = nullptr;
        if (backend_ && initialized_)
            backend_->set_editor_viewport({});
        editorFrameActive_ = false;
        editorViewport_ = {};
    };
    if (!backend_) {
        clear_overlay_submission();
        return;
    }
    const auto device = backend_->capabilities();
    if (!initialized_ || !device.deviceReady || device.deviceState == RenderDeviceState::Lost) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "render submission skipped because the device is lost or unavailable";
        clear_overlay_submission();
        return;
    }
    if (device.deviceState == RenderDeviceState::NeedsResize) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "render submission skipped until the swapchain is resized";
        clear_overlay_submission();
        return;
    }
    // The explicit backends order uploads after transient allocation and
    // before graphics consumption, so both sets can share a submission.
    if (api_ != BackendApi::DirectX12 && api_ != BackendApi::Vulkan &&
        !backend_->flush_upload_batch()) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "render upload batch submission failed";
        clear_overlay_submission();
        return;
    }
    auto *drawData = imguiDrawData_;
    const bool hasEditorSceneColorWrites = editorFrameActive_ && graph_has_color_writes(graph_);
    auto presentAccessCount = (editorFrameActive_ || drawData) ? graph_present_access_count(graph_) : 0;
    const auto replace_with_editor_diagnostic = [this, &presentAccessCount](std::string reason) {
        presentAccessCount = 0;
        lastError_ = std::move(reason);
        graph_.reset();
        graph_.add_pass(
            "editor_viewport_diagnostic_present", {}, {},
            [](IRenderBackend &, const RenderPassContext &) {}, RenderQueue::Graphics, true, false);
    };
    if (editorFrameActive_ && presentAccessCount > 1) {
        replace_with_editor_diagnostic(
            "editor submission rejected: more than one Present access was declared");
    } else if (hasEditorSceneColorWrites && !editorViewport_.enabled) {
        replace_with_editor_diagnostic(
            "editor scene submission rejected: no RenderView viewport/scissor seam was declared");
    } else if (hasEditorSceneColorWrites && editorViewport_.enabled) {
        if (!device.supportsEditorViewportScissor) {
            replace_with_editor_diagnostic("editor scene submission rejected: active backend "
                                           "cannot enforce viewport/scissor seam");
        } else if (!backend_->set_editor_viewport(editorViewport_)) {
            auto error = backend_->last_error();
            replace_with_editor_diagnostic(
                error.empty()
                    ? "editor scene submission rejected: backend refused viewport/scissor seam"
                    : "editor scene submission rejected: " + error);
        }
    }
    // A UI-only editor frame still needs a terminal graphics batch so the
    // backend can execute the overlay and present the swapchain. This keeps
    // the editor independent from sample/game render callbacks while leaving
    // an authored Present pass untouched when one already exists.
    if (drawData && !presentAccessCount) {
        graph_.add_pass(
            "ui_overlay_present", {}, {}, [](IRenderBackend &, const RenderPassContext &) {},
            RenderQueue::Graphics, true, false);
    }
    track_graph_writes(graph_);
    graph_.execute(
        *backend_, &lastError_,
        [drawData](IRenderBackend &backend) {
            if (drawData)
                backend.render_imgui(drawData);
        },
        recordingJobs);
    clear_overlay_submission();
    if (lastError_.empty() && backend_)
        lastError_ = backend_->last_error();
    if (lastError_.empty() && backend_ &&
        backend_->capabilities().deviceState == RenderDeviceState::Lost) {
        lastError_ = backend_->last_error();
        if (lastError_.empty())
            lastError_ = "render backend lost the device during submission";
    }
}
} // namespace shinkou::render
