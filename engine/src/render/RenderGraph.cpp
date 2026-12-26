#include "shinkou/render/RenderGraph.h"
#include "shinkou/render/RenderGraphScheduler.h"
#include <algorithm>
#include <array>
#include <chrono>
#include "InstanceStream.h"
#include <numeric>
#include <queue>
#include <utility>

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

bool valid_buffer(const BufferDesc &description) {
    return description.size != 0 && (!description.structuredBuffer || description.stride != 0);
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
    if (!valid_buffer(description))
        return {};
    const auto handle = allocate_resource(ResourceKind::Buffer);
    if (!handle)
        return {};
    append_resource({handle, handle, description, false});
    return handle;
}

ResourceHandle RenderGraph::create_buffer(BufferDesc &&description) {
    if (!valid_buffer(description))
        return {};
    const auto handle = allocate_resource(ResourceKind::Buffer);
    if (!handle)
        return {};
    append_resource({handle, handle, std::move(description), false});
    return handle;
}

ResourceHandle RenderGraph::create_buffer_view(const BufferDesc &description,
                                               BufferViewFactory create) {
    if (!create || !description.structuredBuffer || !description.stride ||
        description.size % description.stride ||
        !description.initialData.empty() || description.vertexBuffer || description.indexBuffer ||
        description.storageBuffer || description.uniformBuffer || description.indirectBuffer ||
        !valid_buffer(description))
        return {};
    const auto handle = allocate_resource(ResourceKind::Buffer);
    if (handle)
        append_resource({handle, handle, description, false, std::move(create)});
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
    return create_material(MaterialDesc(description));
}

ResourceHandle RenderGraph::create_material(MaterialDesc &&description) {
    const auto handle = allocate_resource(ResourceKind::Material);
    if (!handle)
        return {};
    append_resource({handle, handle, std::move(description), false});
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
    const auto writeCount = std::count_if(accesses.begin(), accesses.end(), [](const auto &access) {
        return is_write_usage(access.usage);
    });
    reads.reserve(accesses.size() - writeCount);
    writes.reserve(writeCount);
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
    std::size_t presentPassIndex = static_cast<std::size_t>(-1);
    // Access validation already resolves handles to dense slots. Keep all pending
    // readers in one arena instead of allocating a hash node and vector per resource.
    constexpr auto noReader = static_cast<std::size_t>(-1);
    struct History {
        std::size_t lastAccess, writer, reader;
    };
    struct Reader {
        std::size_t pass, previous;
    };
    std::vector<History> history(resources_.size(), {count, count, noReader});
    std::size_t readCount = 0, writeCount = 0;
    for (const auto &pass : passes_) {
        readCount += pass.reads.size();
        writeCount += pass.writes.size();
    }
    // IDs are unique uint32_t values. Reuse their resolved dense indices
    // through queue planning, lifetime analysis and transition generation.
    std::vector<std::uint32_t> resolved;
    resolved.reserve(readCount + writeCount);
    std::vector<std::size_t> firstAccess(count);
    std::vector<Reader> readers;
    readers.reserve(readCount);
    const auto addHazard = [&](std::size_t from, std::size_t to) {
        // Implicit consumers arrive in pass order, so duplicate edges are adjacent.
        auto &targets = edges[from];
        if (targets.empty() || targets.back() != to)
            targets.push_back(to);
    };
    for (std::size_t i = 0; i < count; ++i) {
        firstAccess[i] = resolved.size();
        if (passes_[i].queue != RenderQueue::Graphics &&
            passes_[i].queue != RenderQueue::Compute && passes_[i].queue != RenderQueue::Copy)
            return fail_compile("pass '" + passes_[i].name + "' uses an invalid render queue");
        std::size_t readIndex = 0, writeIndex = 0;
        unsigned colorMask = 0;
        bool presents = false;
        for (const auto access : passes_[i].accesses) {
            const auto found = resourceIndices_.find(access.resource.id);
            if (found == resourceIndices_.end()) {
                return fail_compile(
                    "pass '" + passes_[i].name +
                    "' accesses unknown resource id=" + std::to_string(access.resource.id) +
                    " kind=" + std::to_string(static_cast<std::uint32_t>(access.resource.kind)));
            }
            const auto *resource = &resources_[found->second];
            resolved.push_back(static_cast<std::uint32_t>(found->second));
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
                if (resource->createView && (access.usage != ResourceUsage::ShaderRead ||
                                             passes_[i].queue != RenderQueue::Graphics))
                    return fail_compile("pass '" + passes_[i].name +
                                        "' requires a graphics shader read for a buffer view");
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
            auto &state = history[found->second];
            if (state.lastAccess == i)
                return fail_compile("pass '" + passes_[i].name + "' accesses resource " +
                                    std::to_string(access.resource.id) + " more than once");
            state.lastAccess = i;
            const auto color = color_attachment_index(access.usage);
            if (color != UINT32_MAX)
                colorMask |= 1u << color;
            presents |= access.usage == ResourceUsage::Present;

            if (state.writer != count)
                addHazard(state.writer, i);
            if (write) {
                for (auto r = state.reader; r != noReader; r = readers[r].previous)
                    addHazard(readers[r].pass, i);
                state.reader = noReader;
                state.writer = i;
            } else {
                readers.push_back({i, state.reader});
                state.reader = readers.size() - 1;
            }
        }
        if (readIndex != passes_[i].reads.size() || writeIndex != passes_[i].writes.size())
            return fail_compile("pass '" + passes_[i].name +
                                "' read/write declarations are inconsistent with its accesses");
        if (presents) {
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
        // Contiguous attachments occupy exactly the low N bits, including N = 0.
        if (colorMask & (colorMask + 1u))
            return fail_compile("pass '" + passes_[i].name +
                                "' has a sparse color attachment list");
    }

    bool backward = false;
    for (const auto &dependency : explicitDependencies_) {
        if (dependency.producer >= count || dependency.consumer >= count ||
            dependency.producer == dependency.consumer)
            return fail_compile("render graph has an invalid explicit pass dependency");
        // User dependencies may be specified in any order, including backwards.
        backward |= dependency.producer > dependency.consumer;
        auto &targets = edges[dependency.producer];
        if (std::find(targets.begin(), targets.end(), dependency.consumer) == targets.end())
            targets.push_back(dependency.consumer);
    }
    // All implicit edges point forward. With only forward explicit edges the
    // smallest-ready topological order is exactly the declaration order.
    if (!backward) {
        executionOrder_.resize(count);
        std::iota(executionOrder_.begin(), executionOrder_.end(), std::size_t{0});
    } else {
        std::vector<std::size_t> indegree(count);
        for (const auto &targets : edges)
            for (const auto target : targets)
                ++indegree[target];
        std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
        for (std::size_t i = 0; i < count; ++i)
            if (indegree[i] == 0)
                ready.push(i);
        while (!ready.empty()) {
            const auto node = ready.top();
            ready.pop();
            executionOrder_.push_back(node);
            for (const auto next : edges[node])
                if (--indegree[next] == 0)
                    ready.push(next);
        }
        if (executionOrder_.size() != count)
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
    // Reuse the validation scratch for large cross-queue intersections. The
    // producer's declaration order still selects the diagnostic resource.
    std::size_t indexedConsumer = count;
    for (const auto producer : executionOrder_) {
        for (const auto consumer : edges[producer]) {
            if (!livePasses[consumer])
                continue;
            compiledDependencies_.push_back({producer, consumer});
            if (passes_[producer].queue == passes_[consumer].queue)
                continue;
            ResourceHandle dependencyResource{};
            const auto &source = passes_[producer].accesses;
            const auto &target = passes_[consumer].accesses;
            if (source.size() > 8 && target.size() > 8) {
                if (indexedConsumer != consumer) {
                    auto slot = firstAccess[consumer];
                    for (const auto &access : target) {
                        auto &entry = history[resolved[slot++]];
                        // Earlier validation only stores values in [0, count].
                        entry.lastAccess = count + 1 + consumer;
                        entry.writer = is_write_usage(access.usage) ? consumer : count;
                    }
                    indexedConsumer = consumer;
                }
                auto slot = firstAccess[producer];
                for (const auto &access : source) {
                    const auto &entry = history[resolved[slot++]];
                    if (entry.lastAccess == count + 1 + consumer &&
                        (entry.writer == consumer || is_write_usage(access.usage))) {
                        dependencyResource = access.resource;
                        break;
                    }
                }
            } else {
                for (const auto &a : source)
                    if (std::any_of(target.begin(), target.end(), [&](const auto &b) {
                            return a.resource.id == b.resource.id &&
                                   (is_write_usage(a.usage) || is_write_usage(b.usage));
                        })) {
                        dependencyResource = a.resource;
                        break;
                    }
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
                if (binding.resources.empty())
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
        auto slot = firstAccess[executionOrder_[order]];
        for (const auto access : pass.accesses) {
            const auto index = resolved[slot++];
            const auto *node = &resources_[index];
            if (!requires_physical_state(node->handle.kind)) {
                if (!liveResources[index]) retain(retain, access.resource);
                continue;
            }
            liveResources[index] = true;
            if (node->external || node->createView)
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
        auto slot = firstAccess[passIndex];
        for (const auto access : passes_[passIndex].accesses) {
            const auto index = resolved[slot++];
            if (!requires_physical_state(access.resource.kind))
                continue;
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
                          const std::function<void(IRenderBackend &)> &beforePresent,
                          jobs::JobSystem *recordingJobs) {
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
    diagnostics_.transientCreateNanoseconds = diagnostics_.transientRetireNanoseconds = 0;
    diagnostics_.frameBeginNanoseconds = diagnostics_.frameEndNanoseconds = diagnostics_.recorderNanoseconds = 0;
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
    auto boundary = std::chrono::steady_clock::now();
    const auto elapsed = [&] {
        const auto now = std::chrono::steady_clock::now();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - boundary).count();
        boundary = now;
        return std::uint64_t(ns);
    };
    std::vector<RenderGraphScheduler::RecordedPass> recorded;
    if (!RenderGraphScheduler::prepare_recorders(*this, recorded, recordingJobs)) {
        if (error) *error = diagnostics_.lastError;
        finish_execution_diagnostics();
        return;
    }
    diagnostics_.recorderNanoseconds = elapsed();
    std::size_t replay = 0;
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
        bool created = false;
        if (resource.createView) {
            try {
                created = resource.createView(backend, resource.handle,
                                              std::get<BufferDesc>(resource.description));
            } catch (const std::exception &e) {
                diagnostics_.lastError = e.what();
            } catch (...) {
                diagnostics_.lastError = "buffer view creation threw an exception";
            }
        } else {
            created = alias ? backend.alias_resource(resource.handle, resource.physicalHandle)
                            : backend.create_transient_resource(resource.handle, resource.description);
        }
        if (!created) {
            diagnostics_.executionFailed = true;
            auto &message = diagnostics_.lastError;
            if (message.empty())
                message = backend.last_error();
            if (message.empty() && resource.createView)
                message = "backend could not create a read-only buffer view";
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
    diagnostics_.transientCreateNanoseconds = elapsed();
    backend.begin_frame();
    diagnostics_.frameBeginNanoseconds = elapsed();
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
    // A declared Present must be terminal and graphics. Without one the
    // overlay still belongs to the last graphics batch, even before a copy.
    const auto lastGraphics = std::find_if(queueBatches_.rbegin(), queueBatches_.rend(),
        [](const auto &batch) { return batch.queue == RenderQueue::Graphics; });
    const auto presentationBatch = lastGraphics == queueBatches_.rend()
                                 ? UINT32_MAX : lastGraphics->index;
    const bool hasAliases = aliasPlan_.aliasCount != 0;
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
            colorTargets.clear();
            ResourceHandle depthTarget{};
            // Native callbacks may alter state. Preserve every backend transition
            // request, including repeated storage writes to the same allocation.
            for (const auto access : pass.accesses) {
                if (!requires_physical_state(access.resource.kind))
                    continue;
                // Imported handles cannot alias. The common no-alias graph
                // also passes transient handles directly to the backend.
                const auto physical = hasAliases && access.resource.id >= 0x80000000u
                                    ? physical_resource(access.resource) : access.resource;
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
                const auto colorIndex = color_attachment_index(access.usage);
                if (colorIndex != UINT32_MAX) {
                    if (colorTargets.size() <= colorIndex)
                        colorTargets.resize(colorIndex + 1);
                    colorTargets[colorIndex] = access.resource;
                } else if (access.usage == ResourceUsage::DepthStencil)
                    depthTarget = access.resource;
            }
            if (transitionFailed)
                break;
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
                if (replay < recorded.size() && recorded[replay].index == index)
                    recorded[replay++].commands.replay(backend, commandError);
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
                if (!executionOrder_.empty() && has_present_access(passes_[executionOrder_.back()]))
                    diagnostics_.failedPassIndex = executionOrder_.back();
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
    boundary = std::chrono::steady_clock::now();
    if (diagnostics_.executionFailed)
        discard_frame();
    else
        backend.end_frame();
    diagnostics_.frameEndNanoseconds = elapsed();
    if (!backend.last_error().empty() && !diagnostics_.executionFailed) {
        if (error)
            *error = backend.last_error();
        diagnostics_.lastError = error ? *error : backend.last_error();
        diagnostics_.executionFailed = true;
        if (!executionOrder_.empty())
            diagnostics_.failedPassIndex = executionOrder_.back();
    }
    retire_transients();
    diagnostics_.transientRetireNanoseconds = elapsed();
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
    auto &uploads = render_detail::instance_uploads();
    uploads.begin();
    for (auto &resource : resources_) {
        if (resource.external || resource.createView) continue;
        if (auto *buf = std::get_if<BufferDesc>(&resource.description);
            buf && buf->structuredBuffer && !buf->storageBuffer && !buf->retainCpuCopy)
            uploads.recycle(buf->initialData);
    }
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
