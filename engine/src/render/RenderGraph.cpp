#include "shinkou/render/RenderGraph.h"
#include "shinkou/render/RenderGraphScheduler.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <queue>

namespace shinkou::render {
namespace {
bool is_write_usage(ResourceUsage usage) {
    return usage == ResourceUsage::ShaderWrite || usage == ResourceUsage::StorageWrite ||
           (usage >= ResourceUsage::ColorAttachment0 && usage <= ResourceUsage::ColorAttachment7) ||
           usage == ResourceUsage::DepthStencil || usage == ResourceUsage::CopyDestination;
}

std::uint32_t color_attachment_index(ResourceUsage usage) {
    if (usage < ResourceUsage::ColorAttachment0 || usage > ResourceUsage::ColorAttachment7)
        return UINT32_MAX;
    return static_cast<std::uint32_t>(usage) -
           static_cast<std::uint32_t>(ResourceUsage::ColorAttachment0);
}

bool usage_matches_kind(ResourceKind kind, ResourceUsage usage) {
    switch (kind) {
    case ResourceKind::Texture2D:
        return usage == ResourceUsage::ShaderRead || usage == ResourceUsage::ShaderWrite ||
               usage == ResourceUsage::StorageRead || usage == ResourceUsage::StorageWrite ||
               (usage >= ResourceUsage::ColorAttachment0 &&
                usage <= ResourceUsage::ColorAttachment7) ||
               usage == ResourceUsage::CopySource || usage == ResourceUsage::CopyDestination ||
               usage == ResourceUsage::Present;
    case ResourceKind::DepthStencil:
        return usage == ResourceUsage::ShaderRead || usage == ResourceUsage::ShaderWrite ||
               usage == ResourceUsage::StorageRead || usage == ResourceUsage::StorageWrite ||
               usage == ResourceUsage::DepthStencil || usage == ResourceUsage::CopySource ||
               usage == ResourceUsage::CopyDestination;
    case ResourceKind::Buffer:
        return usage == ResourceUsage::ShaderRead || usage == ResourceUsage::ShaderWrite ||
               usage == ResourceUsage::StorageRead || usage == ResourceUsage::StorageWrite ||
               usage == ResourceUsage::UniformBuffer || usage == ResourceUsage::VertexBuffer ||
               usage == ResourceUsage::IndexBuffer || usage == ResourceUsage::IndirectArguments ||
               usage == ResourceUsage::CopySource || usage == ResourceUsage::CopyDestination;
    case ResourceKind::Sampler:
    case ResourceKind::Shader:
    case ResourceKind::Pipeline:
    case ResourceKind::Material:
        return usage == ResourceUsage::ShaderRead;
    }
    return false;
}

bool requires_storage(ResourceUsage usage) {
    return usage == ResourceUsage::ShaderWrite || usage == ResourceUsage::StorageRead ||
           usage == ResourceUsage::StorageWrite;
}

bool requires_physical_state(ResourceKind kind) {
    return kind == ResourceKind::Texture2D || kind == ResourceKind::DepthStencil ||
           kind == ResourceKind::Buffer;
}

bool description_matches_kind(ResourceKind kind, const ResourceDesc &description) {
    switch (kind) {
    case ResourceKind::Texture2D:
    case ResourceKind::DepthStencil:
        return std::holds_alternative<TextureDesc>(description);
    case ResourceKind::Buffer:
        return std::holds_alternative<BufferDesc>(description);
    case ResourceKind::Shader:
        return std::holds_alternative<ShaderDesc>(description);
    case ResourceKind::Pipeline:
        return std::holds_alternative<PipelineDesc>(description);
    case ResourceKind::Material:
        return std::holds_alternative<MaterialDesc>(description);
    case ResourceKind::Sampler:
        return std::holds_alternative<SamplerDesc>(description);
    }
    return false;
}

bool same_resource(ResourceHandle left, ResourceHandle right) {
    return left.id == right.id && left.kind == right.kind;
}

bool has_present_access(const RenderGraph::Pass &pass) {
    return std::any_of(
        pass.accesses.begin(), pass.accesses.end(),
        [](const ResourceAccess &access) { return access.usage == ResourceUsage::Present; });
}
} // namespace

ResourceHandle RenderGraph::allocate_resource(ResourceKind kind) noexcept {
    while (nextResource_ != 0u && resourceIndices_.count(nextResource_))
        ++nextResource_;
    if (nextResource_ == 0u)
        return {};
    return {nextResource_++, kind};
}

void RenderGraph::append_resource(ResourceNode node) {
    resources_.push_back(std::move(node));
    try {
        resourceIndices_.emplace(resources_.back().handle.id, resources_.size() - 1);
    } catch (...) {
        resources_.pop_back();
        throw;
    }
    compiled_ = false;
}

const RenderGraph::ResourceNode *RenderGraph::find_resource(ResourceHandle handle) const noexcept {
    const auto it = resourceIndices_.find(handle.id);
    if (it == resourceIndices_.end() || resources_[it->second].handle.kind != handle.kind)
        return nullptr;
    return &resources_[it->second];
}

ResourceHandle RenderGraph::create_texture(const TextureDesc &description) {
    if (description.width == 0 || description.height == 0 || description.layers == 0)
        return {};
    const auto fullMipCount = texture_full_mip_count(description);
    if (description.mipLevels > fullMipCount)
        return {};
    auto normalized = description;
    if (normalized.mipLevels == 0)
        normalized.mipLevels = fullMipCount;
    const auto handle = allocate_resource(ResourceKind::Texture2D);
    if (!handle)
        return {};
    append_resource({handle, handle, std::move(normalized), false});
    return handle;
}

ResourceHandle RenderGraph::create_sampler(const SamplerDesc &description) {
    const auto handle = allocate_resource(ResourceKind::Sampler);
    if (!handle)
        return {};
    append_resource({handle, handle, description, false});
    return handle;
}

void RenderGraph::import_resource(ResourceHandle handle, const ResourceDesc &description) {
    if (!handle)
        return;
    if (!description_matches_kind(handle.kind, description))
        return;
    const auto found = resourceIndices_.find(handle.id);
    if (found != resourceIndices_.end()) {
        auto &existing = resources_[found->second];
        if (!existing.external || existing.handle.kind != handle.kind)
            return;
        existing.description = resource_metadata(description);
        compiled_ = false;
        return;
    }
    append_resource({handle, handle, resource_metadata(description), true});
}

void RenderGraph::import_texture(ResourceHandle handle, const TextureDesc &description) {
    if (handle.kind != ResourceKind::Texture2D)
        return;
    // Avoid copying the upload into the implicit ResourceDesc conversion.
    import_resource(handle, texture_metadata(description));
}

ResourceHandle RenderGraph::create_depth_stencil(const TextureDesc &description) {
    if (description.width == 0 || description.height == 0 || description.layers == 0)
        return {};
    const auto fullMipCount = texture_full_mip_count(description);
    if (description.mipLevels > fullMipCount)
        return {};
    auto normalized = description;
    normalized.depthStencil = true;
    if (normalized.mipLevels == 0)
        normalized.mipLevels = fullMipCount;
    const auto handle = allocate_resource(ResourceKind::DepthStencil);
    if (!handle)
        return {};
    append_resource({handle, handle, std::move(normalized), false});
    return handle;
}

ResourceHandle RenderGraph::create_buffer(const BufferDesc &description) {
    if (description.size == 0 || (description.structuredBuffer && description.stride == 0))
        return {};
    const auto handle = allocate_resource(ResourceKind::Buffer);
    if (!handle)
        return {};
    append_resource({handle, handle, description, false});
    return handle;
}

ResourceHandle RenderGraph::create_shader(const ShaderDesc &description) {
    const auto handle = allocate_resource(ResourceKind::Shader);
    if (!handle)
        return {};
    append_resource({handle, handle, description, false});
    return handle;
}

ResourceHandle RenderGraph::create_pipeline(const PipelineDesc &description) {
    std::string error;
    if (!validate_pipeline_state(description, error))
        return {};
    const auto handle = allocate_resource(ResourceKind::Pipeline);
    if (!handle)
        return {};
    append_resource({handle, handle, description, false});
    return handle;
}

ResourceHandle RenderGraph::create_material(const MaterialDesc &description) {
    const auto handle = allocate_resource(ResourceKind::Material);
    if (!handle)
        return {};
    append_resource({handle, handle, description, false});
    return handle;
}

bool RenderGraph::contains_resource(ResourceHandle handle) const noexcept {
    return find_resource(handle) != nullptr;
}

bool RenderGraph::is_external_resource(ResourceHandle handle) const noexcept {
    const auto *resource = find_resource(handle);
    return resource && resource->external;
}

ResourceHandle RenderGraph::physical_resource(ResourceHandle logical) const noexcept {
    const auto *resource = find_resource(logical);
    return resource ? resource->physicalHandle : ResourceHandle{};
}

std::size_t RenderGraph::add_pass(std::string name, std::vector<ResourceHandle> reads,
                                  std::vector<ResourceHandle> writes, PassCallback callback,
                                  RenderQueue queue, bool sideEffect, bool clearAttachments) {
    std::vector<ResourceAccess> accesses;
    accesses.reserve(reads.size() + writes.size());
    for (const auto resource : reads)
        accesses.push_back({resource, ResourceUsage::ShaderRead});
    for (const auto resource : writes)
        accesses.push_back({resource, ResourceUsage::ColorAttachment});
    passes_.push_back({std::move(name), std::move(reads), std::move(writes), std::move(accesses),
                       std::move(callback), queue, sideEffect, clearAttachments});
    compiled_ = false;
    return passes_.size() - 1;
}

std::size_t RenderGraph::add_pass(std::string name, std::vector<ResourceAccess> accesses,
                                  PassCallback callback, RenderQueue queue, bool sideEffect,
                                  bool clearAttachments) {
    std::vector<ResourceHandle> reads;
    std::vector<ResourceHandle> writes;
    for (const auto access : accesses) {
        const bool write = is_write_usage(access.usage);
        (write ? writes : reads).push_back(access.resource);
    }
    passes_.push_back({std::move(name), std::move(reads), std::move(writes), std::move(accesses),
                       std::move(callback), queue, sideEffect, clearAttachments});
    compiled_ = false;
    return passes_.size() - 1;
}

bool RenderGraph::compile(std::string *error) {
    const auto compileStart = std::chrono::steady_clock::now();
    const std::size_t count = passes_.size();
    if (error)
        error->clear();
    compiled_ = false;
    compiledDependencies_.clear();
    transientOrder_.clear();
    executionOrder_.clear();
    transitions_.clear();
    queueDependencies_.clear();
    queueBatches_.clear();
    passTimings_.clear();
    aliasPlan_ = {};
    diagnostics_ = {};
    for (auto &resource : resources_)
        resource.physicalHandle = resource.handle;
    diagnostics_.passCount = count;
    diagnostics_.resourceCount = resources_.size();
    const auto fail_compile = [&](std::string message, bool validation = true) {
        if (error)
            *error = message;
        diagnostics_.lastError = std::move(message);
        if (validation)
            ++diagnostics_.validationErrorCount;
        diagnostics_.compileNanoseconds =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - compileStart)
                                           .count());
        return false;
    };
    std::vector<std::vector<std::size_t>> edges(count);
    std::vector<std::size_t> indegree(count, 0);
    std::unordered_map<std::uint32_t, std::size_t> lastWriter;
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> readersSinceWrite;
    std::size_t presentPassIndex = static_cast<std::size_t>(-1);
    const auto addEdge = [&](std::size_t from, std::size_t to) {
        if (from == to)
            return;
        if (std::find(edges[from].begin(), edges[from].end(), to) == edges[from].end()) {
            edges[from].push_back(to);
            ++indegree[to];
        }
    };

    // Each resource has one dense slot. Reuse it to check uniqueness without
    // building a hash table for every pass, including large mesh batches.
    std::vector<std::size_t> lastAccessPass(resources_.size(), count);
    for (std::size_t i = 0; i < count; ++i) {
        if (passes_[i].queue != RenderQueue::Graphics &&
            passes_[i].queue != RenderQueue::Compute && passes_[i].queue != RenderQueue::Copy)
            return fail_compile("pass '" + passes_[i].name + "' uses an invalid render queue");
        std::size_t readIndex = 0, writeIndex = 0;
        for (const auto access : passes_[i].accesses) {
            const auto found = resourceIndices_.find(access.resource.id);
            if (found == resourceIndices_.end()) {
                return fail_compile(
                    "pass '" + passes_[i].name +
                    "' accesses unknown resource id=" + std::to_string(access.resource.id) +
                    " kind=" + std::to_string(static_cast<std::uint32_t>(access.resource.kind)));
            }
            const auto *resource = &resources_[found->second];
            if (resource->handle.kind != access.resource.kind) {
                return fail_compile("pass '" + passes_[i].name + "' accesses resource " +
                                    std::to_string(access.resource.id) +
                                    " with the wrong resource kind");
            }
            if (const auto *texture = std::get_if<TextureDesc>(&resource->description)) {
                const auto colorAttachment = color_attachment_index(access.usage) != UINT32_MAX;
                if (colorAttachment && !texture->renderTarget) {
                    return fail_compile("pass '" + passes_[i].name +
                                        "' uses a texture without renderTarget capability");
                }
                if (requires_storage(access.usage) && !texture->storage) {
                    return fail_compile("pass '" + passes_[i].name +
                                        "' uses a texture without storage capability");
                }
            } else if (const auto *buffer = std::get_if<BufferDesc>(&resource->description)) {
                if (requires_storage(access.usage) &&
                    (access.usage == ResourceUsage::ShaderWrite ||
                     access.usage == ResourceUsage::StorageWrite) &&
                    !buffer->storageBuffer) {
                    return fail_compile("pass '" + passes_[i].name +
                                        "' writes a buffer without storage capability");
                }
            }
            if (access.usage == ResourceUsage::Unknown ||
                !usage_matches_kind(resource->handle.kind, access.usage)) {
                return fail_compile("pass '" + passes_[i].name + "' uses resource " +
                                    std::to_string(access.resource.id) +
                                    " with an incompatible usage");
            }
            if (passes_[i].queue == RenderQueue::Compute &&
                (color_attachment_index(access.usage) != UINT32_MAX ||
                 access.usage == ResourceUsage::DepthStencil ||
                 access.usage == ResourceUsage::VertexBuffer ||
                 access.usage == ResourceUsage::IndexBuffer ||
                 access.usage == ResourceUsage::Present)) {
                return fail_compile("pass '" + passes_[i].name +
                                    "' uses a graphics-only resource usage on the compute queue");
            }
            if (passes_[i].queue == RenderQueue::Copy &&
                access.usage != ResourceUsage::CopySource &&
                access.usage != ResourceUsage::CopyDestination) {
                return fail_compile("pass '" + passes_[i].name +
                                    "' uses a non-copy resource usage on the copy queue");
            }
            const bool write = is_write_usage(access.usage);
            const auto &declared = write ? passes_[i].writes : passes_[i].reads;
            auto &index = write ? writeIndex : readIndex;
            if (index >= declared.size() || !same_resource(declared[index++], access.resource))
                return fail_compile("pass '" + passes_[i].name +
                                    "' access declaration is inconsistent with its reads/writes");
            if (lastAccessPass[found->second] == i)
                return fail_compile("pass '" + passes_[i].name + "' accesses resource " +
                                    std::to_string(access.resource.id) + " more than once");
            lastAccessPass[found->second] = i;
        }
        if (readIndex != passes_[i].reads.size() || writeIndex != passes_[i].writes.size())
            return fail_compile("pass '" + passes_[i].name +
                                "' read/write declarations are inconsistent with its accesses");
        if (has_present_access(passes_[i])) {
            if (passes_[i].queue != RenderQueue::Graphics) {
                return fail_compile("pass '" + passes_[i].name +
                                    "' presents on a non-graphics queue");
            }
            if (!passes_[i].writes.empty()) {
                return fail_compile("pass '" + passes_[i].name +
                                    "' must not write resources while presenting");
            }
            if (presentPassIndex != static_cast<std::size_t>(-1)) {
                return fail_compile("render graph contains more than one present pass");
            }
            presentPassIndex = i;
        }
        bool colorGap = false;
        for (std::uint32_t colorIndex = 0; colorIndex < 8; ++colorIndex) {
            const auto usage = static_cast<ResourceUsage>(
                static_cast<std::uint32_t>(ResourceUsage::ColorAttachment0) + colorIndex);
            const bool present = std::any_of(
                passes_[i].accesses.begin(), passes_[i].accesses.end(),
                [usage](const ResourceAccess &access) { return access.usage == usage; });
            if (!present) {
                colorGap = true;
            } else if (colorGap) {
                return fail_compile("pass '" + passes_[i].name +
                                    "' has a sparse color attachment list");
            }
        }
        for (const auto resource : passes_[i].reads) {
            const auto it = lastWriter.find(resource.id);
            if (it != lastWriter.end() && it->second != i) {
                addEdge(it->second, i);
            }
            readersSinceWrite[resource.id].push_back(i);
        }
        for (const auto resource : passes_[i].writes) {
            const auto it = lastWriter.find(resource.id);
            if (it != lastWriter.end() && it->second != i) {
                addEdge(it->second, i);
            }
            for (const auto reader : readersSinceWrite[resource.id])
                addEdge(reader, i);
            readersSinceWrite[resource.id].clear();
            lastWriter[resource.id] = i;
        }
    }

    for (const auto &dependency : explicitDependencies_) {
        if (dependency.producer >= count || dependency.consumer >= count ||
            dependency.producer == dependency.consumer)
            return fail_compile("render graph has an invalid explicit pass dependency");
        addEdge(dependency.producer, dependency.consumer);
    }
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
    for (std::size_t i = 0; i < count; ++i)
        if (indegree[i] == 0)
            ready.push(i);
    executionOrder_.clear();
    while (!ready.empty()) {
        const auto node = ready.top();
        ready.pop();
        executionOrder_.push_back(node);
        for (const auto next : edges[node])
            if (--indegree[next] == 0)
                ready.push(next);
    }

    if (executionOrder_.size() != count) {
        return fail_compile("render graph contains a dependency cycle", false);
    }
    // Every successor has a final liveness value when its producer is visited.
    // This also handles explicit dependencies that reverse insertion order.
    std::vector<bool> livePasses(count, false);
    for (auto it = executionOrder_.rbegin(); it != executionOrder_.rend(); ++it) {
        const auto index = *it;
        const auto &pass = passes_[index];
        livePasses[index] =
            pass.sideEffect || index == presentPassIndex ||
            std::any_of(pass.writes.begin(), pass.writes.end(),
                        [this](ResourceHandle handle) { return is_external_resource(handle); }) ||
            std::any_of(edges[index].begin(), edges[index].end(),
                        [&](std::size_t consumer) { return livePasses[consumer]; });
    }
    executionOrder_.erase(
        std::remove_if(executionOrder_.begin(), executionOrder_.end(),
                       [&](std::size_t pass) { return !livePasses[pass]; }),
        executionOrder_.end());
    diagnostics_.culledPassCount = count - executionOrder_.size();
    if (presentPassIndex != static_cast<std::size_t>(-1)) {
        if (std::find(executionOrder_.begin(), executionOrder_.end(), presentPassIndex) ==
                executionOrder_.end() ||
            executionOrder_.back() != presentPassIndex) {
            return fail_compile("present pass must be the terminal render graph pass");
        }
    }
    diagnostics_.crossQueueDependencyCount = 0;
    diagnostics_.graphicsPassCount = 0;
    diagnostics_.computePassCount = 0;
    diagnostics_.copyPassCount = 0;
    queueDependencies_.clear();
    for (const auto passIndex : executionOrder_) {
        if (passes_[passIndex].queue == RenderQueue::Graphics)
            ++diagnostics_.graphicsPassCount;
        else if (passes_[passIndex].queue == RenderQueue::Compute)
            ++diagnostics_.computePassCount;
        else
            ++diagnostics_.copyPassCount;
    }
    for (const auto producer : executionOrder_) {
        for (const auto consumer : edges[producer]) {
            if (!livePasses[consumer])
                continue;
            compiledDependencies_.push_back({producer, consumer});
            if (passes_[producer].queue == passes_[consumer].queue)
                continue;
            ResourceHandle dependencyResource{};
            for (const auto producerAccess : passes_[producer].accesses) {
                for (const auto consumerAccess : passes_[consumer].accesses) {
                    if (producerAccess.resource.id != consumerAccess.resource.id ||
                        (!is_write_usage(producerAccess.usage) &&
                         !is_write_usage(consumerAccess.usage)))
                        continue;
                    dependencyResource = producerAccess.resource;
                    break;
                }
                if (dependencyResource)
                    break;
            }
            queueDependencies_.push_back({producer, consumer, passes_[producer].queue,
                                          passes_[consumer].queue, dependencyResource});
        }
    }
    diagnostics_.crossQueueDependencyCount = queueDependencies_.size();
    std::vector<std::uint32_t> passToBatch(count, UINT32_MAX);
    for (const auto passIndex : executionOrder_) {
        if (queueBatches_.empty() || queueBatches_.back().queue != passes_[passIndex].queue) {
            queueBatches_.push_back({static_cast<std::uint32_t>(queueBatches_.size()),
                                     passes_[passIndex].queue,
                                     {},
                                     {}});
        }
        auto &batch = queueBatches_.back();
        batch.passIndices.push_back(passIndex);
        passToBatch[passIndex] = batch.index;
    }
    for (const auto &dependency : queueDependencies_) {
        const auto producer = passToBatch[dependency.producerPass];
        const auto consumer = passToBatch[dependency.consumerPass];
        auto &waits = queueBatches_[consumer].waitBatches;
        if (std::find(waits.begin(), waits.end(), producer) == waits.end())
            waits.push_back(producer);
    }

    // Pass order alone does not serialize independent queues. Track the last
    // batch on each queue covered by FIFO submission and transitive waits.
    // Batch numbers are one-based here, so zero means no ordering guarantee.
    constexpr std::size_t queueCount = static_cast<std::size_t>(RenderQueue::Copy) + 1;
    using QueueProgress = std::array<std::uint32_t, queueCount>;
    struct AliasLifetime {
        QueueProgress lastUse{};
        QueueProgress orderedThrough{};
    };
    std::vector<QueueProgress> batchProgress;
    std::vector<AliasLifetime> aliasLifetimes;
    if (queueBatches_.size() > 1) {
        std::array<QueueProgress, queueCount> submitted{};
        batchProgress.reserve(queueBatches_.size());
        for (const auto &batch : queueBatches_) {
            const auto queue = static_cast<std::size_t>(batch.queue);
            auto &progress = submitted[queue];
            for (const auto wait : batch.waitBatches) {
                if (wait >= batch.index)
                    return fail_compile("render queue wait does not precede its consumer");
                for (std::size_t i = 0; i < queueCount; ++i)
                    progress[i] = std::max(progress[i], batchProgress[wait][i]);
            }
            progress[queue] = batch.index + 1;
            batchProgress.push_back(progress);
        }
    }
    const auto hash_combine = [](std::uint64_t seed, std::uint64_t value) {
        return seed ^ (value + 0x9e3779b97f4a7c15ull + (seed << 6u) + (seed >> 2u));
    };
    const auto compatibility_key = [&hash_combine](const ResourceDesc &description) {
        std::uint64_t key = 0xcbf29ce484222325ull;
        if (const auto *texture = std::get_if<TextureDesc>(&description)) {
            key = hash_combine(key, texture->width);
            key = hash_combine(key, texture->height);
            key = hash_combine(key, texture->layers);
            key = hash_combine(key, texture->mipLevels);
            key = hash_combine(key, std::hash<std::string>{}(texture->format));
            key = hash_combine(key, texture->renderTarget);
            key = hash_combine(key, texture->generateMips);
            key = hash_combine(key, texture->hdr);
            key = hash_combine(key, std::hash<std::string>{}(texture->colorSpace));
            key = hash_combine(key, texture->storage);
            key = hash_combine(key, static_cast<std::uint64_t>(texture->dimension));
            key = hash_combine(key, texture->depth);
            key = hash_combine(key, static_cast<std::uint64_t>(texture->formatKind));
            key = hash_combine(key, texture->sampleCount);
            key = hash_combine(key, texture->resolve);
            key = hash_combine(key, static_cast<std::uint64_t>(texture->resolveMode));
            key = hash_combine(key, texture->depthStencil);
        } else if (const auto *buffer = std::get_if<BufferDesc>(&description)) {
            key = hash_combine(key, buffer->size);
            key = hash_combine(key, buffer->stride);
            key = hash_combine(key, buffer->vertexBuffer);
            key = hash_combine(key, buffer->indexBuffer);
            key = hash_combine(key, buffer->indirectBuffer);
            key = hash_combine(key, buffer->structuredBuffer);
            key = hash_combine(key, buffer->storageBuffer);
            key = hash_combine(key, buffer->uniformBuffer);
        }
        return key;
    };
    // A material can be the only direct access to a graph-owned pipeline,
    // sampler or descriptor array. Retain those dependencies as well.
    std::vector<bool> liveResources(resources_.size(), false);
    const auto retain = [&](auto &self, ResourceHandle handle) -> void {
        if (!handle)
            return;
        const auto found = resourceIndices_.find(handle.id);
        if (found == resourceIndices_.end() || liveResources[found->second])
            return;
        const auto &node = resources_[found->second];
        if (node.handle.kind != handle.kind)
            return;
        liveResources[found->second] = true;
        if (const auto *material = std::get_if<MaterialDesc>(&node.description)) {
            self(self, material->pipeline);
            for (const auto &binding : material->bindings) {
                self(self, binding.resource);
                for (const auto element : binding.resources)
                    self(self, element);
            }
        } else if (const auto *pipeline = std::get_if<PipelineDesc>(&node.description)) {
            for (const auto shader :
                 {pipeline->vertexShader, pipeline->fragmentShader, pipeline->computeShader})
                self(self, ResourceHandle{shader, ResourceKind::Shader});
        }
    };
    std::vector<TransientResourceRequest> aliasRequests;
    const auto noRequest = resources_.size();
    std::vector<std::size_t> aliasRequestIndices(resources_.size(), noRequest);
    for (std::size_t order = 0; order < executionOrder_.size(); ++order) {
        const auto &pass = passes_[executionOrder_[order]];
        for (const auto access : pass.accesses) {
            const auto index = resourceIndices_.at(access.resource.id);
            const auto *node = &resources_[index];
            if (!requires_physical_state(node->handle.kind)) {
                retain(retain, access.resource);
                continue;
            }
            liveResources[index] = true;
            if (node->external)
                continue;
            // All resources are initialized before pass execution. Reusing a
            // physical allocation for distinct initial payloads would make
            // later passes read the first resource's constants/texture data.
            // Aliasing initialized resources requires a first-use upload,
            // which is deliberately not part of this allocator's contract.
            if (const auto *buffer = std::get_if<BufferDesc>(&node->description);
                buffer && !buffer->initialData.empty())
                continue;
            if (const auto *texture = std::get_if<TextureDesc>(&node->description);
                texture && (!texture->initialData.empty() || !texture->initialSubresources.empty()))
                continue;
            auto &requestIndex = aliasRequestIndices[index];
            if (requestIndex == noRequest) {
                TransientResourceRequest request;
                request.resourceId = node->handle.id;
                if (const auto *texture = std::get_if<TextureDesc>(&node->description)) {
                    if (!texture_storage_bytes(*texture, request.size)) {
                        return fail_compile(
                            "invalid or overflowing transient texture size for resource " +
                            std::to_string(node->handle.id));
                    }
                } else if (const auto *buffer = std::get_if<BufferDesc>(&node->description)) {
                    request.size = buffer->size;
                }
                request.alignment = 256;
                request.compatibilityKey = compatibility_key(node->description);
                const auto kindKey = static_cast<std::uint64_t>(node->handle.kind) << 24u;
                request.memoryType =
                    static_cast<GpuMemoryType>((request.compatibilityKey ^ kindKey) & 0xffffffffu);
                request.firstUse = order;
                request.lastUse = order;
                request.firstPass = executionOrder_[order];
                request.lastPass = executionOrder_[order];
                requestIndex = aliasRequests.size();
                aliasRequests.push_back(request);
                if (!batchProgress.empty())
                    aliasLifetimes.emplace_back();
            } else {
                auto &request = aliasRequests[requestIndex];
                request.lastUse = order;
                request.lastPass = executionOrder_[order];
            }
            if (!batchProgress.empty()) {
                const auto batch = passToBatch[executionOrder_[order]];
                auto &lifetime = aliasLifetimes[requestIndex];
                lifetime.lastUse[static_cast<std::size_t>(pass.queue)] = batch + 1;
                if (aliasRequests[requestIndex].firstUse == order) {
                    lifetime.orderedThrough = batchProgress[batch];
                } else {
                    for (std::size_t i = 0; i < queueCount; ++i)
                        lifetime.orderedThrough[i] =
                            std::min(lifetime.orderedThrough[i], batchProgress[batch][i]);
                }
            }
        }
    }
    TransientAliasPlanOptions aliasOptions;
    aliasOptions.canAlias = [&](const TransientResourceRequest &previous,
                                const TransientResourceRequest &next) {
        if (previous.compatibilityKey != next.compatibilityKey)
            return false;
        // The allocator already enforces non-overlapping pass ranges within
        // a batch. Across queues every use of the old owner must precede every
        // use of the new one, including concurrent readers on either side.
        if (batchProgress.empty())
            return true;
        const auto lifetime = [&](std::uint64_t id) -> const AliasLifetime & {
            const auto index = resourceIndices_.at(static_cast<std::uint32_t>(id));
            return aliasLifetimes[aliasRequestIndices[index]];
        };
        const auto &last = lifetime(previous.resourceId).lastUse;
        const auto &ordered = lifetime(next.resourceId).orderedThrough;
        for (std::size_t i = 0; i < queueCount; ++i)
            if (last[i] > ordered[i])
                return false;
        return true;
    };
    GpuMemoryAllocator aliasPlanner;
    aliasPlan_ = aliasPlanner.plan_transient_aliases(aliasRequests, aliasOptions);
    if (!aliasPlan_.valid) {
        return fail_compile(aliasPlan_.error.empty() ? "transient resource alias planning failed"
                                                     : aliasPlan_.error);
    }
    for (const auto &assignment : aliasPlan_.assignments) {
        const auto logical = static_cast<std::uint32_t>(assignment.resourceId);
        const auto physical = aliasPlan_.slots[assignment.slotIndex].physicalResourceId;
        resources_[resourceIndices_.at(logical)].physicalHandle.id =
            static_cast<std::uint32_t>(physical);
    }
    // Construct only live transients. All physical handles precede aliases, so
    // the reverse of a successfully created prefix is always safe to retire.
    for (std::size_t index = 0; index < resources_.size(); ++index) {
        const auto &resource = resources_[index];
        if (!liveResources[index] || resource.external)
            continue;
        const bool alias = resource.physicalHandle.id != resource.handle.id;
        if (!alias)
            transientOrder_.push_back(index);
        if (resource.handle.kind == ResourceKind::Texture2D) {
            if (alias)
                ++diagnostics_.aliasedTextureCount;
            else
                ++diagnostics_.physicalTextureCount;
        } else if (resource.handle.kind == ResourceKind::Buffer) {
            if (alias)
                ++diagnostics_.aliasedBufferCount;
            else
                ++diagnostics_.physicalBufferCount;
        }
    }
    if (aliasPlan_.aliasCount) {
        for (std::size_t index = 0; index < resources_.size(); ++index)
            if (resources_[index].physicalHandle.id != resources_[index].handle.id)
                transientOrder_.push_back(index);
    }
    std::vector<ResourceUsage> previousUsage(resources_.size(), ResourceUsage::Unknown);
    for (const auto passIndex : executionOrder_) {
        bool hdr = false;
        for (const auto access : passes_[passIndex].accesses) {
            if (!requires_physical_state(access.resource.kind))
                continue;
            const auto index = resourceIndices_.at(access.resource.id);
            const auto &resource = resources_[index];
            const auto *texture = std::get_if<TextureDesc>(&resource.description);
            hdr = hdr || (texture && texture->hdr);
            const auto physicalIndex = resource.physicalHandle.id == resource.handle.id
                                           ? index
                                           : resourceIndices_.at(resource.physicalHandle.id);
            auto &previous = previousUsage[physicalIndex];
            const bool orderedStorageWrite = access.usage == ResourceUsage::StorageWrite ||
                                             access.usage == ResourceUsage::ShaderWrite;
            if (previous != access.usage || orderedStorageWrite)
                transitions_.push_back({access.resource, previous, access.usage, passIndex});
            previous = access.usage;
        }
        if (hdr)
            ++diagnostics_.hdrPassCount;
    }
    diagnostics_.plannedTransitionCount = transitions_.size();
    diagnostics_.compileNanoseconds =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - compileStart)
                                       .count());
    compiled_ = true;
    return true;
}

bool RenderGraph::set_depth_clear(std::size_t passIndex, bool clearDepth) {
    if (passIndex >= passes_.size())
        return false;
    passes_[passIndex].clearDepthAttachments = clearDepth;
    return true;
}

bool RenderGraph::set_command_recorder(std::size_t passIndex, RecordCallback recorder) {
    if (passIndex >= passes_.size())
        return false;
    passes_[passIndex].recordCommands = std::move(recorder);
    return true;
}

bool RenderGraph::add_dependency(std::size_t producer, std::size_t consumer) {
    if (producer >= passes_.size() || consumer >= passes_.size() || producer == consumer)
        return false;
    if (std::none_of(explicitDependencies_.begin(), explicitDependencies_.end(),
                     [&](const auto &dependency) {
                         return dependency.producer == producer && dependency.consumer == consumer;
                     }))
        explicitDependencies_.push_back({producer, consumer});
    compiled_ = false;
    return true;
}

void RenderGraph::execute(IRenderBackend &backend, std::string *error,
                          const std::function<void(IRenderBackend &)> &beforePresent) {
    const auto executeStart = std::chrono::steady_clock::now();
    const auto finish_execution_diagnostics = [this, &executeStart]() {
        diagnostics_.executeNanoseconds =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - executeStart)
                                           .count());
        diagnostics_.passCount = passes_.size();
        diagnostics_.resourceCount = resources_.size();
    };
    if (error)
        error->clear();
    backend.clear_error();
    diagnostics_.executionFailed = false;
    diagnostics_.executedPassCount = 0;
    diagnostics_.recordedPassCount = diagnostics_.recordedCommandCount = 0;
    diagnostics_.failedPassIndex = static_cast<std::size_t>(-1);
    diagnostics_.failedQueueBatch = static_cast<std::uint32_t>(-1);
    diagnostics_.lastError.clear();
    bool frameDiscarded = false;
    const auto discard_frame = [&]() {
        if (!frameDiscarded) {
            backend.discard_frame();
            frameDiscarded = true;
        }
    };
    if (!compiled_ && !compile(error)) {
        diagnostics_.executionFailed = true;
        diagnostics_.lastError = error && !error->empty() ? *error : diagnostics_.lastError;
        finish_execution_diagnostics();
        return;
    }
    passTimings_.clear();
    std::vector<std::shared_ptr<const RenderCommandList>> recorded(passes_.size());
    if (std::any_of(executionOrder_.begin(), executionOrder_.end(),
                    [this](std::size_t pass) { return bool(passes_[pass].recordCommands); })) {
        FunctionCommandRecordingExecutor executor([&](const CommandRecordingTask &task) {
            const auto &pass = passes_[task.passIndex];
            if (!pass.recordCommands)
                return CommandRecordingResult{CommandRecordingStatus::Recorded, {}, {}};
            auto commands = std::make_shared<RenderCommandList>();
            pass.recordCommands(*commands, task.pass_context());
            std::string failure;
            if (!commands->validate(task.pass_context(), failure))
                return CommandRecordingResult{
                    CommandRecordingStatus::Failed, std::move(failure), {}};
            return CommandRecordingResult{
                CommandRecordingStatus::Recorded, {}, std::move(commands)};
        });
        const auto preparation = RenderGraphScheduler{}.prepare(*this, executor);
        for (std::size_t i = 0; i < preparation.tasks.size(); ++i) {
            const auto &result = preparation.results[i];
            const auto passIndex = preparation.tasks[i].passIndex;
            if (result.status != CommandRecordingStatus::Recorded) {
                diagnostics_.executionFailed = true;
                diagnostics_.failedPassIndex = passIndex;
                diagnostics_.lastError = "render pass '" + passes_[passIndex].name +
                                         "' recording failed: " + result.diagnostic;
                if (error)
                    *error = diagnostics_.lastError;
                finish_execution_diagnostics();
                return;
            }
            if (result.payload) {
                recorded[passIndex] =
                    std::static_pointer_cast<const RenderCommandList>(result.payload);
                ++diagnostics_.recordedPassCount;
                diagnostics_.recordedCommandCount += recorded[passIndex]->size();
            }
        }
        if (!preparation.valid) {
            diagnostics_.executionFailed = true;
            diagnostics_.lastError = preparation.error;
            if (error)
                *error = diagnostics_.lastError;
            finish_execution_diagnostics();
            return;
        }
    }
    std::size_t createdCount = 0;
    const auto retire_transients = [&]() {
        while (createdCount) {
            const auto &resource = resources_[transientOrder_[--createdCount]];
            backend.retire_transient_resource(resource.handle, !diagnostics_.executionFailed);
        }
    };
    for (const auto index : transientOrder_) {
        const auto &resource = resources_[index];
        const bool alias = resource.physicalHandle.id != resource.handle.id;
        const bool created =
            alias ? backend.alias_resource(resource.handle, resource.physicalHandle)
                  : backend.create_transient_resource(resource.handle, resource.description);
        if (!created) {
            diagnostics_.executionFailed = true;
            auto &message = diagnostics_.lastError;
            message = backend.last_error();
            if (message.empty())
                message = alias ? "backend could not alias transient resource"
                                : "render graph transient resource creation failed";
            message += " (resource " + std::to_string(resource.handle.id) + ", kind " +
                       std::to_string(static_cast<unsigned>(resource.handle.kind)) + ")";
            if (const auto *buffer = std::get_if<BufferDesc>(&resource.description))
                message += " size=" + std::to_string(buffer->size) +
                           " stride=" + std::to_string(buffer->stride);
            if (error)
                *error = message;
            retire_transients();
            backend.collect_garbage();
            finish_execution_diagnostics();
            return;
        }
        ++createdCount;
        if (!alias)
            backend.set_debug_name(resource.handle, "rg_" + std::to_string(resource.handle.id));
    }
    backend.begin_frame();
    const auto abort_if_device_unavailable = [&]() {
        const auto capabilities = backend.capabilities();
        if (capabilities.deviceReady && capabilities.deviceState != RenderDeviceState::Lost &&
            capabilities.deviceState != RenderDeviceState::NeedsResize)
            return false;
        if (error) {
            *error = backend.last_error();
            if (error->empty()) {
                *error = capabilities.deviceState == RenderDeviceState::NeedsResize
                             ? "render graph execution requires a valid resized swapchain"
                             : "render graph execution aborted because the device is unavailable";
            }
        }
        return true;
    };
    if (abort_if_device_unavailable()) {
        diagnostics_.executionFailed = true;
        diagnostics_.lastError = error ? *error : backend.last_error();
        discard_frame();
        retire_transients();
        backend.collect_garbage();
        finish_execution_diagnostics();
        return;
    }
    std::uint32_t lastGraphicsBatch = UINT32_MAX;
    std::uint32_t presentBatch = UINT32_MAX;
    std::size_t presentPassIndex = static_cast<std::size_t>(-1);
    for (const auto &batch : queueBatches_) {
        if (batch.queue == RenderQueue::Graphics)
            lastGraphicsBatch = batch.index;
        for (const auto passIndex : batch.passIndices) {
            if (has_present_access(passes_[passIndex])) {
                presentBatch = batch.index;
                presentPassIndex = passIndex;
                break;
            }
        }
    }
    const auto presentationBatch = presentBatch != UINT32_MAX ? presentBatch : lastGraphicsBatch;
    std::vector<ResourceHandle> colorTargets;
    passTimings_.reserve(executionOrder_.size());
    for (const auto &batch : queueBatches_) {
        if (!backend.begin_queue(batch.queue, batch.index, batch.waitBatches)) {
            if (error)
                *error = backend.last_error().empty() ? "render backend failed to begin queue batch"
                                                      : backend.last_error();
            diagnostics_.lastError = error ? *error : "render backend failed to begin queue batch";
            diagnostics_.executionFailed = true;
            diagnostics_.failedQueueBatch = batch.index;
            if (!batch.passIndices.empty())
                diagnostics_.failedPassIndex = batch.passIndices.front();
            break;
        }
        backend.prepare_pass_timestamps(batch.passIndices.size());
        for (const auto index : batch.passIndices) {
            auto &pass = passes_[index];
            const auto start = std::chrono::steady_clock::now();
            bool transitionFailed = false;
            // Native callbacks may alter state. Preserve every backend transition
            // request, including repeated storage writes to the same allocation.
            for (const auto access : pass.accesses) {
                if (!requires_physical_state(access.resource.kind))
                    continue;
                const auto physical = physical_resource(access.resource);
                if (!backend.transition_resource(physical, access.usage)) {
                    transitionFailed = true;
                    if (error)
                        *error = "render pass '" + pass.name +
                                 "' resource transition failed for resource " +
                                 std::to_string(physical.id) + ": " +
                                 backend.last_error();
                    diagnostics_.lastError = error ? *error : backend.last_error();
                    diagnostics_.executionFailed = true;
                    diagnostics_.failedPassIndex = index;
                    diagnostics_.failedQueueBatch = batch.index;
                    break;
                }
            }
            if (transitionFailed) {
                break;
            }
            colorTargets.clear();
            ResourceHandle depthTarget{};
            for (const auto access : pass.accesses) {
                const auto colorIndex = color_attachment_index(access.usage);
                if (colorIndex != UINT32_MAX) {
                    if (colorTargets.size() <= colorIndex)
                        colorTargets.resize(colorIndex + 1);
                    colorTargets[colorIndex] = access.resource;
                } else if (access.usage == ResourceUsage::DepthStencil)
                    depthTarget = access.resource;
            }
            if (pass.queue == RenderQueue::Graphics) {
                if (!colorTargets.empty() || depthTarget) {
                    const bool clearDepth =
                        pass.clearDepthAttachments.value_or(pass.clearAttachments);
                    const bool independentClear = clearDepth != pass.clearAttachments;
                    backend.set_render_targets(colorTargets, depthTarget,
                                               independentClear ? false : pass.clearAttachments);
                    if (independentClear &&
                        !backend.clear_render_attachments(colorTargets, depthTarget,
                                                          pass.clearAttachments, clearDepth)) {
                        diagnostics_.lastError =
                            "backend cannot independently clear color and depth attachments";
                        if (error)
                            *error = diagnostics_.lastError;
                        diagnostics_.executionFailed = true;
                        diagnostics_.failedPassIndex = index;
                        break;
                    }
                }
            }
            backend.begin_debug_label(pass.name);
            backend.begin_pass();
            const auto beforeStats = backend.pass_counters();
            RenderPassContext context{pass.name, pass.reads, pass.writes, pass.accesses,
                                      pass.queue};
            backend.execute(context);
            std::string commandError;
            try {
                if (recorded[index])
                    recorded[index]->replay(backend, commandError);
                else if (pass.callback)
                    pass.callback(backend, context);
            } catch (const std::exception &exception) {
                commandError = exception.what();
            } catch (...) {
                commandError = "pass callback threw an unknown exception";
            }
            backend.end_pass();
            backend.end_debug_label();
            if (!backend.last_error().empty() || !commandError.empty()) {
                diagnostics_.lastError =
                    "render pass '" + pass.name +
                    "' failed: " + (commandError.empty() ? backend.last_error() : commandError);
                if (error)
                    *error = diagnostics_.lastError;
                diagnostics_.executionFailed = true;
                diagnostics_.failedPassIndex = index;
                diagnostics_.failedQueueBatch = batch.index;
                break;
            }
            ++diagnostics_.executedPassCount;
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count();
            const auto afterStats = backend.pass_counters();
            passTimings_.push_back({pass.name, static_cast<std::uint64_t>(elapsed), 0,
                                    afterStats.drawCalls - beforeStats.drawCalls,
                                    afterStats.barriers - beforeStats.barriers,
                                    static_cast<std::uint64_t>(pass.reads.size()),
                                    static_cast<std::uint64_t>(pass.writes.size())});
        }
        if (diagnostics_.executionFailed) {
            discard_frame();
            break;
        }
        if (beforePresent && batch.queue == RenderQueue::Graphics &&
            batch.index == presentationBatch) {
            try {
                beforePresent(backend);
                if (!backend.last_error().empty())
                    diagnostics_.lastError = "ImGui overlay failed: " + backend.last_error();
            } catch (const std::exception &exception) {
                diagnostics_.lastError =
                    std::string("before-present callback threw: ") + exception.what();
            } catch (...) {
                diagnostics_.lastError = "before-present callback threw an unknown exception";
            }
            if (!diagnostics_.lastError.empty()) {
                if (error)
                    *error = diagnostics_.lastError;
                diagnostics_.executionFailed = true;
                diagnostics_.failedQueueBatch = batch.index;
                if (presentPassIndex != static_cast<std::size_t>(-1))
                    diagnostics_.failedPassIndex = presentPassIndex;
                break;
            }
        }
        if (!backend.end_queue(batch.queue, batch.index, batch.index + 1 == queueBatches_.size(),
                               batch.queue == RenderQueue::Graphics &&
                                   batch.index == presentationBatch)) {
            if (error)
                *error = backend.last_error().empty()
                             ? "render backend failed to submit queue batch"
                             : backend.last_error();
            diagnostics_.lastError = error ? *error : "render backend failed to submit queue batch";
            diagnostics_.executionFailed = true;
            diagnostics_.failedQueueBatch = batch.index;
            if (!batch.passIndices.empty())
                diagnostics_.failedPassIndex = batch.passIndices.back();
            break;
        }
        if (abort_if_device_unavailable()) {
            diagnostics_.executionFailed = true;
            diagnostics_.failedQueueBatch = batch.index;
            diagnostics_.lastError = error ? *error : backend.last_error();
            if (!batch.passIndices.empty())
                diagnostics_.failedPassIndex = batch.passIndices.back();
            break;
        }
    }
    if (diagnostics_.executionFailed)
        discard_frame();
    else
        backend.end_frame();
    if (!backend.last_error().empty() && !diagnostics_.executionFailed) {
        if (error)
            *error = backend.last_error();
        diagnostics_.lastError = error ? *error : backend.last_error();
        diagnostics_.executionFailed = true;
        if (!executionOrder_.empty())
            diagnostics_.failedPassIndex = executionOrder_.back();
    }
    retire_transients();
    const auto afterFrameStats = backend.stats();
    if (afterFrameStats.gpuPassNanoseconds.size() == passTimings_.size()) {
        diagnostics_.gpuTimingDelayed = true;
        for (std::size_t index = 0; index < passTimings_.size(); ++index) {
            passTimings_[index].gpuNanoseconds = afterFrameStats.gpuPassNanoseconds[index];
        }
    } else {
        diagnostics_.gpuTimingDelayed = false;
    }
    finish_execution_diagnostics();
    backend.collect_garbage();
}

void RenderGraph::reset() {
    ++generation_;
    passes_.clear();
    explicitDependencies_.clear();
    resources_.clear();
    resourceIndices_.clear();
    transientOrder_.clear();
    compiledDependencies_.clear();
    executionOrder_.clear();
    transitions_.clear();
    queueDependencies_.clear();
    queueBatches_.clear();
    passTimings_.clear();
    aliasPlan_ = {};
    diagnostics_ = {};
    nextResource_ = 0x80000000u;
    compiled_ = false;
}
} // namespace shinkou::render
