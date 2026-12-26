#pragma once

#include "shinkou/render/GpuMemoryAllocator.h"
#include "shinkou/render/RenderBackend.h"
#include "shinkou/render/RenderCommandList.h"
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

namespace shinkou::jobs {
class JobSystem;
}

namespace shinkou::render {
struct RenderPassTiming {
    std::string name;
    std::uint64_t cpuNanoseconds{0};
    std::uint64_t gpuNanoseconds{0};
    std::uint64_t drawCalls{0};
    std::uint64_t barriers{0};
    std::uint64_t resourceReads{0};
    std::uint64_t resourceWrites{0};
};

struct RenderGraphDiagnostics {
    std::uint64_t compileNanoseconds{0};
    std::uint64_t executeNanoseconds{0};
    std::uint64_t transientCreateNanoseconds{}, transientRetireNanoseconds{};
    std::uint64_t frameBeginNanoseconds{}, frameEndNanoseconds{}, recorderNanoseconds{};
    std::size_t passCount{0};
    std::size_t resourceCount{0};
    std::size_t physicalTextureCount{0};
    std::size_t aliasedTextureCount{0};
    std::size_t physicalBufferCount{0};
    std::size_t aliasedBufferCount{0};
    std::size_t plannedTransitionCount{0};
    std::size_t validationErrorCount{0};
    std::size_t crossQueueDependencyCount{0};
    std::size_t graphicsPassCount{0};
    std::size_t computePassCount{0};
    std::size_t copyPassCount{0};
    std::size_t culledPassCount{0};
    std::size_t hdrPassCount{0};
    std::size_t executedPassCount{0};
    std::size_t failedPassIndex{static_cast<std::size_t>(-1)};
    std::uint32_t failedQueueBatch{static_cast<std::uint32_t>(-1)};
    bool executionFailed{false};
    bool gpuTimingDelayed{false};
    std::size_t recordedPassCount{0};
    std::size_t recordedCommandCount{0};
    std::string lastError;
};

struct RenderResourceTransition {
    ResourceHandle resource{};
    ResourceUsage before{ResourceUsage::Unknown};
    ResourceUsage after{ResourceUsage::Unknown};
    std::size_t passIndex{0};
};

struct RenderQueueDependency {
    std::size_t producerPass{0};
    std::size_t consumerPass{0};
    RenderQueue producerQueue{RenderQueue::Graphics};
    RenderQueue consumerQueue{RenderQueue::Graphics};
    ResourceHandle resource{};
};

struct RenderQueueBatch {
    std::uint32_t index{0};
    RenderQueue queue{RenderQueue::Graphics};
    std::vector<std::size_t> passIndices;
    std::vector<std::uint32_t> waitBatches;
};

class RenderGraph {
  public:
    using PassCallback = std::function<void(IRenderBackend &, const RenderPassContext &)>;
    using BufferViewFactory = std::function<bool(IRenderBackend &, ResourceHandle, const BufferDesc &)>;
    // The callable and captured data must be immutable/thread-safe. Only the
    // supplied command list may be mutated during worker recording.
    using RecordCallback = std::function<void(RenderCommandList &, const RenderPassContext &)>;

    struct Pass {
        std::string name;
        std::vector<ResourceHandle> reads;
        std::vector<ResourceHandle> writes;
        std::vector<ResourceAccess> accesses;
        PassCallback callback;
        RenderQueue queue{RenderQueue::Graphics};
        bool sideEffect{true};
        bool clearAttachments{true};
        std::optional<bool> clearDepthAttachments{};
        RecordCallback recordCommands;
    };

    struct ResourceNode {
        ResourceHandle handle;
        ResourceHandle physicalHandle{};
        ResourceDesc description;
        bool external{false};
        BufferViewFactory createView{};
    };
    struct PassDependency {
        std::size_t producer{0};
        std::size_t consumer{0};
    };

  private:
    friend class RenderGraphScheduler;
    std::vector<Pass> passes_;
    std::vector<PassDependency> explicitDependencies_;
    // Live edges in producer topological order, shared with command recording.
    std::vector<PassDependency> compiledDependencies_;
    std::vector<ResourceNode> resources_;
    // Indices survive vector growth and copies of a staged graph.
    std::unordered_map<std::uint32_t, std::size_t> resourceIndices_;
    std::vector<std::size_t> transientOrder_;
    // Graph-owned resources use a dedicated high-bit namespace so imported
    // renderer handles cannot collide with transient logical handles.
    std::uint32_t nextResource_{0x80000000u};
    std::vector<std::size_t> executionOrder_;
    std::vector<RenderResourceTransition> transitions_;
    std::vector<RenderQueueDependency> queueDependencies_;
    std::vector<RenderQueueBatch> queueBatches_;
    std::vector<RenderPassTiming> passTimings_;
    TransientAliasPlan aliasPlan_;
    RenderGraphDiagnostics diagnostics_{};
    bool compiled_{false};
    std::uint64_t generation_{1};
    ResourceHandle allocate_resource(ResourceKind kind) noexcept;
    void append_resource(ResourceNode node);

  public:
    ResourceHandle create_texture(const TextureDesc &);
    ResourceHandle create_sampler(const SamplerDesc &);
    void import_resource(ResourceHandle, const ResourceDesc &);
    void import_texture(ResourceHandle, const TextureDesc &);
    ResourceHandle create_depth_stencil(const TextureDesc &);
    ResourceHandle create_buffer(const BufferDesc &);
    ResourceHandle create_buffer(BufferDesc &&);
    // Bind an existing producer allocation for graphics shader reads. Only a
    // live graph creates the view. The backend retires it with the frame and
    // must retain the allocation through completion. Failure owns no handle.
    ResourceHandle create_buffer_view(const BufferDesc &, BufferViewFactory);
    ResourceHandle create_shader(const ShaderDesc &);
    ResourceHandle create_pipeline(const PipelineDesc &);
    ResourceHandle create_material(const MaterialDesc &);
    ResourceHandle create_material(MaterialDesc &&);
    // A returned node is valid until the graph is mutated.
    const ResourceNode *find_resource(ResourceHandle handle) const noexcept;
    bool contains_resource(ResourceHandle) const noexcept;
    bool is_external_resource(ResourceHandle) const noexcept;
    // Declare the resources used by callbacks, including texture and buffer
    // accesses through materials. These declarations drive lifetime, queue
    // synchronization and aliasing. Unreachable transients are never created.
    std::size_t add_pass(std::string name, std::vector<ResourceHandle> reads,
                         std::vector<ResourceHandle> writes, PassCallback callback,
                         RenderQueue queue = RenderQueue::Graphics, bool sideEffect = true,
                         bool clearAttachments = true);
    std::size_t add_pass(std::string name, std::vector<ResourceAccess> accesses,
                         PassCallback callback, RenderQueue queue = RenderQueue::Graphics,
                         bool sideEffect = true, bool clearAttachments = true);
    bool compile(std::string *error = nullptr);
    bool set_depth_clear(std::size_t passIndex, bool clearDepth);
    bool set_command_recorder(std::size_t passIndex, RecordCallback recorder);
    bool add_dependency(std::size_t producer, std::size_t consumer);
    const std::vector<PassDependency> &explicit_dependencies() const noexcept {
        return explicitDependencies_;
    }
    // The recording pool is borrowed only until execute returns.
    void execute(IRenderBackend &backend, std::string *error = nullptr,
                 const std::function<void(IRenderBackend &)> &beforePresent = {},
                 jobs::JobSystem *recordingJobs = nullptr);
    void reset();
    const std::vector<Pass> &passes() const noexcept {
        return passes_;
    }
    const std::vector<ResourceNode> &resources() const noexcept {
        return resources_;
    }
    ResourceHandle physical_resource(ResourceHandle logical) const noexcept;
    const std::vector<std::size_t> &execution_order() const noexcept {
        return executionOrder_;
    }
    const std::vector<RenderResourceTransition> &transitions() const noexcept {
        return transitions_;
    }
    const std::vector<RenderQueueDependency> &queue_dependencies() const noexcept {
        return queueDependencies_;
    }
    const std::vector<RenderQueueBatch> &queue_batches() const noexcept {
        return queueBatches_;
    }
    const TransientAliasPlan &alias_plan() const noexcept {
        return aliasPlan_;
    }
    const TransientAliasPlan &transient_alias_plan() const noexcept {
        return aliasPlan_;
    }
    const std::vector<RenderPassTiming> &pass_timings() const noexcept {
        return passTimings_;
    }
    const RenderGraphDiagnostics &diagnostics() const noexcept {
        return diagnostics_;
    }
    std::uint64_t generation() const noexcept {
        return generation_;
    }
};
} // namespace shinkou::render
