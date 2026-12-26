#if defined(SHINKOU_WITH_VULKAN)
#if defined(SHINKOU_PLATFORM_WINDOWS)
#include <windows.h>
#elif defined(SHINKOU_WITH_INPUT)
#include "shinkou_input/ShinkouInputApi.h"
#endif
#include <vulkan/vulkan.h>
#include "VulkanQueries.h"
#include "VulkanLighting.h"
#if defined(SHINKOU_WITH_IMGUI)
#include <backends/imgui_impl_vulkan.h>
#include <imgui.h>
#endif
#endif
#include "BackendCommon.h"
#include "EditorGpuCapture.h"
#include "NativeTextureCache.h"
#include "TransientStreamPool.h"
#include "DlssRuntime.h"
#include <cstdio>

#if defined(SHINKOU_WITH_VULKAN)
namespace shinkou::render {
namespace {
class VulkanBackend final : public IRenderBackend, public VulkanRayTarget {
    using DebugUtilsMessengerCallback = VkBool32(VKAPI_PTR *)(
        VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT,
        const VkDebugUtilsMessengerCallbackDataEXT *, void *);
    static VkCullModeFlags cull_mode(std::string_view mode) {
        if (mode == "front")
            return VK_CULL_MODE_FRONT_BIT;
        if (mode == "none")
            return VK_CULL_MODE_NONE;
        return VK_CULL_MODE_BACK_BIT;
    }
    static VkPolygonMode fill_mode(std::string_view mode) {
        return mode == "wireframe" ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    }
    static VkPrimitiveTopology topology(std::string_view mode) {
        if (mode == "line")
            return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        if (mode == "point")
            return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
    struct GraphicsVariant {
        VkRenderPass pass{};
        VkPipeline pipeline{};
        bool depthOnly{};
    };
    struct ResourceRecord {
        ResourceKind kind{ResourceKind::Buffer};
        VkBuffer buffer{VK_NULL_HANDLE};
        // A read-only view keeps its producer allocation alive until this
        // frame's fence, including when a later dispatch grows the buffer.
        std::shared_ptr<void> rayOwner;
        VkImage image{VK_NULL_HANDLE};
        VkImageView view{VK_NULL_HANDLE};
        VkImageView sampledView{VK_NULL_HANDLE};
        VkSampler sampler{VK_NULL_HANDLE};
        VkFramebuffer framebuffer{VK_NULL_HANDLE};
        VkDeviceMemory memory{VK_NULL_HANDLE};
        GpuAllocation gpuAllocation{};
        bool pooledMemory{false};
        std::uint8_t *mappedUniform{};
        bool dynamicObjectBinding{false}, transientUniform{false};
        // Physical allocation for a transient structured stream. The descriptor
        // and all public bounds use size (the current logical byte length).
        std::size_t streamCapacity{};
        std::uint8_t indexStride{0};
        std::uint32_t objectRange{0};
        // Identity of the immutable descriptor for ObjectFrame, independent
        // of the dynamic byte offset recorded by each draw.
        std::uint32_t objectBufferId{};
        VkBuffer objectBuffer{};
        VkPipelineLayout objectLayout{};
        bool depthStencil{false};
        std::size_t size{0};
        VkShaderModule shader{VK_NULL_HANDLE};
        PipelineDesc pipeline{};
        MaterialDesc material{};
        std::vector<ShaderBinding> shaderBindings;
        VkPipeline graphicsPipeline{VK_NULL_HANDLE}; // Selected from graphicsVariants.
        std::vector<GraphicsVariant> graphicsVariants;
        VkPipeline computePipeline{VK_NULL_HANDLE};
        VkPipelineLayout pipelineLayout{VK_NULL_HANDLE};
        VkDescriptorSetLayout descriptorLayout{VK_NULL_HANDLE};
        VkDescriptorSet descriptorSet{VK_NULL_HANDLE};
        VkDescriptorSet imguiSet{VK_NULL_HANDLE};
        VkDescriptorPool descriptorPool{VK_NULL_HANDLE};
        bool transientMaterial{};
        std::uint64_t descriptorFrame{};
        std::vector<VkDescriptorSetLayout> descriptorLayouts;
        std::vector<VkDescriptorSet> descriptorSets;
        bool alias{false};
        VkFormat format{VK_FORMAT_UNDEFINED};
        TextureFormat uploadFormat{TextureFormat::Unknown};
        VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_1_BIT};
        std::uint32_t width{1};
        std::uint32_t height{1};
        std::uint32_t mipLevels{1};
        std::uint32_t layers{1};
        ResourceUsage usage{ResourceUsage::Unknown};
        bool concurrentSharing{false};
        RenderQueue ownerQueue{RenderQueue::Graphics};
        std::uint32_t ownerBatch{UINT32_MAX};
    };
    // Aliases and recycled textures share the physical image/buffer state.
    // A queue-local barrier cannot name stages from a different queue family.
    struct NativeState {
        ResourceUsage usage{ResourceUsage::Unknown};
        VkQueue queue{};
    };
    struct BindlessTableRecord {
        VkDescriptorSet set{VK_NULL_HANDLE};
        VkDescriptorSetLayout layout{VK_NULL_HANDLE};
        VkDescriptorPool pool{VK_NULL_HANDLE};
        VkDescriptorType descriptorType{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
        std::uint32_t capacity{0};
        bool bound{};
    };
    VkInstance instance_{VK_NULL_HANDLE};
    VkDebugUtilsMessengerEXT debugMessenger_{VK_NULL_HANDLE};
    PFN_vkSetDebugUtilsObjectNameEXT setDebugUtilsObjectName_{nullptr};
    PFN_vkCmdBeginDebugUtilsLabelEXT cmdBeginDebugUtilsLabel_{nullptr};
    PFN_vkCmdEndDebugUtilsLabelEXT cmdEndDebugUtilsLabel_{nullptr};
    bool validationEnabled_{false};
    EditorViewportSeam editorViewport_{};
    bool imguiPlatformPending_{false};
    bool uiCaptureWritten_{false};
    bool swapchainReadbackSupported_{false};
    bool requestHDR_{false};
#if defined(SHINKOU_WITH_IMGUI)
    void (*imguiRenderWindow_)(ImGuiViewport *, void *){nullptr};
#endif
    VkPhysicalDevice physicalDevice_{VK_NULL_HANDLE};
    VkDevice device_{VK_NULL_HANDLE};
    VkQueue graphicsQueue_{VK_NULL_HANDLE};
    VkQueue presentQueue_{VK_NULL_HANDLE};
    VkQueue computeQueue_{VK_NULL_HANDLE};
    VkQueue copyQueue_{VK_NULL_HANDLE};
    VkSurfaceKHR surface_{VK_NULL_HANDLE};
    VkSwapchainKHR swapchain_{VK_NULL_HANDLE};
    VkRenderPass renderPass_{VK_NULL_HANDLE};
    VkRenderPass overlayLoadRenderPass_{VK_NULL_HANDLE};
    VkRenderPass depthOnlyRenderPass_{VK_NULL_HANDLE};
    VkRenderPass depthOnlyLoadRenderPass_{VK_NULL_HANDLE};
    std::vector<VkFramebuffer> framebuffers_;
    std::unordered_map<std::uint64_t, VkRenderPass> dynamicRenderPasses_;
    std::unordered_map<VkRenderPass, std::vector<std::uint32_t>> renderPassCompatibility_;
    VkImage depthImage_{VK_NULL_HANDLE};
    VkDeviceMemory depthMemory_{VK_NULL_HANDLE};
    VkImageView depthView_{VK_NULL_HANDLE};
    VkDescriptorPool descriptorPool_{VK_NULL_HANDLE};
    std::vector<VkDescriptorPool> descriptorPools_;
    VkPipelineCache pipelineCache_{VK_NULL_HANDLE};
    VkSemaphore queueTimeline_{VK_NULL_HANDLE};
    std::uint64_t queueValue_{0};
    bool timelineSemaphoreSupported_{false};
    VkDescriptorSetLayout bindlessLayout_{VK_NULL_HANDLE};
    VkSampler defaultSampler_{VK_NULL_HANDLE};
    std::vector<ResourceHandle> imguiTextures_;
    VkFormat swapchainFormat_{VK_FORMAT_UNDEFINED};
    VkFormat depthStencilFormat_{VK_FORMAT_D24_UNORM_S8_UINT};
    VkExtent2D swapchainExtent_{};
    std::vector<bool> swapchainInitialized_;
    std::vector<VkImage> swapchainImages_;
    // WSI can still reference its wait semaphore after a rendering fence has
    // completed. Keep these alive until the corresponding image is reacquired.
    std::vector<VkSemaphore> presentSemaphores_;
    std::vector<VkImageView> swapchainViews_;
    VkCommandBuffer activeCommandBuffer_{VK_NULL_HANDLE};
    struct MeshBindings {
        struct Stream {
            VkBuffer buffer{};
            VkDeviceSize offset{};
        };
        std::array<Stream, 16> vertices{};
        VkBuffer index{};
        VkIndexType indexType{};
    } meshBindings_;
    std::vector<VkSemaphore> batchSignals_;
    // Native submission and descriptor writes are serialized on this backend.
    // Vulkan consumes these arrays before the corresponding host call returns.
    std::vector<VkSemaphore> submitWaits_;
    std::vector<VkPipelineStageFlags> submitStages_;
    std::vector<std::uint64_t> submitValues_;
    std::vector<VkWriteDescriptorSet> descriptorWrites_;
    std::vector<VkDescriptorImageInfo> descriptorImages_;
    std::vector<VkDescriptorBufferInfo> descriptorBuffers_;
    std::vector<ResourceRecord *> colorResources_;
    std::vector<VkImageView> attachmentViews_;
    std::vector<VkFormat> attachmentFormats_;
    std::vector<VkClearValue> clearValues_;
    std::vector<std::uint32_t> currentWaitBatches_;
    std::uint32_t currentBatchIndex_{0};
    bool swapchainPrepared_{false};
    bool currentBatchWaitsForAcquire_{false};
    struct BatchCommands {
        std::vector<VkCommandBuffer> buffers;
        std::size_t used{};
    };
    VkCommandBuffer pendingCommandBuffer_{VK_NULL_HANDLE};
    VkQueue pendingQueue_{VK_NULL_HANDLE};
    VkCommandPool pendingCommandPool_{VK_NULL_HANDLE};
    RenderQueue pendingQueueKind_{RenderQueue::Graphics};
    std::uint32_t pendingBatchIndex_{UINT32_MAX};
    std::vector<std::uint32_t> pendingWaitBatches_;
    std::uint64_t pendingBatchUploadWaitValue_{0};
    bool pendingBatchWaitsForAcquire_{false};
    VkQueue activeQueue_{VK_NULL_HANDLE};
    RenderQueue activeQueueKind_{RenderQueue::Graphics};
    VkPhysicalDeviceFeatures fixedFunctionFeatures_{};
    std::uint32_t maxIndirectDrawCount_{1};
    float maxAnisotropy_{1};
    std::uint32_t timestampCursor_{0};
    std::uint64_t timestampFrame_{0};
    std::uint32_t timestampEnd_{0};
    float timestampPeriod_{0.0f};
    std::uint32_t imageIndex_{0};
    bool frameActive_{false};
    bool imageAcquired_{false};
    bool vsync_{true};
    bool renderPassActive_{false};
    VkRenderPass activeRenderPass_{VK_NULL_HANDLE};
    bool computeQueueActive_{false};
    bool frameSetupPending_{false};
    std::uint32_t currentRenderTarget_{0};
    std::uint32_t graphicsFamily_{0};
    std::uint32_t presentFamily_{0};
    std::uint32_t computeFamily_{UINT32_MAX};
    std::uint32_t copyFamily_{UINT32_MAX};
    VkPhysicalDeviceMemoryProperties memoryProperties_{};
    GpuMemoryAllocator gpuMemoryAllocator_{};
    std::unordered_map<std::uint64_t, VkDeviceMemory> gpuMemoryBlocks_;
    // Only frame-owned, fully initialized uniforms and streams use this coherent
    // device-local heap. Keep the BAR reservation bounded even on discrete GPUs.
    struct UniformBlock {
        VkDeviceMemory memory{};
        std::uint8_t *mapped{};
    };
    GpuMemoryAllocator uniformAllocator_{{1u << 20, 48u << 20}};
    std::unordered_map<std::uint64_t, UniformBlock> uniformBlocks_;
    using ResourceMap = std::unordered_map<std::uint32_t, ResourceRecord>;
    using StreamPool = TransientStreamPool<ResourceMap>;
    ResourceMap resources_;
    std::unordered_map<VkImage, NativeState> imageUsages_;
    std::unordered_map<VkBuffer, NativeState> bufferUsages_;
    struct RetiredDescriptorSets {
        VkDescriptorPool pool{VK_NULL_HANDLE};
        std::vector<VkDescriptorSet> sets;
    };
    struct UploadPage {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        std::uint8_t *mapped{};
        VkDeviceSize capacity{}, used{};
        bool coherent{};
    };
    // Synchronous reads never overlap. Keep one device-local lifetime for the
    // staging allocation and commands, independent of the rotating frame pools.
    struct ReadbackState {
        UploadPage page;
        VkCommandPool pool{};
        VkCommandBuffer command{};
        VkFence fence{};
    } readback_;
    struct CachedFramebuffer {
        VkRenderPass pass{};
        VkFramebuffer framebuffer{};
        std::vector<VkImageView> views;
        std::uint32_t width{}, height{};
        std::uint64_t generation{};
    };
    struct FrameSlot {
        VkCommandPool graphics{}, compute{}, copy{}, upload{};
        std::unordered_map<VkCommandPool, BatchCommands> commands;
        std::vector<VkSemaphore> producers;
        std::uint64_t generation{};
        VkSemaphore acquired{};
        VkFence fence{}, platformFence{};
        bool submitted{}, platformSubmitted{}, uploadsPending{};
        VkQueryPool timestamps{};
        std::uint32_t timestampCount{};
        std::uint64_t timestampFrame{};
        std::unordered_multimap<std::uint64_t, CachedFramebuffer> framebuffers;
        std::vector<ResourceRecord> resources;
        std::vector<RetiredDescriptorSets> descriptors;
        VkDescriptorPool transientPool{};
        bool transientPoolFull{};
        std::vector<BindlessTableRecord> tables;
        std::vector<UploadPage> pages;
        VkDeviceSize uploadBytes{};
        std::unordered_map<std::size_t, std::vector<ResourceRecord>> spareUniforms;
        std::size_t uniformBytes{}, uniformCount{};
        StreamPool spareStreams;
    };
    std::array<FrameSlot, 3> frames_{};
    std::size_t frameIndex_{};
    bool slotPrepared_{false};
    FrameSlot &frame() noexcept { return frames_[frameIndex_]; }
    const FrameSlot &frame() const noexcept { return frames_[frameIndex_]; }
    VkCommandBuffer uploadCommand_{};
    VkFence uploadFence_{};
    VkDeviceSize uniformAlignment_{1}, uniformLimit_{0};
    std::unique_ptr<IShaderCompiler> shaderCompiler_{create_shader_compiler()};
    ResourceRecord *boundPipeline_{nullptr};
    ResourceRecord *boundMaterial_{nullptr};
    ResourceHandle boundMaterialHandle_{};
    RenderCapabilities capabilities_{};
    RenderStats stats_{};
    std::string lastError_;
    bool descriptorIndexingEnabled_{false};
    std::unordered_map<std::uint32_t, BindlessTableRecord> bindlessTables_;
    std::uint32_t nextBindlessTable_{1};
    std::uint32_t boundBindlessTable_{0};
    std::vector<std::string> debugLabelStorage_;
    bool prepare_readback(VkDeviceSize bytes) {
        auto &staging = readback_;
        if (!staging.pool) {
            VkCommandPoolCreateInfo pool{};
            pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            pool.queueFamilyIndex = graphicsFamily_;
            if (vkCreateCommandPool(device_, &pool, nullptr, &staging.pool) != VK_SUCCESS)
                return false;
        } else if (vkResetCommandPool(device_, staging.pool, 0) != VK_SUCCESS) {
            return device_failure("Vulkan readback pool reset failed");
        }
        if (!staging.command) {
            VkCommandBufferAllocateInfo allocate{};
            allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            allocate.commandPool = staging.pool;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = 1;
            if (vkAllocateCommandBuffers(device_, &allocate, &staging.command) != VK_SUCCESS)
                return false;
        }
        if (!staging.fence) {
            VkFenceCreateInfo fence{};
            fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if (vkCreateFence(device_, &fence, nullptr, &staging.fence) != VK_SUCCESS)
                return false;
        }
        if (staging.page.capacity < bytes) {
            release_page(staging.page);
            if (!create_page(bytes, staging.page, true))
                return false;
        }
        return true;
    }
    bool read_native_image(VkImage image, VkFormat format, VkExtent2D extent,
                           std::uint32_t mipLevels, std::uint32_t layers, VkImageLayout layout,
                           const TextureReadbackRequest &request, TextureReadback &output) {
        const bool rgba8 = format == VK_FORMAT_R8G8B8A8_UNORM ||
                           format == VK_FORMAT_R8G8B8A8_SRGB ||
                           format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
        const std::uint32_t pixelSize = format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8u : 4u;
        if (!image ||
            (!rgba8 && format != VK_FORMAT_R16G16B16A16_SFLOAT && format != VK_FORMAT_R32_SFLOAT) ||
            layout == VK_IMAGE_LAYOUT_UNDEFINED || request.mipLevel >= mipLevels ||
            request.layer >= layers)
            return false;
        const auto fullWidth = std::max(1u, extent.width >> request.mipLevel);
        const auto fullHeight = std::max(1u, extent.height >> request.mipLevel);
        if (request.x >= fullWidth || request.y >= fullHeight)
            return false;
        const auto width = request.width ? request.width : fullWidth - request.x;
        const auto height = request.height ? request.height : fullHeight - request.y;
        const std::uint64_t bytes = static_cast<std::uint64_t>(width) * height * pixelSize;
        if (width > fullWidth - request.x || height > fullHeight - request.y ||
            bytes > request.maxBytes || bytes > SIZE_MAX)
            return false;
        if (capabilities_.deviceState == RenderDeviceState::Lost || !prepare_readback(bytes))
            return false;
        auto &staging = readback_;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(staging.command, &begin) != VK_SUCCESS)
            return false;
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.oldLayout = layout;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, request.mipLevel, 1, request.layer,
                                    1};
        vkCmdPipelineBarrier(staging.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, request.mipLevel, request.layer, 1};
        copy.imageOffset = {static_cast<std::int32_t>(request.x),
                            static_cast<std::int32_t>(request.y), 0};
        copy.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(staging.command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               staging.page.buffer, 1, &copy);
        std::swap(barrier.oldLayout, barrier.newLayout);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(staging.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
        VkBufferMemoryBarrier host{};
        host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = staging.page.buffer;
        host.size = bytes;
        vkCmdPipelineBarrier(staging.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0, nullptr);
        if (vkEndCommandBuffer(staging.command) != VK_SUCCESS)
            return false;
        // Join pending uploads and the copy in a single submit. The graph
        // timeline includes compute/copy producers. A WSI capture is already
        // ordered after rendering on this graphics queue, before presentation.
        const bool surface = layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkCommandBuffer uploads{};
        if (!surface && uploadCommand_) {
            uploads = std::exchange(uploadCommand_, VK_NULL_HANDLE);
            if (vkEndCommandBuffer(uploads) != VK_SUCCESS)
                return device_failure("Vulkan upload command buffer finalization failed");
        }
        if (!submit_graphics_step(staging.command, staging.fence, uploads))
            return false;
        if (vkWaitForFences(device_, 1, &staging.fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
            return device_failure("Vulkan readback fence wait failed");
        if (!surface && slotPrepared_ && (uploads || frame().uploadsPending)) {
            frame().uploadsPending = false;
            if (!reset_uploads(frame()))
                return false;
        }
        if (!staging.page.coherent) {
            VkMappedMemoryRange invalidate{};
            invalidate.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            invalidate.memory = staging.page.memory;
            invalidate.size = VK_WHOLE_SIZE;
            if (vkInvalidateMappedMemoryRanges(device_, 1, &invalidate) != VK_SUCCESS)
                return false;
        }
        output.data.assign(staging.page.mapped, staging.page.mapped + bytes);
        output.width = width;
        output.height = height;
        output.rowPitch = static_cast<std::size_t>(width) * pixelSize;
        if (staging.page.capacity > (64u << 20))
            release_page(staging.page);
        return true;
    }
    void capture_ui_surface(VkImage image, VkFormat format, VkExtent2D extent,
                            std::uintptr_t window) {
#if defined(SHINKOU_PLATFORM_WINDOWS)
        if (uiCaptureWritten_)
            return;
        const auto request = editor_gpu_capture_request();
        if (!request || request->window != window)
            return;
        TextureReadback pixels;
        if (read_native_image(image, format, extent, 1, 1, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, {},
                              pixels))
            uiCaptureWritten_ = write_editor_gpu_capture(*request, pixels,
                                                         format == VK_FORMAT_R8G8B8A8_UNORM ||
                                                             format == VK_FORMAT_R8G8B8A8_SRGB);
#endif
    }
    std::filesystem::path pipeline_cache_path() const {
        VkPhysicalDeviceProperties properties{};
        if (physicalDevice_ != VK_NULL_HANDLE)
            vkGetPhysicalDeviceProperties(physicalDevice_, &properties);
        const auto key = std::to_string(properties.vendorID) + "_" +
                         std::to_string(properties.deviceID) + "_" +
                         std::to_string(properties.driverVersion) + "_" +
                         std::to_string(VK_VERSION_MAJOR(properties.apiVersion)) + "_" +
                         std::to_string(VK_VERSION_MINOR(properties.apiVersion));
        if (const auto *directory = std::getenv("SHINKOU_PIPELINE_CACHE_DIR"))
            return std::filesystem::path(directory) / (key + ".vpc");
        return std::filesystem::temp_directory_path() / "shinkou_pipeline_cache" / (key + ".vpc");
    }
    std::vector<std::uint8_t> load_pipeline_cache() const {
        std::ifstream stream(pipeline_cache_path(), std::ios::binary | std::ios::ate);
        if (!stream)
            return {};
        const auto size = stream.tellg();
        if (size <= 0 || size > static_cast<std::streamoff>(1ull << 30))
            return {};
        std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
        stream.seekg(0);
        if (!stream.read(reinterpret_cast<char *>(data.data()), size))
            return {};
        if (data.size() < 32)
            return {};
        VkPhysicalDeviceProperties properties{};
        if (physicalDevice_ != VK_NULL_HANDLE)
            vkGetPhysicalDeviceProperties(physicalDevice_, &properties);
        const auto header = reinterpret_cast<const std::uint32_t *>(data.data());
        const auto headerVersion = header[0];
        const auto headerVendor = header[2];
        const auto headerDevice = header[3];
        if (headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
            headerVendor != properties.vendorID || headerDevice != properties.deviceID)
            return {};
        return data;
    }
    void save_pipeline_cache() const {
        if (device_ == VK_NULL_HANDLE || pipelineCache_ == VK_NULL_HANDLE)
            return;
        std::size_t size = 0;
        if (vkGetPipelineCacheData(device_, pipelineCache_, &size, nullptr) != VK_SUCCESS ||
            size == 0)
            return;
        std::vector<std::uint8_t> data(size);
        if (vkGetPipelineCacheData(device_, pipelineCache_, &size, data.data()) != VK_SUCCESS)
            return;
        std::error_code error;
        const auto path = pipeline_cache_path();
        std::filesystem::create_directories(path.parent_path(), error);
        if (error)
            return;
        const auto temporary = path.string() + ".tmp";
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream)
            return;
        stream.write(reinterpret_cast<const char *>(data.data()),
                     static_cast<std::streamsize>(size));
        stream.close();
        if (stream) {
            std::filesystem::remove(path, error);
            error.clear();
            std::filesystem::rename(temporary, path, error);
        }
        if (error)
            std::filesystem::remove(temporary, error);
    }
    VkCommandBuffer recording_command() const noexcept {
        return activeCommandBuffer_;
    }
    VkQueue queue_for(RenderQueue queue) const noexcept {
        if (queue == RenderQueue::Compute && computeQueue_ != VK_NULL_HANDLE)
            return computeQueue_;
        if (queue == RenderQueue::Copy && copyQueue_ != VK_NULL_HANDLE)
            return copyQueue_;
        return graphicsQueue_;
    }
    VkCommandPool pool_for(RenderQueue queue) const noexcept {
        if (queue == RenderQueue::Compute && frame().compute != VK_NULL_HANDLE)
            return frame().compute;
        if (queue == RenderQueue::Copy && frame().copy != VK_NULL_HANDLE)
            return frame().copy;
        if (queue == RenderQueue::Copy && copyFamily_ == computeFamily_ && frame().compute)
            return frame().compute;
        return frame().graphics;
    }
    QueueFamilyMap queue_family_map() const noexcept {
        return {graphicsFamily_, computeFamily_, copyFamily_};
    }
    static VkImageAspectFlags image_aspect_mask(const ResourceRecord &resource) noexcept {
        if (!resource.depthStencil)
            return VK_IMAGE_ASPECT_COLOR_BIT;
        return resource.format == VK_FORMAT_D24_UNORM_S8_UINT ||
                       resource.format == VK_FORMAT_D32_SFLOAT_S8_UINT
                   ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                   : VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    bool record_ownership_barrier(VkCommandBuffer command,
                                  const VulkanQueueFamilyOwnershipTransfer &transfer,
                                  const ResourceRecord &resource) {
        if (command == VK_NULL_HANDLE || transfer.srcQueueFamilyIndex == kIgnoredQueueFamily ||
            transfer.dstQueueFamilyIndex == kIgnoredQueueFamily ||
            transfer.srcQueueFamilyIndex == transfer.dstQueueFamilyIndex) {
            lastError_ = "Vulkan ownership barrier has invalid queue families";
            return false;
        }
        const auto srcStage = static_cast<VkPipelineStageFlags>(transfer.srcStageMask);
        const auto dstStage = static_cast<VkPipelineStageFlags>(transfer.dstStageMask);
        if (transfer.resourceType == VulkanBarrierResource::Buffer) {
            if (resource.buffer == VK_NULL_HANDLE) {
                lastError_ = "Vulkan ownership barrier has no buffer handle";
                return false;
            }
            VkBufferMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            barrier.srcAccessMask = static_cast<VkAccessFlags>(transfer.srcAccessMask);
            barrier.dstAccessMask = static_cast<VkAccessFlags>(transfer.dstAccessMask);
            barrier.srcQueueFamilyIndex = transfer.srcQueueFamilyIndex;
            barrier.dstQueueFamilyIndex = transfer.dstQueueFamilyIndex;
            barrier.buffer = resource.buffer;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 0, nullptr, 1, &barrier, 0,
                                 nullptr);
            ++stats_.barriers;
            return true;
        }
        if (resource.image == VK_NULL_HANDLE) {
            lastError_ = "Vulkan ownership barrier has no image handle";
            return false;
        }
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = static_cast<VkAccessFlags>(transfer.srcAccessMask);
        barrier.dstAccessMask = static_cast<VkAccessFlags>(transfer.dstAccessMask);
        barrier.oldLayout =
            static_cast<VkImageLayout>(static_cast<std::int32_t>(transfer.oldLayout));
        barrier.newLayout =
            static_cast<VkImageLayout>(static_cast<std::int32_t>(transfer.newLayout));
        barrier.srcQueueFamilyIndex = transfer.srcQueueFamilyIndex;
        barrier.dstQueueFamilyIndex = transfer.dstQueueFamilyIndex;
        barrier.image = resource.image;
        barrier.subresourceRange.aspectMask = image_aspect_mask(resource);
        barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
        barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
        vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        ++stats_.barriers;
        return true;
    }
    bool submit_batch(VkCommandBuffer command, VkQueue queue, std::uint32_t batchIndex,
                      const std::vector<std::uint32_t> &dependencies, bool waitForAcquire,
                      std::uint64_t uploadValue, bool lastBatch, bool willPresent) {
        const auto fail = [&](const char *message) {
            lastError_ = message;
            // Recorded resource states may not match the device after a failed
            // submit. Never retry the same command buffer, fence or WSI signal.
            capabilities_.deviceState = RenderDeviceState::Lost;
            return false;
        };
        if (!command || !queue || frame().submitted ||
            batchIndex < batchSignals_.size() || batchIndex == UINT32_MAX)
            return fail("Vulkan batch submission order is invalid");
        if (vkEndCommandBuffer(command) != VK_SUCCESS)
            return fail("Vulkan batch command buffer finalization failed");

        auto &waits = submitWaits_;
        auto &stages = submitStages_;
        auto &waitValues = submitValues_;
        waits.clear();
        stages.clear();
        waitValues.clear();
        const auto wait = [&](VkSemaphore semaphore, VkPipelineStageFlags stage,
                              std::uint64_t value) {
            waits.push_back(semaphore);
            stages.push_back(stage);
            if (timelineSemaphoreSupported_)
                waitValues.push_back(value);
        };
        if (waitForAcquire)
            wait(frame().acquired, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0);
        if (timelineSemaphoreSupported_) {
            const auto waitProducer = [&](VkSemaphore producer) {
                wait(producer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, frame().generation);
            };
            // Join independent compute/copy work into the slot fence as well.
            // Signalling the next frame before those queues finish would race
            // shared depth, transient textures, or a subsequent buffer upload.
            if (lastBatch) {
                for (const auto producer : batchSignals_)
                    if (producer)
                        waitProducer(producer);
            } else {
                for (const auto producer : dependencies) {
                    if (producer >= batchSignals_.size() || !batchSignals_[producer])
                        return fail("Vulkan queue batch wait references an unsignaled batch");
                    waitProducer(batchSignals_[producer]);
                }
            }
            if (uploadValue)
                wait(queueTimeline_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, uploadValue);
        } else if (!batchSignals_.empty()) {
            // Binary semaphores have one consumer. A chain preserves every
            // earlier dependency even on devices without timeline support.
            wait(batchSignals_.back(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
        }

        const VkFence fence = lastBatch ? frame().fence : VK_NULL_HANDLE;
        VkSemaphore signal = VK_NULL_HANDLE;
        std::array<VkSemaphore, 2> signals{};
        std::array<std::uint64_t, 2> signalValues{};
        std::uint32_t signalCount = 0;
        if (!lastBatch) {
            batchSignals_.resize(static_cast<std::size_t>(batchIndex) + 1, VK_NULL_HANDLE);
            auto &producers = frame().producers;
            if (producers.size() < batchSignals_.size())
                producers.resize(batchSignals_.size(), VK_NULL_HANDLE);
            if (!producers[batchIndex]) {
                VkSemaphoreTypeCreateInfo type{};
                type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
                type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
                VkSemaphoreCreateInfo info{};
                info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
                if (timelineSemaphoreSupported_)
                    info.pNext = &type;
                if (vkCreateSemaphore(device_, &info, nullptr, &producers[batchIndex]) != VK_SUCCESS)
                    return fail("Vulkan batch semaphore creation failed");
            }
            signal = producers[batchIndex];
            signalValues[signalCount] = timelineSemaphoreSupported_ ? frame().generation : 0;
            signals[signalCount++] = signal;
        } else {
            if (vkResetFences(device_, 1, &frame().fence) != VK_SUCCESS)
                return fail("Vulkan frame fence reset failed");
            if (timelineSemaphoreSupported_) {
                signalValues[signalCount] = queueValue_ + 1;
                signals[signalCount++] = queueTimeline_;
            }
        }
        if (willPresent)
            signals[signalCount++] = presentSemaphores_[imageIndex_];

        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = static_cast<std::uint32_t>(waits.size());
        submit.pWaitSemaphores = waits.data();
        submit.pWaitDstStageMask = stages.data();
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        submit.signalSemaphoreCount = signalCount;
        submit.pSignalSemaphores = signals.data();
        VkTimelineSemaphoreSubmitInfo timeline{};
        if (timelineSemaphoreSupported_) {
            // Binary acquisition and presentation semaphores occupy zero-valued
            // slots in the same arrays as timeline waits and signals.
            timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            timeline.waitSemaphoreValueCount = submit.waitSemaphoreCount;
            timeline.pWaitSemaphoreValues = waitValues.data();
            timeline.signalSemaphoreValueCount = signalCount;
            timeline.pSignalSemaphoreValues = signalValues.data();
            submit.pNext = &timeline;
        }
        if (vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS)
            return fail("Vulkan queue submission failed");
        if (lastBatch) {
            frame().submitted = true;
            if (timelineSemaphoreSupported_)
                ++queueValue_;
            frame().timestampCount = timestampCursor_;
            frame().timestampFrame = stats_.frames;
        } else {
            batchSignals_[batchIndex] = signal;
        }
        ++stats_.queueSubmissions;
        return true;
    }
    bool finalize_pending_queue_batch(bool lastBatch = false) {
        if (pendingCommandBuffer_ == VK_NULL_HANDLE)
            return true;
        const bool submitted = submit_batch(pendingCommandBuffer_, pendingQueue_, pendingBatchIndex_,
                                            pendingWaitBatches_, pendingBatchWaitsForAcquire_,
                                            pendingBatchUploadWaitValue_, lastBatch, false);
        pendingBatchUploadWaitValue_ = 0;
        pendingCommandBuffer_ = VK_NULL_HANDLE;
        pendingQueue_ = VK_NULL_HANDLE;
        pendingCommandPool_ = VK_NULL_HANDLE;
        pendingBatchIndex_ = UINT32_MAX;
        pendingWaitBatches_.clear();
        pendingBatchWaitsForAcquire_ = false;
        return submitted;
    }
    bool record_ownership_transfer(ResourceHandle handle, ResourceRecord &resource,
                                   ResourceUsage before, ResourceUsage after) {
        if (resource.concurrentSharing || resource.ownerBatch == UINT32_MAX)
            return true;
        const auto families = queue_family_map();
        if (families.same_family(resource.ownerQueue, activeQueueKind_))
            return true;
        const QueueSyncRequest request{handle, resource.ownerQueue, activeQueueKind_,  before,
                                       after,  resource.ownerBatch, currentBatchIndex_};
        const auto plan = VulkanQueueSyncPlanner::build({request}, families);
        std::string planError;
        if (!VulkanQueueSyncPlanner::validate(plan, &planError) ||
            !plan.requiresOwnershipTransfer() || plan.releaseBarriers.empty() ||
            plan.acquireBarriers.empty()) {
            lastError_ = "Vulkan ownership plan is invalid: " + planError;
            return false;
        }
        if (pendingCommandBuffer_ == VK_NULL_HANDLE || pendingBatchIndex_ != resource.ownerBatch ||
            pendingQueueKind_ != resource.ownerQueue) {
            lastError_ = "Vulkan ownership release batch is no longer pending";
            return false;
        }
        if (std::find(currentWaitBatches_.begin(), currentWaitBatches_.end(), pendingBatchIndex_) ==
            currentWaitBatches_.end()) {
            currentWaitBatches_.push_back(pendingBatchIndex_);
        }
        if (!record_ownership_barrier(pendingCommandBuffer_, plan.releaseBarriers.front(),
                                      resource))
            return false;
        if (!finalize_pending_queue_batch())
            return false;
        if (resource.image != VK_NULL_HANDLE && renderPassActive_) {
            vkCmdEndRenderPass(activeCommandBuffer_);
            renderPassActive_ = false;
            activeRenderPass_ = VK_NULL_HANDLE;
        }
        if (!record_ownership_barrier(activeCommandBuffer_, plan.acquireBarriers.front(), resource))
            return false;
        resource.ownerQueue = activeQueueKind_;
        resource.ownerBatch = currentBatchIndex_;
        return true;
    }
    static VKAPI_ATTR VkBool32 VKAPI_CALL
    debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                   const VkDebugUtilsMessengerCallbackDataEXT *data, void *userData) {
        if (userData) {
            auto *backend = static_cast<VulkanBackend *>(userData);
            ++backend->stats_.validationMessages;
            if (data && data->pMessage) {
                const char *level =
                    (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0
                        ? "error"
                        : ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0
                               ? "warning"
                               : "info");
                backend->stats_.validationDiagnostics.emplace_back(std::string(level) + ": " +
                                                                   data->pMessage);
                std::fprintf(stderr, "Vulkan %s: %s\n", level, data->pMessage);
            }
        }
        return VK_FALSE;
    }
    static VkResult create_debug_messenger(VkInstance instance,
                                           const VkDebugUtilsMessengerCreateInfoEXT &info,
                                           VkDebugUtilsMessengerEXT *messenger) {
        const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        return create ? create(instance, &info, nullptr, messenger)
                      : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    static void destroy_debug_messenger(VkInstance instance, VkDebugUtilsMessengerEXT messenger) {
        const auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy)
            destroy(instance, messenger, nullptr);
    }
    void clear_dynamic_render_passes() {
        for (const auto &[key, renderPass] : dynamicRenderPasses_) {
            renderPassCompatibility_.erase(renderPass);
            if (renderPass != VK_NULL_HANDLE)
                vkDestroyRenderPass(device_, renderPass, nullptr);
        }
        dynamicRenderPasses_.clear();
    }
    VkDescriptorPool create_descriptor_pool(std::uint32_t multiplier, bool transient = false) {
        const std::uint32_t safeMultiplier = std::min<std::uint32_t>(multiplier, 64u);
        VkDescriptorPoolSize poolSizes[] = {
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096u * safeMultiplier},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096u * safeMultiplier},
            {VK_DESCRIPTOR_TYPE_SAMPLER, 1024u * safeMultiplier},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096u * safeMultiplier},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 512u * safeMultiplier},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096u * safeMultiplier},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048u * safeMultiplier}};
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        if (!transient)
            poolInfo.flags =
                VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT |
                (descriptorIndexingEnabled_ ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0);
        poolInfo.maxSets = 512u * safeMultiplier;
        poolInfo.poolSizeCount = static_cast<std::uint32_t>(std::size(poolSizes));
        poolInfo.pPoolSizes = poolSizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(device_, &poolInfo, nullptr, &pool) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        if (transient)
            return pool;
        descriptorPools_.push_back(pool);
        if (descriptorPool_ == VK_NULL_HANDLE)
            descriptorPool_ = pool;
        return pool;
    }
    bool allocate_descriptor_sets(std::uint32_t count, const VkDescriptorSetLayout *layouts,
                                  VkDescriptorSet *sets, VkDescriptorPool &allocatedPool,
                                  const void *pNext = nullptr) {
        if (count == 0 || !layouts || !sets)
            return false;
        VkDescriptorSetAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocation.pNext = pNext;
        allocation.descriptorSetCount = count;
        allocation.pSetLayouts = layouts;
        for (const auto pool : descriptorPools_) {
            allocation.descriptorPool = pool;
            const auto result = vkAllocateDescriptorSets(device_, &allocation, sets);
            if (result == VK_SUCCESS) {
                allocatedPool = pool;
                return true;
            }
            if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
                break;
        }
        const auto multiplier = descriptorPools_.empty()
                                    ? 1u
                                    : (1u << std::min<std::size_t>(descriptorPools_.size(), 6u));
        const auto pool = create_descriptor_pool(multiplier);
        if (pool == VK_NULL_HANDLE)
            return false;
        allocation.descriptorPool = pool;
        if (vkAllocateDescriptorSets(device_, &allocation, sets) != VK_SUCCESS)
            return false;
        allocatedPool = pool;
        return true;
    }
    bool allocate_material_sets(ResourceRecord &material, VkDescriptorSetAllocateInfo allocation,
                                VkDescriptorSet *sets, bool usesBindless) {
        auto &slot = frame();
        // Keep ordinary graph snapshots immutable until this slot completes.
        // Large workloads spill to the general pools with per-set retirement.
        if (material.transientMaterial && frameActive_ && !usesBindless && !slot.transientPoolFull) {
            if (!slot.transientPool)
                slot.transientPool = create_descriptor_pool(1, true);
            if (slot.transientPool) {
                allocation.descriptorPool = slot.transientPool;
                const auto result = vkAllocateDescriptorSets(device_, &allocation, sets);
                if (result == VK_SUCCESS) {
                    material.descriptorPool = slot.transientPool;
                    material.descriptorFrame = stats_.frames;
                    return true;
                }
                if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
                    return false;
            }
            slot.transientPoolFull = true;
        }
        return allocate_descriptor_sets(allocation.descriptorSetCount, allocation.pSetLayouts,
                                        sets, material.descriptorPool);
    }
  public:
    ~VulkanBackend() override {
        if (device_ != VK_NULL_HANDLE)
            vkDeviceWaitIdle(device_);
        if (readback_.fence)
            vkDestroyFence(device_, readback_.fence, nullptr);
        if (readback_.pool)
            vkDestroyCommandPool(device_, readback_.pool, nullptr);
        release_page(readback_.page);
        destroy_frame_slots();
        for (auto &weak : rayLighting_)
            if (auto lighting=weak.lock()) lighting->detach();
        rayQueries_.reset();
        save_pipeline_cache();
        while (!resources_.empty())
            destroy_resource(
                ResourceHandle{resources_.begin()->first, resources_.begin()->second.kind});
        release_retired(frame());
        transientTextures_.clear([&](auto &resource) { release_resource(resource); });
        for (const auto &[id, block] : uniformBlocks_) {
            vkUnmapMemory(device_, block.memory);
            vkFreeMemory(device_, block.memory, nullptr);
        }
        uniformBlocks_.clear();
        for (auto &block : gpuMemoryBlocks_)
            if (block.second != VK_NULL_HANDLE)
                vkFreeMemory(device_, block.second, nullptr);
        gpuMemoryBlocks_.clear();
        for (auto &table : bindlessTables_) {
            if (table.second.set != VK_NULL_HANDLE && table.second.pool != VK_NULL_HANDLE) {
                vkFreeDescriptorSets(device_, table.second.pool, 1, &table.second.set);
            }
        }
        bindlessTables_.clear();
        if (bindlessLayout_ != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(device_, bindlessLayout_, nullptr);
        if (defaultSampler_ != VK_NULL_HANDLE)
            vkDestroySampler(device_, defaultSampler_, nullptr);
        for (const auto pool : descriptorPools_) {
            if (pool != VK_NULL_HANDLE)
                vkDestroyDescriptorPool(device_, pool, nullptr);
        }
        descriptorPools_.clear();
        descriptorPool_ = VK_NULL_HANDLE;
        if (pipelineCache_ != VK_NULL_HANDLE)
            vkDestroyPipelineCache(device_, pipelineCache_, nullptr);
        if (queueTimeline_ != VK_NULL_HANDLE)
            vkDestroySemaphore(device_, queueTimeline_, nullptr);
        for (auto framebuffer : framebuffers_)
            vkDestroyFramebuffer(device_, framebuffer, nullptr);
        if (renderPass_ != VK_NULL_HANDLE)
            vkDestroyRenderPass(device_, renderPass_, nullptr);
        if (overlayLoadRenderPass_ != VK_NULL_HANDLE)
            vkDestroyRenderPass(device_, overlayLoadRenderPass_, nullptr);
        if (depthOnlyRenderPass_ != VK_NULL_HANDLE)
            vkDestroyRenderPass(device_, depthOnlyRenderPass_, nullptr);
        if (depthOnlyLoadRenderPass_ != VK_NULL_HANDLE)
            vkDestroyRenderPass(device_, depthOnlyLoadRenderPass_, nullptr);
        clear_dynamic_render_passes();
        if (depthView_ != VK_NULL_HANDLE)
            vkDestroyImageView(device_, depthView_, nullptr);
        if (depthImage_ != VK_NULL_HANDLE)
            vkDestroyImage(device_, depthImage_, nullptr);
        if (depthMemory_ != VK_NULL_HANDLE)
            vkFreeMemory(device_, depthMemory_, nullptr);
        for (auto view : swapchainViews_)
            vkDestroyImageView(device_, view, nullptr);
        for (auto semaphore : presentSemaphores_)
            if (semaphore)
                vkDestroySemaphore(device_, semaphore, nullptr);
        if (swapchain_ != VK_NULL_HANDLE)
            vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        if (debugMessenger_ != VK_NULL_HANDLE)
            destroy_debug_messenger(instance_, debugMessenger_);
        if (surface_ != VK_NULL_HANDLE)
            vkDestroySurfaceKHR(instance_, surface_, nullptr);
        dlss_.shutdown([device = device_, instance = instance_] {
            if (device != VK_NULL_HANDLE)
                vkDestroyDevice(device, nullptr);
            if (instance != VK_NULL_HANDLE)
                vkDestroyInstance(instance, nullptr);
        });
    }

  private:
    DlssRuntime dlss_;
    std::unique_ptr<VulkanQueries> rayQueries_;
    std::vector<std::weak_ptr<VulkanLighting>> rayLighting_;
    std::shared_ptr<DxrLighting> create_ray_lighting() override {
        if (!rayQueries_ || frameActive_ || !graphicsQueue_)
            throw std::runtime_error("Vulkan lighting requires enabled ray queries outside a frame");
        auto lighting=std::make_shared<VulkanLighting>(*this,device_,physicalDevice_,
                                                       graphicsFamily_,graphicsQueue_);
        rayLighting_.erase(std::remove_if(rayLighting_.begin(),rayLighting_.end(),
            [](const auto &weak){return weak.expired();}),rayLighting_.end());
        rayLighting_.push_back(lighting);
        return lighting;
    }
    bool create_ray_view(VkBuffer buffer, std::shared_ptr<void> owner, ResourceHandle target,
                         std::size_t bytes) override {
        if (!target || target.kind != ResourceKind::Buffer || !buffer || !owner || !bytes)
            return false;
        ResourceRecord view;
        view.buffer = buffer;
        view.size = bytes;
        view.alias = true;
        view.rayOwner = std::move(owner);
        if (!resources_.emplace(target.id, std::move(view)).second)
            return false;
        ++stats_.resourceCreates;
        return true;
    }
    bool trace_rays(const RayScene &scene, const std::vector<TraceRay> &rays,
                    std::vector<RayHit> &hits, std::string &error) override {
        if (!rayQueries_ || frameActive_) {
            error = "Vulkan ray queries require an enabled device outside a frame";
            return false;
        }
        try {
            rayQueries_->trace(graphicsQueue_, scene, rays, hits);
            return true;
        } catch (const std::exception &e) {
            error = e.what();
            capabilities_.hardware.rayDiagnostic = error;
            rayQueries_.reset();
            capabilities_.supportsRayTracing = false;
            capabilities_.hardware.rayApi = RayTracingApi::None;
            return false;
        }
    }
    static bool ray_shader_available() {
#ifdef SHINKOU_RAY_SPIRV
        return true;
#else
        return false;
#endif
    }

  public:
    bool dlss_resolution(DlssMode mode, unsigned width, unsigned height, unsigned &w,
                         unsigned &h) override {
        if (!capabilities_.supportsDlss)
            return false;
        wait_idle();
        return dlss_.resolution(mode, width, height, w, h);
    }
    bool evaluate_dlss(const DlssFrame &frame) override {
        if (!capabilities_.supportsDlss)
            return false;
        meshBindings_ = {};
        if (renderPassActive_) {
            vkCmdEndRenderPass(recording_command());
            renderPassActive_ = false;
            activeRenderPass_ = VK_NULL_HANDLE;
        }
        boundPipeline_ = nullptr;
        const bool success = dlss_.evaluate(frame, recording_command(), [&](ResourceHandle handle) {
            const auto &record = resources_.at(handle.id);
            return ngx::Image{
                reinterpret_cast<void *>(record.image),
                reinterpret_cast<void *>(record.sampledView ? record.sampledView : record.view),
                static_cast<unsigned>(record.format)};
        });
        if (!success)
            capabilities_.supportsDlss = false;
        else
            ++stats_.dispatchCalls;
        return success;
    }
    RenderCapabilities capabilities() const noexcept override {
        return capabilities_;
    }
    std::string last_error() const override {
        return lastError_;
    }
    void clear_error() override {
        lastError_.clear();
    }
    void request_ui_capture() override {
        uiCaptureWritten_ = false;
    }
    bool read_texture(const TextureReadbackRequest &request, TextureReadback &output) override {
        const auto found = resources_.find(request.texture.id);
        if (frameActive_ || request.texture.kind != ResourceKind::Texture2D ||
            found == resources_.end() || found->second.depthStencil ||
            found->second.samples != VK_SAMPLE_COUNT_1_BIT)
            return false;
        if (capabilities_.deviceState == RenderDeviceState::Lost)
            return false;
        if (capabilities_.deviceState != RenderDeviceState::Ready) {
            // A partially submitted graph may lack its final timeline signal.
            wait_idle();
        } else if (!timelineSemaphoreSupported_ && !wait_for_slot(frame())) {
            // Binary-only devices run one frame in flight. Its last batch may
            // have been submitted on a different physical queue.
            return false;
        }
        const auto &source = found->second;
        const auto state = imageUsages_.find(source.image);
        const auto usage = state != imageUsages_.end() ? state->second.usage : source.usage;
        const bool success = read_native_image(source.image, source.format,
                                               {source.width, source.height}, source.mipLevels,
                                               source.layers, layout_of(usage), request, output);
        if (success)
            collect_garbage();
        return success;
    }
#if defined(SHINKOU_WITH_IMGUI)
    bool initialize_imgui() override {
        if (device_ == VK_NULL_HANDLE || renderPass_ == VK_NULL_HANDLE ||
            !ImGui::GetCurrentContext())
            return false;
        ImGui_ImplVulkan_InitInfo info{};
        info.ApiVersion = VK_API_VERSION_1_1;
#if defined(SHINKOU_PLATFORM_WINDOWS)
        ImGui::GetPlatformIO().Platform_CreateVkSurface = [](ImGuiViewport *viewport,
                                                             ImU64 instance, const void *allocator,
                                                             ImU64 *output) -> int {
            VkWin32SurfaceCreateInfoKHR create{};
            create.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
            create.hinstance = GetModuleHandleW(nullptr);
            create.hwnd = static_cast<HWND>(viewport->PlatformHandleRaw);
            VkSurfaceKHR surface = VK_NULL_HANDLE;
            const auto result = vkCreateWin32SurfaceKHR(
                reinterpret_cast<VkInstance>(instance), &create,
                static_cast<const VkAllocationCallbacks *>(allocator), &surface);
            *output = reinterpret_cast<ImU64>(surface);
            return static_cast<int>(result);
        };
#endif
        info.Instance = instance_;
        info.PhysicalDevice = physicalDevice_;
        info.Device = device_;
        info.QueueFamily = graphicsFamily_;
        info.Queue = graphicsQueue_;
        info.RenderPass = renderPass_;
        info.MinImageCount =
            std::max<std::uint32_t>(2, static_cast<std::uint32_t>(swapchainImages_.size()));
        info.ImageCount = std::max(info.MinImageCount, capabilities_.framesInFlight);
        info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
        info.PipelineCache = pipelineCache_;
        info.DescriptorPoolSize = 1000;
        info.MinAllocationSize = 1024 * 1024;
        if (!ImGui_ImplVulkan_Init(&info))
            return false;
        imguiRenderWindow_ = ImGui::GetPlatformIO().Renderer_RenderWindow;
        ImGui::GetPlatformIO().Renderer_RenderWindow = [](ImGuiViewport *viewport, void *argument) {
            auto *self = static_cast<VulkanBackend *>(argument);
            if (!self || !self->imguiRenderWindow_)
                return;
            self->imguiRenderWindow_(viewport, nullptr);
            const auto request = editor_gpu_capture_request();
            if (!request ||
                request->window != reinterpret_cast<std::uintptr_t>(viewport->PlatformHandleRaw))
                return;
            VkImage image{};
            VkFormat format{};
            VkExtent2D extent{};
            if (ImGui_ImplVulkan_GetViewportBackBuffer(viewport, &image, &format, &extent))
                self->capture_ui_surface(
                    image, format, extent,
                    reinterpret_cast<std::uintptr_t>(viewport->PlatformHandleRaw));
        };
        return true;
    }
    void shutdown_imgui() override {
        wait_idle();
        // Descriptors belong to ImGui's pool, images retain engine ownership.
        for (auto &[id, resource] : resources_) {
            (void)id;
            if (resource.imguiSet)
                ImGui_ImplVulkan_RemoveTexture(resource.imguiSet);
            resource.imguiSet = VK_NULL_HANDLE;
        }
        imguiTextures_.clear();
        if (ImGui::GetCurrentContext())
            ImGui_ImplVulkan_Shutdown();
    }
    void new_imgui_frame() override {
        imguiTextures_.clear();
        ImGui_ImplVulkan_NewFrame();
    }
    void invalidate_imgui_fonts() override {
        vkDeviceWaitIdle(device_);
        ImGui_ImplVulkan_DestroyFontsTexture();
    }
    std::uint64_t imgui_texture(ResourceHandle handle) override {
        const auto found = resources_.find(handle.id);
        if (found == resources_.end() || !found->second.view || found->second.layers != 1 ||
            found->second.samples != VK_SAMPLE_COUNT_1_BIT)
            return 0;
        auto &resource = found->second;
        if (!resource.imguiSet)
            resource.imguiSet = ImGui_ImplVulkan_AddTexture(
                defaultSampler_, resource.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        imguiTextures_.push_back(handle);
        return reinterpret_cast<std::uint64_t>(resource.imguiSet);
    }
    void render_imgui(ImDrawData *drawData) override {
        if (!drawData || !frameActive_ || activeCommandBuffer_ == VK_NULL_HANDLE)
            return;
        if (renderPassActive_) {
            vkCmdEndRenderPass(activeCommandBuffer_);
            renderPassActive_ = false;
            activeRenderPass_ = VK_NULL_HANDLE;
        }
        for (const auto texture : imguiTextures_)
            transition_resource(texture, ResourceUsage::ShaderRead);
        imguiTextures_.clear();
        VkRenderPassBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        begin.renderPass = overlayLoadRenderPass_;
        begin.framebuffer = framebuffers_[imageIndex_];
        begin.renderArea.extent = swapchainExtent_;
        vkCmdBeginRenderPass(activeCommandBuffer_, &begin, VK_SUBPASS_CONTENTS_INLINE);
        renderPassActive_ = true;
        activeRenderPass_ = overlayLoadRenderPass_;
        currentRenderTarget_ = 0;
        if (renderPassActive_)
            ImGui_ImplVulkan_RenderDrawData(drawData, activeCommandBuffer_);
        meshBindings_ = {};
        imguiPlatformPending_ = true;
    }
#endif
    bool initialize(const RenderBackendConfig &config) override {
        capabilities_.framesInFlight = std::clamp(config.framesInFlight,2u,3u);
        vsync_ = config.vsync;
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "ShinkouEngine";
        app.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
        app.pEngineName = "ShinkouEngine";
        app.engineVersion = VK_MAKE_VERSION(0, 1, 0);
        std::uint32_t loaderVersion = VK_API_VERSION_1_0;
        if (auto query = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
                vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion")))
            query(&loaderVersion);
        app.apiVersion = config.enableRayTracing && loaderVersion >= VK_API_VERSION_1_2
                             ? VK_API_VERSION_1_2
                             : VK_API_VERSION_1_1;
        VkInstanceCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        createInfo.pApplicationInfo = &app;
        std::vector<const char *> instanceExtensions;
#if defined(SHINKOU_PLATFORM_WINDOWS)
        if (config.nativeWindow) {
            instanceExtensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
            instanceExtensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
        }
#elif defined(SHINKOU_WITH_INPUT)
        if (config.nativeWindow) {
            std::uint32_t count = 0;
            const auto extensions = shinkou_vulkan_extensions(&count);
            if (!extensions || !count)
                return false;
            instanceExtensions.assign(extensions, extensions + count);
        }
#else
        if (config.nativeWindow)
            return false;
#endif
        std::uint32_t instanceExtensionCount = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &instanceExtensionCount, nullptr);
        std::vector<VkExtensionProperties> availableInstanceExtensions(instanceExtensionCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &instanceExtensionCount,
                                               availableInstanceExtensions.data());
        const auto hasInstanceExtension = [&](const char *name) {
            return std::any_of(availableInstanceExtensions.begin(),
                               availableInstanceExtensions.end(), [name](const auto &extension) {
                                   return std::strcmp(extension.extensionName, name) == 0;
                               });
        };
#ifdef VK_KHR_portability_enumeration
        if (hasInstanceExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            instanceExtensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
#endif
        requestHDR_ = config.requestHDR && config.nativeWindow &&
                      hasInstanceExtension(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        if (requestHDR_)
            instanceExtensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        std::uint32_t layerCount = 0;
        vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
        std::vector<VkLayerProperties> layers(layerCount);
        vkEnumerateInstanceLayerProperties(&layerCount, layers.data());
        const bool validationLayerAvailable =
            std::any_of(layers.begin(), layers.end(), [](const auto &layer) {
                return std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0;
            });
        validationEnabled_ = config.enableValidation && validationLayerAvailable &&
                             hasInstanceExtension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        if (validationEnabled_)
            instanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        bool dlssExtensions = config.enableDlss &&
                              (config.adapter.vendor == GpuVendor::Any ||
                               config.adapter.vendor == GpuVendor::Nvidia) &&
                              dlss_.extensions(instanceExtensions, hasInstanceExtension);
        createInfo.enabledExtensionCount = static_cast<std::uint32_t>(instanceExtensions.size());
        createInfo.ppEnabledExtensionNames = instanceExtensions.data();
        const char *validationLayer = "VK_LAYER_KHRONOS_validation";
        if (validationEnabled_) {
            createInfo.enabledLayerCount = 1;
            createInfo.ppEnabledLayerNames = &validationLayer;
        }
        VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{};
        if (validationEnabled_) {
            debugCreateInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
            debugCreateInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                              VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            debugCreateInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                          VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                          VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            debugCreateInfo.pfnUserCallback = &debug_callback;
            debugCreateInfo.pUserData = this;
            createInfo.pNext = &debugCreateInfo;
        }
        if (vkCreateInstance(&createInfo, nullptr, &instance_) != VK_SUCCESS)
            return false;
        if (validationEnabled_ &&
            create_debug_messenger(instance_, debugCreateInfo, &debugMessenger_) != VK_SUCCESS) {
            validationEnabled_ = false;
        }
#if defined(SHINKOU_PLATFORM_WINDOWS)
        if (config.nativeWindow) {
            VkWin32SurfaceCreateInfoKHR surfaceInfo{};
            surfaceInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
            surfaceInfo.hinstance = GetModuleHandleA(nullptr);
            surfaceInfo.hwnd = static_cast<HWND>(config.nativeWindow);
            if (vkCreateWin32SurfaceKHR(instance_, &surfaceInfo, nullptr, &surface_) != VK_SUCCESS)
                return false;
        }
#elif defined(SHINKOU_WITH_INPUT)
        if (config.nativeWindow &&
            !shinkou_vulkan_surface(config.nativeWindow, instance_, &surface_))
            return false;
#endif

        std::uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance_, &count, nullptr);
        if (count == 0)
            return false;
        std::vector<VkPhysicalDevice> devices(count);
        vkEnumeratePhysicalDevices(instance_, &count, devices.data());
        VkPhysicalDevice bestDevice = VK_NULL_HANDLE;
        std::uint32_t bestGraphicsFamily = 0;
        std::uint32_t bestPresentFamily = 0;
        std::uint32_t bestComputeFamily = UINT32_MAX;
        std::uint32_t bestCopyFamily = UINT32_MAX;
        bool graphicsSupportsCompute = false;
        std::int64_t bestScore = std::numeric_limits<std::int64_t>::min();
        for (const auto device : devices) {
            VkPhysicalDeviceProperties properties{};
            VkPhysicalDeviceIDProperties id{};
            id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 info{};
            info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            info.pNext = &id;
            vkGetPhysicalDeviceProperties2(device, &info);
            properties = info.properties;
            std::uint64_t luid{};
            if (id.deviceLUIDValid)
                std::memcpy(&luid, id.deviceLUID, sizeof(luid));
            if (!config.adapter.matches(properties.vendorID, properties.deviceID, luid))
                continue;
            std::uint32_t familyCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, nullptr);
            std::vector<VkQueueFamilyProperties> families(familyCount);
            vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, families.data());
            std::uint32_t graphicsFamily = UINT32_MAX;
            std::uint32_t presentFamily = surface_ == VK_NULL_HANDLE ? 0u : UINT32_MAX;
            std::uint32_t dedicatedComputeFamily = UINT32_MAX;
            std::uint32_t dedicatedCopyFamily = UINT32_MAX;
            for (std::uint32_t i = 0; i < familyCount; ++i) {
                // Prefer a graphics family which can also serve the compute
                // queue when the device has no dedicated compute family.
                if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
                    (graphicsFamily == UINT32_MAX ||
                     (!(families[graphicsFamily].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
                      (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT))))
                    graphicsFamily = i;
                if (dedicatedComputeFamily == UINT32_MAX &&
                    (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
                    !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                    dedicatedComputeFamily = i;
                if (dedicatedCopyFamily == UINT32_MAX &&
                    (families[i].queueFlags & VK_QUEUE_TRANSFER_BIT) &&
                    !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
                    !(families[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
                    dedicatedCopyFamily = i;
                if (surface_) {
                    VkBool32 supported = VK_FALSE;
                    vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface_, &supported);
                    if (presentFamily == UINT32_MAX && supported)
                        presentFamily = i;
                }
            }
            if (graphicsFamily == UINT32_MAX || presentFamily == UINT32_MAX)
                continue;
            VkPhysicalDeviceMemoryProperties memoryProperties{};
            vkGetPhysicalDeviceMemoryProperties(device, &memoryProperties);
            std::uint64_t localMemory = 0;
            for (std::uint32_t i = 0; i < memoryProperties.memoryHeapCount; ++i) {
                if (memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    localMemory += memoryProperties.memoryHeaps[i].size;
                }
            }
            std::int64_t score =
                static_cast<std::int64_t>(localMemory / (256ull * 1024ull * 1024ull));
            if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
                score += 100000;
            else if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                score += 10000;
            else if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU)
                score += 1000;
            if (graphicsFamily == presentFamily)
                score += 100;
            if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
                score -= 1000000;
            if (score > bestScore) {
                bestScore = score;
                bestDevice = device;
                auto &gpu = capabilities_.hardware.adapter;
                gpu = {properties.deviceName,
                       properties.vendorID,
                       properties.deviceID,
                       luid,
                       properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? localMemory
                                                                                     : 0,
                       0,
                       properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU};
#if defined(SHINKOU_PLATFORM_WINDOWS)
                if (luid)
                    for (const auto &dx : enumerate_windows_adapters())
                        if (dx.luid == luid)
                            gpu = dx;
#endif
                bestGraphicsFamily = graphicsFamily;
                graphicsSupportsCompute =
                    (families[graphicsFamily].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
                bestPresentFamily = presentFamily;
                bestComputeFamily = dedicatedComputeFamily;
                bestCopyFamily = dedicatedCopyFamily;
            }
        }
        if (bestDevice == VK_NULL_HANDLE) {
            lastError_="no matching Vulkan adapter with graphics and presentation support";
            return false;
        }
        physicalDevice_ = bestDevice;
        // D24S8 is optional on Vulkan, including some portability devices.
        VkFormatProperties depthProps{};
        vkGetPhysicalDeviceFormatProperties(physicalDevice_, depthStencilFormat_, &depthProps);
        constexpr auto depthFeatures =
            VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((depthProps.optimalTilingFeatures & depthFeatures) != depthFeatures)
            depthStencilFormat_ = VK_FORMAT_D32_SFLOAT_S8_UINT;
        graphicsFamily_ = bestGraphicsFamily;
        presentFamily_ = bestPresentFamily;
        computeFamily_ = bestComputeFamily;
        copyFamily_ = bestCopyFamily;
        vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memoryProperties_);
        const float priority = 1.0f;
        std::vector<VkDeviceQueueCreateInfo> queueInfos;
        const std::array<std::uint32_t, 4> requestedFamilies{graphicsFamily_, presentFamily_,
                                                             computeFamily_, copyFamily_};
        for (const auto queueFamily : requestedFamilies) {
            if (queueFamily == UINT32_MAX)
                continue;
            bool duplicate = false;
            for (const auto &existing : queueInfos)
                duplicate |= existing.queueFamilyIndex == queueFamily;
            if (duplicate)
                continue;
            VkDeviceQueueCreateInfo queueInfo{};
            queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            queueInfo.queueFamilyIndex = queueFamily;
            queueInfo.queueCount = 1;
            queueInfo.pQueuePriorities = &priority;
            queueInfos.push_back(queueInfo);
        }
        VkPhysicalDeviceProperties physicalProperties{};
        vkGetPhysicalDeviceProperties(physicalDevice_, &physicalProperties);
        VkDeviceCreateInfo deviceInfo{};
        deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        deviceInfo.queueCreateInfoCount = static_cast<std::uint32_t>(queueInfos.size());
        deviceInfo.pQueueCreateInfos = queueInfos.data();
        std::uint32_t extensionCount = 0;
        vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extensionCount, nullptr);
        std::vector<VkExtensionProperties> extensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extensionCount,
                                             extensions.data());
        const auto hasExtension = [&](const char *name) {
            return std::any_of(extensions.begin(), extensions.end(),
                               [name](const VkExtensionProperties &extension) {
                                   return std::strcmp(extension.extensionName, name) == 0;
                               });
        };
        auto &hw = capabilities_.hardware;
        const auto sampleMask = [&](VkFormat fmt, VkImageUsageFlags usage) {
            VkImageFormatProperties properties{};
            return vkGetPhysicalDeviceImageFormatProperties(
                       physicalDevice_, fmt, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                       usage | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &properties) == VK_SUCCESS
                       ? unsigned(properties.sampleCounts) & 15u
                       : 0u;
        };
        query_sample_masks(hw, [&](std::string_view format, bool depth) {
            return sampleMask(format_of(format), depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                                       : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                             VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        });
        dlssExtensions = dlssExtensions && hw.adapter.vendor() == GpuVendor::Nvidia;
        const bool descriptorExtension = hasExtension(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
        VkPhysicalDeviceFeatures2 supportedFeatures{};
        supportedFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        VkPhysicalDeviceDescriptorIndexingFeatures supportedIndexing{};
        supportedIndexing.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
        supportedFeatures.pNext = &supportedIndexing;
        vkGetPhysicalDeviceFeatures2(physicalDevice_, &supportedFeatures);
        VkPhysicalDeviceTimelineSemaphoreFeatures supportedTimeline{};
        supportedTimeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        supportedFeatures.pNext = &supportedTimeline;
        vkGetPhysicalDeviceFeatures2(physicalDevice_, &supportedFeatures);
        const auto apiVersion = physicalProperties.apiVersion;
        const bool descriptorCore =
            VK_VERSION_MAJOR(apiVersion) > 1 ||
            (VK_VERSION_MAJOR(apiVersion) == 1 && VK_VERSION_MINOR(apiVersion) >= 2);
        const bool timelineCore = descriptorCore;
        const bool timelineExtension = hasExtension(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        timelineSemaphoreSupported_ =
            (timelineCore || timelineExtension) && supportedTimeline.timelineSemaphore == VK_TRUE;
        descriptorIndexingEnabled_ = (descriptorExtension || descriptorCore) &&
                                     supportedIndexing.runtimeDescriptorArray &&
                                     supportedIndexing.descriptorBindingPartiallyBound &&
                                     supportedIndexing.descriptorBindingVariableDescriptorCount &&
                                     supportedIndexing.descriptorBindingSampledImageUpdateAfterBind;
        std::vector<const char *> deviceExtensions;
        if (hasExtension("VK_KHR_portability_subset"))
            deviceExtensions.push_back("VK_KHR_portability_subset");
        if (surface_)
            deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (descriptorIndexingEnabled_ && descriptorExtension)
            deviceExtensions.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
        if (timelineSemaphoreSupported_ && timelineExtension)
            deviceExtensions.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        VkPhysicalDeviceBufferDeviceAddressFeatures address{};
        address.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
        const bool queryExtensions = hasExtension(VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                                     hasExtension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                                     hasExtension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accel{};
        accel.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        VkPhysicalDeviceRayQueryFeaturesKHR ray{};
        ray.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
        if (hasExtension(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
            VkPhysicalDeviceRayTracingPipelineFeaturesKHR pipeline{};
            pipeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
            supportedFeatures.pNext = &pipeline;
            vkGetPhysicalDeviceFeatures2(physicalDevice_, &supportedFeatures);
            hw.rayPipeline = pipeline.rayTracingPipeline;
        }
        if (queryExtensions && graphicsSupportsCompute && apiVersion >= VK_API_VERSION_1_2) {
            ray.pNext = &accel;
            accel.pNext = &address;
            supportedFeatures.pNext = &ray;
            vkGetPhysicalDeviceFeatures2(physicalDevice_,&supportedFeatures);
            hw.accelerationStructure=accel.accelerationStructure;
            hw.inlineRayQuery=hw.accelerationStructure && address.bufferDeviceAddress && ray.rayQuery;
        }
        if (dlssExtensions && hasExtension(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) {
            supportedFeatures.pNext = &address;
            vkGetPhysicalDeviceFeatures2(physicalDevice_, &supportedFeatures);
        }
        dlssExtensions =
            dlssExtensions && address.bufferDeviceAddress &&
            dlss_.extensions(deviceExtensions, hasExtension, instance_, physicalDevice_);
        if (dlssExtensions &&
            std::none_of(deviceExtensions.begin(), deviceExtensions.end(), [](const char *name) {
                return std::strcmp(name, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) == 0;
            }))
            deviceExtensions.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
        const bool useRay = config.enableRayTracing && app.apiVersion >= VK_API_VERSION_1_2 &&
                            hw.inlineRayQuery && ray_shader_available();
        hw.rayShaderAvailable = ray_shader_available();
        if (useRay) {
            for (auto name :
                 {VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
                  VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME})
                if (std::none_of(deviceExtensions.begin(),deviceExtensions.end(),
                    [&](const char *existing){return std::strcmp(existing,name)==0;}))
                    deviceExtensions.push_back(name);
        }
        deviceInfo.enabledExtensionCount = static_cast<std::uint32_t>(deviceExtensions.size());
        deviceInfo.ppEnabledExtensionNames = deviceExtensions.data();
        VkPhysicalDeviceDescriptorIndexingFeatures enabledIndexing{};
        VkPhysicalDeviceTimelineSemaphoreFeatures enabledTimeline{};
        if (descriptorIndexingEnabled_) {
            enabledIndexing.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
            enabledIndexing.runtimeDescriptorArray = VK_TRUE;
            enabledIndexing.descriptorBindingPartiallyBound = VK_TRUE;
            enabledIndexing.descriptorBindingVariableDescriptorCount = VK_TRUE;
            enabledIndexing.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
            deviceInfo.pNext = &enabledIndexing;
        }
        if (timelineSemaphoreSupported_) {
            enabledTimeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
            enabledTimeline.timelineSemaphore = VK_TRUE;
            enabledTimeline.pNext =
                descriptorIndexingEnabled_ ? static_cast<void *>(&enabledIndexing) : nullptr;
            deviceInfo.pNext = &enabledTimeline;
        }
        if (dlssExtensions || useRay) {
            address.bufferDeviceAddressCaptureReplay = VK_FALSE;
            address.bufferDeviceAddressMultiDevice = VK_FALSE;
            address.pNext = const_cast<void *>(deviceInfo.pNext);
            deviceInfo.pNext = &address;
        }
        if (useRay) {
            accel.accelerationStructureCaptureReplay = VK_FALSE;
            accel.accelerationStructureIndirectBuild = VK_FALSE;
            accel.accelerationStructureHostCommands = VK_FALSE;
            accel.descriptorBindingAccelerationStructureUpdateAfterBind = VK_FALSE;
            deviceInfo.pNext = &ray;
        }
        fixedFunctionFeatures_.samplerAnisotropy = supportedFeatures.features.samplerAnisotropy;
        fixedFunctionFeatures_.textureCompressionBC = supportedFeatures.features.textureCompressionBC;
        if (fixedFunctionFeatures_.samplerAnisotropy)
            maxAnisotropy_ = physicalProperties.limits.maxSamplerAnisotropy;
        hw.maxAnisotropy = fixedFunctionFeatures_.samplerAnisotropy ? unsigned(maxAnisotropy_) : 1;
        fixedFunctionFeatures_.independentBlend = supportedFeatures.features.independentBlend;
        fixedFunctionFeatures_.dualSrcBlend = supportedFeatures.features.dualSrcBlend;
        fixedFunctionFeatures_.depthClamp = supportedFeatures.features.depthClamp;
        fixedFunctionFeatures_.depthBiasClamp = supportedFeatures.features.depthBiasClamp;
        fixedFunctionFeatures_.fillModeNonSolid = supportedFeatures.features.fillModeNonSolid;
        fixedFunctionFeatures_.multiDrawIndirect = supportedFeatures.features.multiDrawIndirect;
        fixedFunctionFeatures_.drawIndirectFirstInstance =
            supportedFeatures.features.drawIndirectFirstInstance;
        maxIndirectDrawCount_ = fixedFunctionFeatures_.multiDrawIndirect
                                    ? std::max(1u, physicalProperties.limits.maxDrawIndirectCount)
                                    : 1u;
        deviceInfo.pEnabledFeatures = &fixedFunctionFeatures_;
        if (vkCreateDevice(physicalDevice_, &deviceInfo, nullptr, &device_) != VK_SUCCESS)
            return false;
        setDebugUtilsObjectName_ = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
            vkGetDeviceProcAddr(device_, "vkSetDebugUtilsObjectNameEXT"));
        cmdBeginDebugUtilsLabel_ = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
            vkGetDeviceProcAddr(device_, "vkCmdBeginDebugUtilsLabelEXT"));
        cmdEndDebugUtilsLabel_ = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
            vkGetDeviceProcAddr(device_, "vkCmdEndDebugUtilsLabelEXT"));
        vkGetDeviceQueue(device_, graphicsFamily_, 0, &graphicsQueue_);
        if (useRay && vkGetDeviceProcAddr(device_, "vkCmdBuildAccelerationStructuresKHR")) {
            try {
                rayQueries_ = std::make_unique<VulkanQueries>();
                rayQueries_->initialize(device_,physicalDevice_,graphicsFamily_);
                hw.rayApi=RayTracingApi::VulkanRayQuery;
                capabilities_.supportsRayTracing=true;
            } catch (const std::exception &e) {
                hw.rayDiagnostic=e.what();
                std::fprintf(stderr,"Vulkan ray queries unavailable: %s\n",e.what());
                rayQueries_.reset();
            }
        }
        vkGetDeviceQueue(device_, presentFamily_, 0, &presentQueue_);
        if (computeFamily_ != UINT32_MAX)
            vkGetDeviceQueue(device_, computeFamily_, 0, &computeQueue_);
        if (copyFamily_ != UINT32_MAX)
            vkGetDeviceQueue(device_, copyFamily_, 0, &copyQueue_);
        timestampPeriod_ = physicalProperties.limits.timestampPeriod;
        uniformAlignment_ = physicalProperties.limits.minUniformBufferOffsetAlignment;
        uniformLimit_ = physicalProperties.limits.maxUniformBufferRange;
        if (!physicalProperties.limits.timestampComputeAndGraphics)
            timestampPeriod_ = 0.0f;
        if (create_descriptor_pool(1) == VK_NULL_HANDLE)
            return false;
        VkPipelineCacheCreateInfo pipelineCacheInfo{};
        pipelineCacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        auto pipelineCacheData = load_pipeline_cache();
        pipelineCacheInfo.initialDataSize = pipelineCacheData.size();
        pipelineCacheInfo.pInitialData =
            pipelineCacheData.empty() ? nullptr : pipelineCacheData.data();
        auto pipelineCacheResult =
            vkCreatePipelineCache(device_, &pipelineCacheInfo, nullptr, &pipelineCache_);
        if (pipelineCacheResult != VK_SUCCESS && !pipelineCacheData.empty()) {
            pipelineCacheData.clear();
            pipelineCacheInfo.initialDataSize = 0;
            pipelineCacheInfo.pInitialData = nullptr;
            pipelineCacheResult =
                vkCreatePipelineCache(device_, &pipelineCacheInfo, nullptr, &pipelineCache_);
        }
        if (pipelineCacheResult != VK_SUCCESS)
            return false;
        if (timelineSemaphoreSupported_) {
            VkSemaphoreTypeCreateInfo timelineInfo{};
            timelineInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            timelineInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            timelineInfo.initialValue = 0;
            VkSemaphoreCreateInfo semaphoreInfo{};
            semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            semaphoreInfo.pNext = &timelineInfo;
            if (vkCreateSemaphore(device_, &semaphoreInfo, nullptr, &queueTimeline_) !=
                VK_SUCCESS) {
                timelineSemaphoreSupported_ = false;
            }
        }
        if (descriptorIndexingEnabled_ && !create_bindless_layout()) {
            descriptorIndexingEnabled_ = false;
        }
        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.magFilter = VK_FILTER_LINEAR;
        samplerInfo.minFilter = VK_FILTER_LINEAR;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.maxAnisotropy = 1.0f;
        if (vkCreateSampler(device_, &samplerInfo, nullptr, &defaultSampler_) != VK_SUCCESS)
            return false;

        if (surface_ && !create_swapchain(config.width, config.height))
            return false;
        if (!create_frame_slots())
            return false;
        capabilities_.api = BackendApi::Vulkan;
        capabilities_.deviceReady = true;
        capabilities_.supportsDlss = dlssExtensions && dlss_.initialize(ngx::Api::Vulkan, device_,
                                                                        instance_, physicalDevice_);
        capabilities_.deviceState = RenderDeviceState::Ready;
        capabilities_.supportsImGui = false;
#if defined(SHINKOU_WITH_IMGUI)
        capabilities_.supportsImGui = true;
#endif
        capabilities_.supportsEditorViewportScissor = true;
        capabilities_.supportsEditorOffscreenTarget = true;
        capabilities_.supportsEditorModelRendering = true;
        capabilities_.supportsTextureReadback = true;
        capabilities_.supportsCompute = graphicsSupportsCompute || computeQueue_ != VK_NULL_HANDLE;
        const auto &limits = physicalProperties.limits;
        capabilities_.supportsUniformBufferRanges =
            uniformAlignment_ && 256 % uniformAlignment_ == 0 && uniformLimit_ >= 65536 &&
            limits.maxDescriptorSetUniformBuffersDynamic > 0;
        // The skinning kernel uses two read-only storage buffers and one
        // writable stream, with 64 threads in each one-dimensional group.
        capabilities_.supportsComputeSkinning =
            capabilities_.supportsCompute && limits.maxPerStageDescriptorStorageBuffers >= 3 &&
            limits.maxDescriptorSetStorageBuffers >= 3 && limits.maxComputeWorkGroupSize[0] >= 64 &&
            limits.maxComputeWorkGroupInvocations >= 64 &&
            limits.maxComputeWorkGroupCount[0] >= 65535 &&
            limits.maxStorageBufferRange >= 128u * 1024u * 1024u;
        capabilities_.supportsBindless = descriptorIndexingEnabled_;
        capabilities_.supportsMultiDrawIndirect = maxIndirectDrawCount_ > 1;
        capabilities_.supportsIndirectFirstInstance =
            fixedFunctionFeatures_.drawIndirectFirstInstance == VK_TRUE;
        capabilities_.supportsDedicatedComputeQueue = computeFamily_ != UINT32_MAX;
        capabilities_.supportsDedicatedCopyQueue = copyFamily_ != UINT32_MAX;
        capabilities_.supportsValidation = validationEnabled_;
        capabilities_.supportsGpuMemoryAllocator = true;
        capabilities_.supportsGpuMemoryAliasing = true;
        return true;
    }
    bool resize(std::uint32_t width, std::uint32_t height) override {
        if (width == 0 || height == 0) {
            lastError_ = "Vulkan swapchain dimensions must be non-zero";
            return false;
        }
        if (!device_ || !surface_)
            return true;
        if (frameActive_ || !submit_upload(true))
            return false;
        const auto idleResult = vkDeviceWaitIdle(device_);
        if (idleResult != VK_SUCCESS) {
            lastError_ = "Vulkan device lost while resizing swapchain";
            capabilities_.deviceState = RenderDeviceState::Lost;
            return false;
        }
        destroy_frame_slots();
        clear_dynamic_render_passes();
        for (auto &[id, resource] : resources_) {
            for (const auto &variant : resource.graphicsVariants)
                vkDestroyPipeline(device_, variant.pipeline, nullptr);
            resource.graphicsVariants.clear();
            resource.graphicsPipeline = VK_NULL_HANDLE;
            if (resource.computePipeline) {
                vkDestroyPipeline(device_, resource.computePipeline, nullptr);
                resource.computePipeline = VK_NULL_HANDLE;
            }
            if (resource.pipelineLayout != VK_NULL_HANDLE) {
                vkDestroyPipelineLayout(device_, resource.pipelineLayout, nullptr);
                resource.pipelineLayout = VK_NULL_HANDLE;
            }
            if (resource.descriptorLayout != VK_NULL_HANDLE) {
                vkDestroyDescriptorSetLayout(device_, resource.descriptorLayout, nullptr);
                resource.descriptorLayout = VK_NULL_HANDLE;
            }
            for (const auto layout : resource.descriptorLayouts) {
                if (layout != VK_NULL_HANDLE && layout != bindlessLayout_)
                    vkDestroyDescriptorSetLayout(device_, layout, nullptr);
            }
            resource.descriptorLayouts.clear();
            release_descriptor_sets(resource, false);
        }
        renderPassCompatibility_.clear();
        for (auto framebuffer : framebuffers_)
            vkDestroyFramebuffer(device_, framebuffer, nullptr);
        framebuffers_.clear();
        if (renderPass_ != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device_, renderPass_, nullptr);
            renderPass_ = VK_NULL_HANDLE;
        }
        if (overlayLoadRenderPass_ != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device_, overlayLoadRenderPass_, nullptr);
            overlayLoadRenderPass_ = VK_NULL_HANDLE;
        }
        if (depthOnlyRenderPass_ != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device_, depthOnlyRenderPass_, nullptr);
            depthOnlyRenderPass_ = VK_NULL_HANDLE;
        }
        if (depthOnlyLoadRenderPass_ != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device_, depthOnlyLoadRenderPass_, nullptr);
            depthOnlyLoadRenderPass_ = VK_NULL_HANDLE;
        }
        if (depthView_ != VK_NULL_HANDLE) {
            vkDestroyImageView(device_, depthView_, nullptr);
            depthView_ = VK_NULL_HANDLE;
        }
        if (depthImage_ != VK_NULL_HANDLE) {
            vkDestroyImage(device_, depthImage_, nullptr);
            depthImage_ = VK_NULL_HANDLE;
        }
        if (depthMemory_ != VK_NULL_HANDLE) {
            vkFreeMemory(device_, depthMemory_, nullptr);
            depthMemory_ = VK_NULL_HANDLE;
        }
        for (auto view : swapchainViews_)
            vkDestroyImageView(device_, view, nullptr);
        swapchainViews_.clear();
        for (auto semaphore : presentSemaphores_)
            if (semaphore)
                vkDestroySemaphore(device_, semaphore, nullptr);
        presentSemaphores_.clear();
        if (swapchain_ != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(device_, swapchain_, nullptr);
            swapchain_ = VK_NULL_HANDLE;
        }
        frameActive_ = false;
        imageAcquired_ = false;
        const bool recreated = create_swapchain(width, height) && create_frame_slots();
        if (!recreated) {
            lastError_ = "Vulkan swapchain recreation failed";
            capabilities_.deviceState = RenderDeviceState::NeedsResize;
        } else {
            capabilities_.deviceState = RenderDeviceState::Ready;
        }
        return recreated;
    }
    bool create_swapchain(std::uint32_t width, std::uint32_t height) {
        VkSurfaceCapabilitiesKHR capabilities{};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice_, surface_, &capabilities) !=
            VK_SUCCESS)
            return false;
        std::uint32_t formatCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &formatCount, nullptr);
        if (formatCount == 0)
            return false;
        std::vector<VkSurfaceFormatKHR> formats(formatCount);
        vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &formatCount,
                                             formats.data());
        const auto findFormat = [&](VkFormat target, VkColorSpaceKHR space) {
            return std::find_if(formats.begin(), formats.end(), [&](const auto &item) {
                       return (item.format == target || item.format == VK_FORMAT_UNDEFINED) &&
                              item.colorSpace == space;
                   }) != formats.end();
        };
        VkSurfaceFormatKHR format{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
        if (requestHDR_ &&
            findFormat(VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT))
            format = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT};
        else if (requestHDR_ &&
                 findFormat(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT))
            format = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT};
        else if (!findFormat(format.format, format.colorSpace)) {
            format.format = VK_FORMAT_R8G8B8A8_UNORM;
            if (!findFormat(format.format, format.colorSpace)) {
                lastError_ = "Vulkan surface has no compatible display format";
                return false;
            }
        }
        VkExtent2D extent = capabilities.currentExtent;
        if (extent.width == UINT32_MAX) {
            extent.width = std::clamp(width, capabilities.minImageExtent.width,
                                      capabilities.maxImageExtent.width);
            extent.height = std::clamp(height, capabilities.minImageExtent.height,
                                       capabilities.maxImageExtent.height);
        }
        swapchainFormat_ = format.format;
        swapchainExtent_ = extent;
        VkSwapchainCreateInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        info.surface = surface_;
        info.minImageCount = std::max(capabilities_.framesInFlight, capabilities.minImageCount);
        if (capabilities.maxImageCount > 0)
            info.minImageCount = std::min(info.minImageCount, capabilities.maxImageCount);
        info.imageFormat = format.format;
        info.imageColorSpace = format.colorSpace;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        swapchainReadbackSupported_ =
            (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
        if (swapchainReadbackSupported_)
            info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        const std::uint32_t families[] = {graphicsFamily_, presentFamily_};
        if (graphicsFamily_ != presentFamily_) {
            info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
            info.queueFamilyIndexCount = 2;
            info.pQueueFamilyIndices = families;
        } else {
            info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        info.preTransform = capabilities.currentTransform;
        for (const auto alpha :
             {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
              VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
              VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR}) {
            if (capabilities.supportedCompositeAlpha & alpha) {
                info.compositeAlpha = alpha;
                break;
            }
        }
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        if (!vsync_) {
            std::uint32_t presentModeCount = 0;
            vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &presentModeCount,
                                                      nullptr);
            std::vector<VkPresentModeKHR> presentModes(presentModeCount);
            vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &presentModeCount,
                                                      presentModes.data());
            if (std::find(presentModes.begin(), presentModes.end(), VK_PRESENT_MODE_MAILBOX_KHR) !=
                presentModes.end()) {
                info.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            } else if (std::find(presentModes.begin(), presentModes.end(),
                                 VK_PRESENT_MODE_IMMEDIATE_KHR) != presentModes.end()) {
                info.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            }
        }
        info.clipped = VK_TRUE;
        if (vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain_) != VK_SUCCESS) {
            if (format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                return false;
            requestHDR_ = false;
            return create_swapchain(width, height);
        }
        capabilities_.displayEncoding =
            format.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT ? DisplayEncoding::ScRGB
            : format.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT       ? DisplayEncoding::HDR10
                                                                         : DisplayEncoding::SDR;
        capabilities_.rgbaPresentation = format.format == VK_FORMAT_R8G8B8A8_UNORM;
        std::uint32_t imageCount = 0;
        vkGetSwapchainImagesKHR(device_, swapchain_, &imageCount, nullptr);
        swapchainImages_.resize(imageCount);
        vkGetSwapchainImagesKHR(device_, swapchain_, &imageCount, swapchainImages_.data());
        swapchainViews_.resize(imageCount);
        presentSemaphores_.resize(imageCount, VK_NULL_HANDLE);
        for (std::uint32_t i = 0; i < imageCount; ++i) {
            VkSemaphoreCreateInfo semaphore{};
            semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            if (vkCreateSemaphore(device_, &semaphore, nullptr, &presentSemaphores_[i]) !=
                VK_SUCCESS)
                return false;
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = swapchainImages_[i];
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = format.format;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.layerCount = 1;
            if (vkCreateImageView(device_, &viewInfo, nullptr, &swapchainViews_[i]) != VK_SUCCESS)
                return false;
        }
        VkImageCreateInfo depthInfo{};
        depthInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthInfo.imageType = VK_IMAGE_TYPE_2D;
        depthInfo.format = depthStencilFormat_;
        depthInfo.extent = {extent.width, extent.height, 1};
        depthInfo.mipLevels = 1;
        depthInfo.arrayLayers = 1;
        depthInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if (vkCreateImage(device_, &depthInfo, nullptr, &depthImage_) != VK_SUCCESS)
            return false;
        VkMemoryRequirements depthRequirements{};
        vkGetImageMemoryRequirements(device_, depthImage_, &depthRequirements);
        const auto depthMemoryType =
            find_memory_type(depthRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (depthMemoryType == UINT32_MAX)
            return false;
        VkMemoryAllocateInfo depthAllocation{};
        depthAllocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAllocation.allocationSize = depthRequirements.size;
        depthAllocation.memoryTypeIndex = depthMemoryType;
        if (vkAllocateMemory(device_, &depthAllocation, nullptr, &depthMemory_) != VK_SUCCESS)
            return false;
        vkBindImageMemory(device_, depthImage_, depthMemory_, 0);
        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = depthImage_;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = depthInfo.format;
        depthViewInfo.subresourceRange.aspectMask =
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.layerCount = 1;
        if (vkCreateImageView(device_, &depthViewInfo, nullptr, &depthView_) != VK_SUCCESS)
            return false;
        VkAttachmentDescription colorAttachment{};
        colorAttachment.format = swapchainFormat_;
        colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
        colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colorAttachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAttachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentDescription depthAttachment{};
        depthAttachment.format = depthInfo.format;
        depthAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depthAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depthAttachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference depthReference{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorReference;
        subpass.pDepthStencilAttachment = &depthReference;
        VkSubpassDependency dependency{};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstAccessMask =
            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dependency.srcStageMask |=
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.dstStageMask |=
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.srcAccessMask =
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependency.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        const VkAttachmentDescription attachments[] = {colorAttachment, depthAttachment};
        VkRenderPassCreateInfo renderPassInfo{};
        renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        renderPassInfo.attachmentCount = 2;
        renderPassInfo.pAttachments = attachments;
        renderPassInfo.subpassCount = 1;
        renderPassInfo.pSubpasses = &subpass;
        renderPassInfo.dependencyCount = 1;
        renderPassInfo.pDependencies = &dependency;
        if (vkCreateRenderPass(device_, &renderPassInfo, nullptr, &renderPass_) != VK_SUCCESS)
            return false;
        VkAttachmentDescription loadAttachments[] = {colorAttachment, depthAttachment};
        loadAttachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        loadAttachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        loadAttachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        loadAttachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkRenderPassCreateInfo overlayInfo = renderPassInfo;
        overlayInfo.pAttachments = loadAttachments;
        if (vkCreateRenderPass(device_, &overlayInfo, nullptr, &overlayLoadRenderPass_) !=
            VK_SUCCESS)
            return false;
        renderPassCompatibility_[renderPass_] = {VK_SAMPLE_COUNT_1_BIT, 1,
                                                 static_cast<std::uint32_t>(swapchainFormat_),
                                                 static_cast<std::uint32_t>(depthInfo.format)};
        renderPassCompatibility_[overlayLoadRenderPass_] = renderPassCompatibility_[renderPass_];
        VkAttachmentDescription depthOnlyAttachment = depthAttachment;
        VkAttachmentReference depthOnlyReference{0,
                                                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription depthOnlySubpass{};
        depthOnlySubpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        depthOnlySubpass.pDepthStencilAttachment = &depthOnlyReference;
        VkRenderPassCreateInfo depthOnlyInfo{};
        depthOnlyInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        depthOnlyInfo.attachmentCount = 1;
        depthOnlyInfo.pAttachments = &depthOnlyAttachment;
        depthOnlyInfo.subpassCount = 1;
        depthOnlyInfo.pSubpasses = &depthOnlySubpass;
        depthOnlyInfo.dependencyCount = 1;
        depthOnlyInfo.pDependencies = &dependency;
        if (vkCreateRenderPass(device_, &depthOnlyInfo, nullptr, &depthOnlyRenderPass_) !=
            VK_SUCCESS)
            return false;
        VkAttachmentDescription depthLoadAttachment = depthOnlyAttachment;
        depthLoadAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depthLoadAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depthLoadAttachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        VkRenderPassCreateInfo depthLoadInfo = depthOnlyInfo;
        depthLoadInfo.pAttachments = &depthLoadAttachment;
        if (vkCreateRenderPass(device_, &depthLoadInfo, nullptr, &depthOnlyLoadRenderPass_) !=
            VK_SUCCESS)
            return false;
        renderPassCompatibility_[depthOnlyRenderPass_] = {
            VK_SAMPLE_COUNT_1_BIT, 0, static_cast<std::uint32_t>(depthInfo.format)};
        renderPassCompatibility_[depthOnlyLoadRenderPass_] =
            renderPassCompatibility_[depthOnlyRenderPass_];
        framebuffers_.resize(imageCount);
        swapchainInitialized_.assign(imageCount, false);
        for (std::uint32_t i = 0; i < imageCount; ++i) {
            VkFramebufferCreateInfo framebufferInfo{};
            framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            framebufferInfo.renderPass = renderPass_;
            const VkImageView framebufferAttachments[] = {swapchainViews_[i], depthView_};
            framebufferInfo.attachmentCount = 2;
            framebufferInfo.pAttachments = framebufferAttachments;
            framebufferInfo.width = swapchainExtent_.width;
            framebufferInfo.height = swapchainExtent_.height;
            framebufferInfo.layers = 1;
            if (vkCreateFramebuffer(device_, &framebufferInfo, nullptr, &framebuffers_[i]) !=
                VK_SUCCESS)
                return false;
        }
        return true;
    }
    std::uint32_t find_memory_type(std::uint32_t typeBits, VkMemoryPropertyFlags properties) const {
        for (std::uint32_t i = 0; i < memoryProperties_.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) &&
                (memoryProperties_.memoryTypes[i].propertyFlags & properties) == properties)
                return i;
        }
        return UINT32_MAX;
    }
    VkDeviceMemory ensure_gpu_memory_block(const GpuAllocation &allocation) {
        if (!allocation)
            return VK_NULL_HANDLE;
        const auto existing = gpuMemoryBlocks_.find(allocation.blockId);
        if (existing != gpuMemoryBlocks_.end())
            return existing->second;
        const auto capacity = gpuMemoryAllocator_.block_capacity(allocation.blockId);
        if (capacity == 0 || allocation.memoryType >= memoryProperties_.memoryTypeCount)
            return VK_NULL_HANDLE;
        VkMemoryAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        info.allocationSize = capacity;
        info.memoryTypeIndex = allocation.memoryType;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        const auto result = vkAllocateMemory(device_, &info, nullptr, &memory);
        if (result != VK_SUCCESS || memory == VK_NULL_HANDLE) {
            lastError_ = "Vulkan pooled device memory allocation failed result=" +
                         std::to_string(static_cast<int>(result));
            if (memory != VK_NULL_HANDLE)
                vkFreeMemory(device_, memory, nullptr);
            return VK_NULL_HANDLE;
        }
        gpuMemoryBlocks_.emplace(allocation.blockId, memory);
        return memory;
    }
    bool allocate_resource_memory(const VkMemoryRequirements &requirements,
                                  VkMemoryPropertyFlags properties, VkDeviceMemory &memory,
                                  GpuAllocation &allocation, bool &pooled) {
        const auto memoryType = find_memory_type(requirements.memoryTypeBits, properties);
        if (memoryType == UINT32_MAX) {
            lastError_ = "Vulkan resource has no compatible memory type";
            return false;
        }
        allocation = gpuMemoryAllocator_.allocate(static_cast<std::size_t>(requirements.size),
                                                  static_cast<std::size_t>(requirements.alignment),
                                                  memoryType, GpuMemoryLifetime::Persistent);
        if (allocation) {
            memory = ensure_gpu_memory_block(allocation);
            if (memory != VK_NULL_HANDLE) {
                pooled = true;
                return true;
            }
            gpuMemoryAllocator_.release(allocation);
            allocation = {};
        }
        // Keep the dedicated path as a portable fallback for small heaps,
        // unusual device limits, and drivers that reject the pooled block.
        lastError_.clear();
        VkMemoryAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        info.allocationSize = requirements.size;
        info.memoryTypeIndex = memoryType;
        const auto result = vkAllocateMemory(device_, &info, nullptr, &memory);
        if (result != VK_SUCCESS || memory == VK_NULL_HANDLE) {
            lastError_ = "Vulkan device memory allocation failed result=" +
                         std::to_string(static_cast<int>(result));
            if (memory != VK_NULL_HANDLE)
                vkFreeMemory(device_, memory, nullptr);
            return false;
        }
        pooled = false;
        return true;
    }
    bool allocate_mapped_uniform(const VkMemoryRequirements &requirements, ResourceRecord &record) {
        const auto type = find_memory_type(requirements.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX)
            return false;
        const auto allocation = uniformAllocator_.allocate(
            static_cast<std::size_t>(requirements.size),
            static_cast<std::size_t>(requirements.alignment), type, GpuMemoryLifetime::Frame);
        if (!allocation)
            return false;
        auto it = uniformBlocks_.find(allocation.blockId);
        if (it == uniformBlocks_.end()) {
            VkMemoryAllocateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            info.allocationSize = uniformAllocator_.block_capacity(allocation.blockId);
            info.memoryTypeIndex = type;
            VkDeviceMemory memory{};
            void *mapped{};
            if (vkAllocateMemory(device_, &info, nullptr, &memory) != VK_SUCCESS ||
                vkMapMemory(device_, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
                if (memory)
                    vkFreeMemory(device_, memory, nullptr);
                uniformAllocator_.release(allocation);
                return false;
            }
            it = uniformBlocks_.emplace(allocation.blockId,
                                        UniformBlock{memory, static_cast<std::uint8_t *>(mapped)})
                     .first;
        }
        record.gpuAllocation = allocation;
        record.pooledMemory = true;
        record.memory = it->second.memory;
        record.mappedUniform = it->second.mapped + allocation.offset;
        return true;
    }
    void release_gpu_allocation(ResourceRecord &resource) {
        if (resource.pooledMemory && resource.gpuAllocation) {
            if (resource.mappedUniform)
                uniformAllocator_.release(resource.gpuAllocation);
            else
                gpuMemoryAllocator_.release(resource.gpuAllocation);
        }
        resource.mappedUniform = nullptr;
        resource.gpuAllocation = {};
        resource.pooledMemory = false;
    }
    VkFormat format_of(std::string_view format) const {
        if (format == "bgra8")
            return VK_FORMAT_B8G8R8A8_UNORM;
        if (format == "rgba16f")
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        if (format == "rgb10a2")
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        if (format == "rg16f")
            return VK_FORMAT_R16G16_SFLOAT;
        if (format == "r32f")
            return VK_FORMAT_R32_SFLOAT;
        if (format == "d24s8")
            return depthStencilFormat_;
        if (format == "d32f")
            return VK_FORMAT_D32_SFLOAT;
        if (format == "bc2")
            return VK_FORMAT_BC2_UNORM_BLOCK;
        if (format == "bc4")
            return VK_FORMAT_BC4_UNORM_BLOCK;
        if (format == "bc4_snorm")
            return VK_FORMAT_BC4_SNORM_BLOCK;
        if (format == "bc5_snorm")
            return VK_FORMAT_BC5_SNORM_BLOCK;
        if (format == "bc6h_sfloat")
            return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        if (format == "bc1_srgb")
            return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        if (format == "bc2_srgb")
            return VK_FORMAT_BC2_SRGB_BLOCK;
        if (format == "bc3_srgb")
            return VK_FORMAT_BC3_SRGB_BLOCK;
        if (format == "bc7_srgb")
            return VK_FORMAT_BC7_SRGB_BLOCK;
        if (format == "bc1")
            return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        if (format == "bc3")
            return VK_FORMAT_BC3_UNORM_BLOCK;
        if (format == "bc5")
            return VK_FORMAT_BC5_UNORM_BLOCK;
        if (format == "bc6h")
            return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        if (format == "bc7")
            return VK_FORMAT_BC7_UNORM_BLOCK;
        return VK_FORMAT_R8G8B8A8_UNORM;
    }
    VkRenderPass get_or_create_color_render_pass(const std::vector<VkFormat> &colorFormats,
                                                 VkFormat depthFormat,
                                                 VkSampleCountFlagBits samples,
                                                 bool clearAttachments) {
        std::uint64_t key = clearAttachments ? 1ull : 0ull;
        key = key * 257ull + static_cast<std::uint64_t>(samples);
        for (const auto format : colorFormats)
            key = key * 257ull + static_cast<std::uint64_t>(format);
        key = key * 257ull + static_cast<std::uint64_t>(depthFormat);
        const auto existing = dynamicRenderPasses_.find(key);
        if (existing != dynamicRenderPasses_.end())
            return existing->second;
        std::vector<VkAttachmentDescription> attachments;
        std::vector<VkAttachmentReference> colorReferences;
        const bool depth = depthFormat != VK_FORMAT_UNDEFINED;
        attachments.reserve(colorFormats.size() + (depth ? 1 : 0));
        colorReferences.reserve(colorFormats.size());
        for (std::size_t index = 0; index < colorFormats.size(); ++index) {
            VkAttachmentDescription attachment{};
            attachment.format = colorFormats[index];
            attachment.samples = samples;
            attachment.loadOp =
                clearAttachments ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachments.push_back(attachment);
            colorReferences.push_back(
                {static_cast<std::uint32_t>(index), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
        }
        VkAttachmentReference depthReference{};
        if (depth) {
            VkAttachmentDescription attachment{};
            attachment.format = depthFormat;
            attachment.samples = samples;
            attachment.loadOp =
                clearAttachments ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp =
                clearAttachments ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachments.push_back(attachment);
            depthReference = {static_cast<std::uint32_t>(colorFormats.size()),
                              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        }
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = static_cast<std::uint32_t>(colorReferences.size());
        subpass.pColorAttachments = colorReferences.data();
        subpass.pDepthStencilAttachment = depth ? &depthReference : nullptr;
        VkSubpassDependency dependency{};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = dependency.dstStageMask =
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.srcAccessMask =
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = static_cast<std::uint32_t>(attachments.size());
        info.pAttachments = attachments.data();
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 1;
        info.pDependencies = &dependency;
        VkRenderPass renderPass = VK_NULL_HANDLE;
        if (vkCreateRenderPass(device_, &info, nullptr, &renderPass) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        dynamicRenderPasses_.emplace(key, renderPass);
        std::vector<std::uint32_t> compatibility{static_cast<std::uint32_t>(samples),
                                                 static_cast<std::uint32_t>(colorFormats.size())};
        for (const auto format : colorFormats)
            compatibility.push_back(static_cast<std::uint32_t>(format));
        compatibility.push_back(static_cast<std::uint32_t>(depthFormat));
        renderPassCompatibility_[renderPass] = std::move(compatibility);
        return renderPass;
    }
    NativeTextureCache<ResourceRecord> transientTextures_;
    bool create_transient_resource(ResourceHandle handle,
                                   const ResourceDesc &description) override {
        if (!prepare_frame_slot())
            return false;
        if (auto reused = transientTextures_.take(handle, description)) {
            destroy_resource(handle);
            resources_.emplace(handle.id, std::move(*reused));
            ++stats_.transientTextureReuses;
            return true;
        }
        // begin_frame flushes persistent and graph uploads together, including
        // graphs executed directly without a Renderer submission.
        const auto *buffer = std::get_if<BufferDesc>(&description);
        const bool reusableUniform = handle && handle.kind == ResourceKind::Buffer && buffer &&
                                     buffer->uniformBuffer && !buffer->vertexBuffer &&
                                     !buffer->indexBuffer && !buffer->indirectBuffer &&
                                     !buffer->structuredBuffer && !buffer->storageBuffer &&
                                     buffer->size && buffer->size <= 65536 &&
                                     buffer->initialData.size() == buffer->size;
        if (reusableUniform) {
            auto &slot = frame();
            const auto found = slot.spareUniforms.find(buffer->size);
            if (found != slot.spareUniforms.end() && !found->second.empty()) {
                destroy_resource(handle);
                resources_.emplace(handle.id, std::move(found->second.back()));
                found->second.pop_back();
                --slot.uniformCount;
                slot.uniformBytes -= buffer->size;
                if (upload_buffer(handle, 0, buffer->initialData, true))
                    return true;
                retire_resource(handle);
                return false;
            }
        }
        // Only complete initial uploads to private, read-only streams can
        // use a larger allocation. The frame slot has passed its fence.
        std::size_t capacity = 0;
        if (handle && handle.kind == ResourceKind::Buffer && buffer && buffer->structuredBuffer &&
            !buffer->storageBuffer && !buffer->uniformBuffer && !buffer->vertexBuffer &&
            !buffer->indexBuffer && !buffer->indirectBuffer && buffer->size &&
            buffer->size <= StreamPool::maxStreamBytes && buffer->size == buffer->initialData.size() &&
            buffer->stride && buffer->size % buffer->stride == 0) {
            const std::size_t alignment = buffer->size < 4096 ? 256 : buffer->size < 65536 ? 4096 : 65536;
            capacity = (buffer->size + alignment - 1) & ~(alignment - 1);
            auto node = frame().spareStreams.take(capacity);
            if (!node.empty()) {
                destroy_resource(handle);
                node.key() = handle.id;
                node.mapped().size = buffer->size;
                resources_.insert(std::move(node));
                if (upload_buffer(handle, 0, buffer->initialData, true)) return true;
                retire_resource(handle);
                return false;
            }
        }
        if (!create_native_resource(handle, description, reusableUniform, capacity))
            return false;
        if (handle.kind == ResourceKind::Material)
            resources_.at(handle.id).transientMaterial = true;
        if (std::holds_alternative<TextureDesc>(description))
            transientTextures_.track(handle, description, resources_.at(handle.id).size);
        return true;
    }
    void retire_transient_resource(ResourceHandle handle, bool reusable) override {
        const auto found = resources_.find(handle.id);
        auto &slot = frame();
        if (reusable && found != resources_.end() && found->second.streamCapacity &&
            !found->second.alias &&
            slot.spareStreams.park(resources_, found, found->second.streamCapacity, 32u << 20)) {
            return;
        }
        if (reusable && found != resources_.end() && found->second.transientUniform &&
            slot.uniformCount < 256 && slot.uniformBytes + found->second.size <= 4u * 1024u * 1024u) {
            ++slot.uniformCount;
            slot.uniformBytes += found->second.size;
            slot.spareUniforms[found->second.size].push_back(std::move(found->second));
            resources_.erase(found);
            return;
        }
        if (reusable && found != resources_.end() && !found->second.alias &&
            transientTextures_.recycle(handle, found->second, [this](auto &old) {
                frame().resources.push_back(std::move(old));
            })) {
            resources_.erase(found);
            return;
        }
        transientTextures_.forget(handle);
        retire_resource(handle);
    }
    bool create_resource(ResourceHandle handle, const ResourceDesc &description) override {
        return create_native_resource(handle, description, false);
    }
    bool create_native_resource(ResourceHandle handle, const ResourceDesc &description,
                                bool transientUniform, std::size_t streamCapacity = 0) {
        if (!handle || !resource_description_matches_kind(handle.kind, description)) {
            lastError_ = "Vulkan resource handle and description kind do not match";
            return false;
        }
        if (const auto *pipeline = std::get_if<PipelineDesc>(&description);
            pipeline && !validate_pipeline_state(*pipeline, lastError_))
            return false;
        destroy_resource(handle);
        ResourceRecord record;
        record.kind = handle.kind;
        record.transientUniform = transientUniform;
        record.streamCapacity = streamCapacity;
        std::visit(
            [&](const auto &desc) {
                using T = std::decay_t<decltype(desc)>;
                if constexpr (std::is_same_v<T, TextureDesc>) {
                    TexturePhysicalImagePlan plan;
                    if (!prepare_backend_texture(desc, BackendApi::Vulkan, capabilities_.hardware, plan, lastError_))
                        return;
                    const VkFormat format = format_of(texture_format_name(plan.format));
                    const bool depth = texture_format_is_depth(plan.format);
                    record.depthStencil = depth;
                    record.format = format;
                    record.uploadFormat = plan.format;
                    if (texture_format_is_compressed(plan.format) &&
                        !fixedFunctionFeatures_.textureCompressionBC) {
                        lastError_ = "Vulkan device does not support BC textures";
                        return;
                    }
                    record.width = plan.width;
                    record.height = plan.height;
                    record.mipLevels = plan.mipLevels;
                    record.layers = plan.physicalArrayLayers;
                    VkImageCreateInfo imageInfo{};
                    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
                    imageInfo.imageType = VK_IMAGE_TYPE_2D;
                    imageInfo.format = format;
                    imageInfo.extent = {plan.width, plan.height, 1};
                    imageInfo.mipLevels = plan.mipLevels;
                    imageInfo.arrayLayers = plan.physicalArrayLayers;
                    switch (plan.sampleCount) {
                    case 1:
                        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
                        break;
                    case 2:
                        imageInfo.samples = VK_SAMPLE_COUNT_2_BIT;
                        break;
                    case 4:
                        imageInfo.samples = VK_SAMPLE_COUNT_4_BIT;
                        break;
                    case 8:
                        imageInfo.samples = VK_SAMPLE_COUNT_8_BIT;
                        break;
                    default:
                        lastError_ = "Vulkan texture sample count is not representable";
                        return;
                    }
                    record.samples = imageInfo.samples;
                    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
                    imageInfo.usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                                  VK_IMAGE_USAGE_SAMPLED_BIT
                                            : VK_IMAGE_USAGE_SAMPLED_BIT |
                                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                    if (desc.renderTarget)
                        imageInfo.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                    if (desc.storage)
                        imageInfo.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
                    const std::array<std::uint32_t, 3> resourceFamilies{
                        graphicsFamily_, computeFamily_, copyFamily_};
                    std::vector<std::uint32_t> sharingFamilies;
                    for (const auto family : resourceFamilies) {
                        if (family == UINT32_MAX ||
                            std::find(sharingFamilies.begin(), sharingFamilies.end(), family) !=
                                sharingFamilies.end())
                            continue;
                        sharingFamilies.push_back(family);
                    }
                    record.concurrentSharing = sharingFamilies.size() > 1;
                    if (record.concurrentSharing) {
                        imageInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
                        imageInfo.queueFamilyIndexCount =
                            static_cast<std::uint32_t>(sharingFamilies.size());
                        imageInfo.pQueueFamilyIndices = sharingFamilies.data();
                    }
                    if (vkCreateImage(device_, &imageInfo, nullptr, &record.image) != VK_SUCCESS)
                        return;
                    VkMemoryRequirements requirements{};
                    vkGetImageMemoryRequirements(device_, record.image, &requirements);
                    record.size = static_cast<std::size_t>(
                        std::min<VkDeviceSize>(requirements.size, SIZE_MAX));
                    if (!allocate_resource_memory(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                                  record.memory, record.gpuAllocation,
                                                  record.pooledMemory)) {
                        vkDestroyImage(device_, record.image, nullptr);
                        record.image = VK_NULL_HANDLE;
                        return;
                    }
                    if (vkBindImageMemory(device_, record.image, record.memory,
                                          record.pooledMemory ? record.gpuAllocation.offset : 0) !=
                        VK_SUCCESS) {
                        const auto wasPooled = record.pooledMemory;
                        if (wasPooled)
                            release_gpu_allocation(record);
                        if (!wasPooled && record.memory != VK_NULL_HANDLE)
                            vkFreeMemory(device_, record.memory, nullptr);
                        record.memory = VK_NULL_HANDLE;
                        vkDestroyImage(device_, record.image, nullptr);
                        record.image = VK_NULL_HANDLE;
                        lastError_ = "Vulkan image memory binding failed";
                        return;
                    }
                    VkImageViewCreateInfo viewInfo{};
                    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                    viewInfo.image = record.image;
                    viewInfo.viewType = plan.physicalArrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                                     : VK_IMAGE_VIEW_TYPE_2D;
                    viewInfo.format = format;
                    viewInfo.subresourceRange.aspectMask =
                        depth ? (plan.format == TextureFormat::D24UnormS8Uint
                                     ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                                     : VK_IMAGE_ASPECT_DEPTH_BIT)
                              : VK_IMAGE_ASPECT_COLOR_BIT;
                    viewInfo.subresourceRange.levelCount = plan.mipLevels;
                    viewInfo.subresourceRange.layerCount = plan.physicalArrayLayers;
                    if (vkCreateImageView(device_, &viewInfo, nullptr, &record.view) !=
                        VK_SUCCESS) {
                        lastError_ = "Vulkan texture image view creation failed";
                        return;
                    }
                    if (depth) {
                        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                        if (vkCreateImageView(device_, &viewInfo, nullptr, &record.sampledView) !=
                            VK_SUCCESS) {
                            lastError_ = "Vulkan depth sampling view creation failed";
                            return;
                        }
                    }
                    // Off-screen color targets use the dynamic attachment path at bind time.
                    // The static framebuffer is reserved for the swapchain's actual format.
                } else if constexpr (std::is_same_v<T, BufferDesc>) {
                    record.size = desc.size;
                    VkBufferCreateInfo bufferInfo{};
                    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                    bufferInfo.size = streamCapacity ? streamCapacity : std::max<std::size_t>(desc.size, 1);
                    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    if (desc.vertexBuffer)
                        bufferInfo.usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
                    if (desc.indexBuffer) {
                        bufferInfo.usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
                        record.indexStride = index_element_bytes(desc.stride);
                    }
                    if (desc.indirectBuffer)
                        bufferInfo.usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
                    if (!desc.vertexBuffer && !desc.indexBuffer)
                        bufferInfo.usage |=
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
                    // Structured SRVs and UAVs are both storage buffers in
                    // Vulkan. This flag is independent of input assembly.
                    if (desc.structuredBuffer || desc.storageBuffer)
                        bufferInfo.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                    const std::array<std::uint32_t, 3> resourceFamilies{
                        graphicsFamily_, computeFamily_, copyFamily_};
                    std::vector<std::uint32_t> sharingFamilies;
                    for (const auto family : resourceFamilies) {
                        if (family == UINT32_MAX ||
                            std::find(sharingFamilies.begin(), sharingFamilies.end(), family) !=
                                sharingFamilies.end())
                            continue;
                        sharingFamilies.push_back(family);
                    }
                    record.concurrentSharing = sharingFamilies.size() > 1;
                    if (record.concurrentSharing) {
                        bufferInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
                        bufferInfo.queueFamilyIndexCount =
                            static_cast<std::uint32_t>(sharingFamilies.size());
                        bufferInfo.pQueueFamilyIndices = sharingFamilies.data();
                    }
                    if (vkCreateBuffer(device_, &bufferInfo, nullptr, &record.buffer) != VK_SUCCESS)
                        return;
                    VkMemoryRequirements requirements{};
                    vkGetBufferMemoryRequirements(device_, record.buffer, &requirements);
                    if (!((transientUniform || streamCapacity) && allocate_mapped_uniform(requirements, record)) &&
                        !allocate_resource_memory(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                                  record.memory, record.gpuAllocation,
                                                  record.pooledMemory)) {
                        vkDestroyBuffer(device_, record.buffer, nullptr);
                        record.buffer = VK_NULL_HANDLE;
                        return;
                    }
                    if (vkBindBufferMemory(device_, record.buffer, record.memory,
                                           record.pooledMemory ? record.gpuAllocation.offset : 0) !=
                        VK_SUCCESS) {
                        const auto wasPooled = record.pooledMemory;
                        if (wasPooled)
                            release_gpu_allocation(record);
                        if (!wasPooled && record.memory != VK_NULL_HANDLE)
                            vkFreeMemory(device_, record.memory, nullptr);
                        record.memory = VK_NULL_HANDLE;
                        vkDestroyBuffer(device_, record.buffer, nullptr);
                        record.buffer = VK_NULL_HANDLE;
                        lastError_ = "Vulkan buffer memory binding failed";
                        return;
                    }
                } else if constexpr (std::is_same_v<T, SamplerDesc>) {
                    VkSamplerCreateInfo samplerInfo{};
                    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                    samplerInfo.magFilter =
                        desc.filter == "nearest" ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
                    samplerInfo.minFilter =
                        desc.filter == "nearest" ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
                    samplerInfo.mipmapMode = desc.filter == "nearest"
                                                 ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                                                 : VK_SAMPLER_MIPMAP_MODE_LINEAR;
                    samplerInfo.addressModeU = desc.addressU == "clamp"
                                                   ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                                   : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                    samplerInfo.addressModeV = desc.addressV == "clamp"
                                                   ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                                   : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                    samplerInfo.addressModeW = desc.addressW == "clamp"
                                                   ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                                   : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                    samplerInfo.maxAnisotropy =
                        std::clamp(desc.maxAnisotropy, 1.0f, maxAnisotropy_);
                    samplerInfo.anisotropyEnable =
                        desc.filter != "nearest" && samplerInfo.maxAnisotropy > 1.0f;
                    samplerInfo.compareEnable = desc.compareEnable ? VK_TRUE : VK_FALSE;
                    samplerInfo.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
                    samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
                    vkCreateSampler(device_, &samplerInfo, nullptr, &record.sampler);
                } else if constexpr (std::is_same_v<T, ShaderDesc>) {
                    const auto compiled = shaderCompiler_->compile(desc, BackendApi::Vulkan);
                    if (!compiled.valid || compiled.bytecode.size() % sizeof(std::uint32_t) != 0) {
                        lastError_ = compiled.diagnostics.empty() ? "invalid Vulkan SPIR-V bytecode"
                                                                  : compiled.diagnostics;
                        if (validationEnabled_)
                            std::fprintf(stderr, "Vulkan shader %s: %s\n", desc.name.c_str(),
                                         lastError_.c_str());
                        return;
                    }
                    record.shaderBindings = compiled.bindings;
                    if (!validate_backend_shader_layout(record.shaderBindings, lastError_))
                        return;
                    VkShaderModuleCreateInfo shaderInfo{};
                    shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                    shaderInfo.codeSize = compiled.bytecode.size();
                    shaderInfo.pCode =
                        reinterpret_cast<const std::uint32_t *>(compiled.bytecode.data());
                    vkCreateShaderModule(device_, &shaderInfo, nullptr, &record.shader);
                } else if constexpr (std::is_same_v<T, PipelineDesc>) {
                    record.pipeline = desc;
                    record.pipeline.vertexLayout = resolve_vertex_layout(desc);
                } else if constexpr (std::is_same_v<T, MaterialDesc>) {
                    record.material = desc;
                }
            },
            description);
        resources_.emplace(handle.id, std::move(record));
        if (const auto inserted = resources_.find(handle.id);
            inserted != resources_.end() && inserted->second.buffer != VK_NULL_HANDLE) {
            bufferUsages_[inserted->second.buffer] = {};
        }
        ++stats_.resourceCreates;
        if (const auto *buffer = std::get_if<BufferDesc>(&description);
            buffer && !buffer->initialData.empty()) {
            if (!upload_buffer(handle, 0, buffer->initialData, true)) {
                if (lastError_.empty())
                    lastError_ = "Vulkan initial buffer upload failed";
                else
                    lastError_ = "Vulkan initial buffer upload failed: " + lastError_;
                retire_resource(handle);
                return false;
            }
        }
        if (const auto *texture = std::get_if<TextureDesc>(&description);
            texture && !texture->initialData.empty()) {
            if (!upload_texture({handle, 0, 0, texture->width, texture->height, 0,
                                 texture->initialData})) {
                if (lastError_.empty())
                    lastError_ = "Vulkan initial texture upload failed";
                else
                    lastError_ = "Vulkan initial texture upload failed: " + lastError_;
                retire_resource(handle);
                return false;
            }
        }
        if (const auto *texture = std::get_if<TextureDesc>(&description); texture) {
            const auto &levels = texture->initialSubresources;
            for (std::size_t i = 0; i < levels.size(); ++i) {
                if (!upload_texture(render_detail::initial_upload(handle, levels, i))) {
                    if (lastError_.empty())
                        lastError_ = "Vulkan initial texture subresource upload failed";
                    else
                        lastError_ =
                            "Vulkan initial texture subresource upload failed: " + lastError_;
                    retire_resource(handle);
                    return false;
                }
            }
            const auto hasExplicitMip = std::any_of(
                texture->initialSubresources.begin(), texture->initialSubresources.end(),
                [](const TextureDesc::SubresourceData &subresource) {
                    return subresource.mipLevel > 0;
                });
            if (texture->generateMips && texture->mipLevels > 1 && !hasExplicitMip &&
                (!texture->initialData.empty() || !texture->initialSubresources.empty()) &&
                !generate_mips(handle)) {
                if (lastError_.empty())
                    lastError_ = "Vulkan initial texture mip generation failed";
                else
                    lastError_ = "Vulkan initial texture mip generation failed: " + lastError_;
                retire_resource(handle);
                return false;
            }
        }
        const auto created = resources_.find(handle.id);
        if (created == resources_.end() ||
            ((handle.kind == ResourceKind::Texture2D ||
              handle.kind == ResourceKind::DepthStencil) &&
             (!created->second.image || !created->second.memory || !created->second.view)) ||
            (handle.kind == ResourceKind::Buffer &&
             (!created->second.buffer || !created->second.memory))) {
            if (lastError_.empty())
                lastError_ = "Vulkan resource creation failed";
            if (created != resources_.end())
                retire_resource(handle);
            return false;
        }
        if (handle.kind == ResourceKind::Sampler && !created->second.sampler) {
            if (lastError_.empty())
                lastError_ = "Vulkan sampler creation failed";
            retire_resource(handle);
            return false;
        }
        if (handle.kind == ResourceKind::Shader && !created->second.shader) {
            if (lastError_.empty())
                lastError_ = "Vulkan shader module creation failed";
            retire_resource(handle);
            return false;
        }
        return true;
    }
    void release_descriptor_sets(ResourceRecord &resource, bool defer = true) {
        if (resource.descriptorPool == VK_NULL_HANDLE || resource.descriptorSets.empty())
            return;
        resource.objectBufferId = 0;
        resource.objectBuffer = VK_NULL_HANDLE;
        resource.objectLayout = VK_NULL_HANDLE;
        auto &sets = resource.descriptorSets;
        if (!resource.descriptorFrame) {
            sets.erase(std::remove(sets.begin(), sets.end(), VK_NULL_HANDLE), sets.end());
            if (!sets.empty()) {
                if (defer) {
                    auto &groups = frame().descriptors;
                    if (groups.empty() || groups.back().pool != resource.descriptorPool)
                        groups.push_back({resource.descriptorPool, {}});
                    auto &group = groups.back().sets;
                    group.insert(group.end(), sets.begin(), sets.end());
                } else {
                    vkFreeDescriptorSets(device_, resource.descriptorPool,
                                         static_cast<std::uint32_t>(sets.size()), sets.data());
                }
            }
        }
        sets.clear();
        resource.descriptorFrame = 0;
        resource.descriptorSet = VK_NULL_HANDLE;
        resource.descriptorPool = VK_NULL_HANDLE;
    }
    void release_resource(ResourceRecord &resource) {
        if (resource.alias) {
            resource = {};
            return;
        }
        release_descriptor_sets(resource, false);
#if defined(SHINKOU_WITH_IMGUI)
        if (resource.imguiSet && ImGui::GetCurrentContext() &&
            ImGui::GetIO().BackendRendererUserData)
            ImGui_ImplVulkan_RemoveTexture(resource.imguiSet);
        resource.imguiSet = VK_NULL_HANDLE;
#endif
        if (resource.shader != VK_NULL_HANDLE)
            vkDestroyShaderModule(device_, resource.shader, nullptr);
        for (const auto &variant : resource.graphicsVariants)
            vkDestroyPipeline(device_, variant.pipeline, nullptr);
        if (resource.computePipeline != VK_NULL_HANDLE)
            vkDestroyPipeline(device_, resource.computePipeline, nullptr);
        if (resource.pipelineLayout != VK_NULL_HANDLE)
            vkDestroyPipelineLayout(device_, resource.pipelineLayout, nullptr);
        if (resource.descriptorLayout != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(device_, resource.descriptorLayout, nullptr);
        for (const auto layout : resource.descriptorLayouts) {
            if (layout != VK_NULL_HANDLE && layout != bindlessLayout_)
                vkDestroyDescriptorSetLayout(device_, layout, nullptr);
        }
        if (resource.framebuffer != VK_NULL_HANDLE)
            vkDestroyFramebuffer(device_, resource.framebuffer, nullptr);
        if (resource.sampledView != VK_NULL_HANDLE)
            vkDestroyImageView(device_, resource.sampledView, nullptr);
        if (resource.view != VK_NULL_HANDLE) {
            // A physical texture can move between slots via the transient
            // cache. Once its retirement fence completes, invalidate every
            // framebuffer referencing the view before the handle can be reused.
            for (auto &slot : frames_)
                discard_framebuffers(slot, [&](const CachedFramebuffer &entry) {
                    return std::find(entry.views.begin(), entry.views.end(), resource.view) !=
                           entry.views.end();
                });
            vkDestroyImageView(device_, resource.view, nullptr);
        }
        if (resource.sampler != VK_NULL_HANDLE)
            vkDestroySampler(device_, resource.sampler, nullptr);
        if (resource.image != VK_NULL_HANDLE) {
            imageUsages_.erase(resource.image);
            vkDestroyImage(device_, resource.image, nullptr);
        }
        if (resource.buffer != VK_NULL_HANDLE) {
            bufferUsages_.erase(resource.buffer);
            vkDestroyBuffer(device_, resource.buffer, nullptr);
        }
        const auto wasPooled = resource.pooledMemory;
        if (wasPooled)
            release_gpu_allocation(resource);
        if (!wasPooled && resource.memory != VK_NULL_HANDLE)
            vkFreeMemory(device_, resource.memory, nullptr);
        resource.memory = VK_NULL_HANDLE;
        resource = {};
    }
    void destroy_resource(ResourceHandle handle) override {
        retire_resource(handle);
    }
    bool alias_resource(ResourceHandle logical, ResourceHandle physical) override {
        const auto source = resources_.find(physical.id);
        if (!logical || !physical || source == resources_.end() ||
            source->second.kind != physical.kind || source->second.kind != logical.kind ||
            (source->second.kind != ResourceKind::Texture2D &&
             source->second.kind != ResourceKind::DepthStencil &&
             source->second.kind != ResourceKind::Buffer) ||
            ((source->second.kind == ResourceKind::Texture2D &&
              source->second.image == VK_NULL_HANDLE) ||
             (source->second.kind == ResourceKind::Buffer &&
              source->second.buffer == VK_NULL_HANDLE)))
            return false;
        ResourceRecord alias;
        alias.kind = source->second.kind;
        alias.buffer = source->second.buffer;
        alias.image = source->second.image;
        alias.view = source->second.view;
        alias.sampledView = source->second.sampledView;
        alias.framebuffer = source->second.framebuffer;
        alias.memory = source->second.memory;
        alias.gpuAllocation = source->second.gpuAllocation;
        alias.pooledMemory = source->second.pooledMemory;
        alias.depthStencil = source->second.depthStencil;
        alias.size = source->second.size;
        alias.indexStride = source->second.indexStride;
        alias.format = source->second.format;
        alias.uploadFormat = source->second.uploadFormat;
        alias.width = source->second.width;
        alias.height = source->second.height;
        alias.mipLevels = source->second.mipLevels;
        alias.layers = source->second.layers;
        alias.samples = source->second.samples;
        alias.usage = source->second.usage;
        alias.concurrentSharing = source->second.concurrentSharing;
        alias.ownerQueue = source->second.ownerQueue;
        alias.ownerBatch = source->second.ownerBatch;
        alias.alias = true;
        resources_.emplace(logical.id, std::move(alias));
        return true;
    }
    bool update_buffer(const BufferUpdate &update) override {
        return upload_buffer(update.buffer, update.offset, update.data, false);
    }
    bool upload_buffer(ResourceHandle handle, std::size_t destination,
                       const std::vector<std::uint8_t> &data, bool initial) {
        const auto it = resources_.find(handle.id);
        if (handle.kind != ResourceKind::Buffer || it == resources_.end() ||
            it->second.kind != ResourceKind::Buffer || !it->second.buffer || data.empty() ||
            destination > it->second.size || data.size() > it->second.size - destination ||
            frameActive_ ||
            frame().graphics == VK_NULL_HANDLE) {
            lastError_ = "Vulkan buffer handle or update state is invalid";
            return false;
        }
        auto &resource = it->second;
        // Initial data targets either a new range or a spare from this slot
        // after its fence. Queue submission publishes coherent host writes.
        // Ordinary updates may target in-flight buffers and must stay ordered.
        if (initial && resource.mappedUniform) {
            std::memcpy(resource.mappedUniform + destination, data.data(), data.size());
            return true;
        }
        VkBuffer staging{};
        VkDeviceSize offset{};
        if (!stage_bytes(data, staging, offset))
            return false;
        const auto command = uploadCommand_;
        auto &state = bufferUsages_.at(resource.buffer);
        const auto previous = state.usage;
        state.queue = graphicsQueue_;
        VkBufferMemoryBarrier before{};
        before.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        before.srcAccessMask = buffer_access_of(previous);
        before.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before.buffer = resource.buffer;
        before.offset = destination;
        before.size = data.size();
        vkCmdPipelineBarrier(command, buffer_stage_of(previous), VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 1, &before, 0, nullptr);
        VkBufferCopy copy{offset, destination, data.size()};
        vkCmdCopyBuffer(command, staging, resource.buffer, 1, &copy);
        VkBufferMemoryBarrier after = before;
        after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        after.dstAccessMask = buffer_access_of(previous);
        auto nextStages = buffer_stage_of(previous);
        if (previous == ResourceUsage::Unknown) {
            // A new palette or source mesh has no prior stage to restore.
            // Publish its initial upload before the first graph consumer.
            after.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            nextStages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, nextStages, 0, 0, nullptr, 1,
                             &after, 0, nullptr);
        return true;
    }
    bool exchange_texture_mips(ResourceHandle live, ResourceHandle next) override {
        if (frameActive_) return false;
        return exchange_bc_images(resources_, live, next, [&] {
            for (auto &[id, record] : resources_) {
                if (record.kind == ResourceKind::Material && !record.descriptorSets.empty() &&
                    material_uses_image(record.material, live))
                    release_descriptor_sets(record);
            }
        });
    }
    bool update_texture(const TextureUpdate &update) override {
        return upload_texture({update.texture, update.mipLevel, update.layer, update.width,
                               update.height, update.rowPitch, update.data, update.x, update.y});
    }
    bool upload_texture(const render_detail::TextureUpload &update) {
        const auto it = resources_.find(update.texture.id);
        if (update.texture.kind != ResourceKind::Texture2D || it == resources_.end() ||
            it->second.kind != ResourceKind::Texture2D || it->second.image == VK_NULL_HANDLE ||
            update.data.empty() || update.width == 0 || update.height == 0 || frameActive_ ||
            frame().graphics == VK_NULL_HANDLE) {
            lastError_ = "Vulkan texture handle or update state is invalid";
            return false;
        }
        auto &resource = it->second;
        if (resource.depthStencil || update.mipLevel >= resource.mipLevels ||
            update.layer >= resource.layers) {
            lastError_ = "Vulkan texture update targets an invalid subresource";
            return false;
        }
        const auto layout = render_detail::transfer_layout(resource.uploadFormat, resource.width,
                                                           resource.height, update);
        const auto block = texture_format_block_bytes(resource.uploadFormat);
        const auto unit = block ? block : texture_format_bytes_per_pixel(resource.uploadFormat);
        if (!layout || resource.samples != VK_SAMPLE_COUNT_1_BIT || layout.pitch % unit) {
            lastError_ = "Vulkan texture update exceeds resource limits";
            return false;
        }
        VkBuffer staging{};
        VkDeviceSize offset{};
        if (!stage_bytes(update.data, staging, offset))
            return false;
        const auto command = uploadCommand_;
        VkImageMemoryBarrier toTransfer{};
        toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        const auto usageIt = imageUsages_.find(resource.image);
        const auto previousUsage =
            usageIt == imageUsages_.end() ? ResourceUsage::Unknown : usageIt->second.usage;
        toTransfer.oldLayout = previousUsage == ResourceUsage::Unknown ? VK_IMAGE_LAYOUT_UNDEFINED
                                                                       : layout_of(previousUsage);
        toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toTransfer.srcAccessMask = access_of(previousUsage);
        toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toTransfer.image = resource.image;
        // The backend tracks one layout for the complete image. Transition
        // the complete image here as well; a single-mip barrier combined with
        // a whole-image state map makes later mip/layer uploads use an invalid
        // old layout.
        toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toTransfer.subresourceRange.baseMipLevel = 0;
        toTransfer.subresourceRange.levelCount = resource.mipLevels;
        toTransfer.subresourceRange.baseArrayLayer = 0;
        toTransfer.subresourceRange.layerCount = resource.layers;
        if (update.beginTransfer)
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &toTransfer);
        VkBufferImageCopy copy{};
        copy.bufferOffset = offset;
        // Zero selects tightly packed rows, including partial edge blocks.
        copy.bufferRowLength = layout.pitch == layout.rowBytes ? 0u :
            static_cast<std::uint32_t>(layout.pitch / unit) * (block ? 4u : 1u);
        copy.bufferImageHeight = 0;
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.mipLevel = update.mipLevel;
        copy.imageSubresource.baseArrayLayer = update.layer;
        copy.imageSubresource.layerCount = 1;
        copy.imageOffset = {static_cast<std::int32_t>(update.x),
                            static_cast<std::int32_t>(update.y), 0};
        copy.imageExtent = {update.width, update.height, 1};
        vkCmdCopyBufferToImage(command, staging, resource.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        if (!update.endTransfer) {
            imageUsages_[resource.image] = {ResourceUsage::CopyDestination, graphicsQueue_};
            resource.usage = ResourceUsage::CopyDestination;
            return true;
        }
        VkImageMemoryBarrier toShader = toTransfer;
        toShader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toShader.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toShader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &toShader);
        imageUsages_[resource.image] = {ResourceUsage::ShaderRead, graphicsQueue_};
        resource.usage = ResourceUsage::ShaderRead;
        return true;
    }
    bool resolve_texture(ResourceHandle destination, ResourceHandle source) override {
        const auto destinationIt = resources_.find(destination.id);
        const auto sourceIt = resources_.find(source.id);
        if (!frameActive_ || activeCommandBuffer_ == VK_NULL_HANDLE ||
            destination.kind != ResourceKind::Texture2D || source.kind != ResourceKind::Texture2D ||
            destination.id == source.id || destinationIt == resources_.end() ||
            sourceIt == resources_.end() || destinationIt->second.kind != ResourceKind::Texture2D ||
            sourceIt->second.kind != ResourceKind::Texture2D ||
            destinationIt->second.image == VK_NULL_HANDLE ||
            sourceIt->second.image == VK_NULL_HANDLE) {
            lastError_ =
                "Vulkan resolve requires an active command buffer and two valid texture resources";
            return false;
        }
        const auto &destinationResource = destinationIt->second;
        const auto &sourceResource = sourceIt->second;
        if (sourceResource.samples == VK_SAMPLE_COUNT_1_BIT ||
            destinationResource.samples != VK_SAMPLE_COUNT_1_BIT ||
            sourceResource.width != destinationResource.width ||
            sourceResource.height != destinationResource.height ||
            sourceResource.layers != destinationResource.layers ||
            sourceResource.mipLevels != destinationResource.mipLevels ||
            sourceResource.format != destinationResource.format || sourceResource.depthStencil ||
            destinationResource.depthStencil) {
            lastError_ = "Vulkan resolve resources must match and use a color MSAA source";
            return false;
        }
        if (renderPassActive_) {
            vkCmdEndRenderPass(activeCommandBuffer_);
            renderPassActive_ = false;
        }
        const auto sourceUsageIt = imageUsages_.find(sourceResource.image);
        const auto destinationUsageIt = imageUsages_.find(destinationResource.image);
        const auto sourceUsage =
            sourceUsageIt == imageUsages_.end() ? ResourceUsage::Unknown : sourceUsageIt->second.usage;
        const auto destinationUsage = destinationUsageIt == imageUsages_.end()
                                          ? ResourceUsage::Unknown
                                          : destinationUsageIt->second.usage;
        if (sourceUsage == ResourceUsage::Unknown) {
            lastError_ = "Vulkan resolve source image has no tracked layout";
            return false;
        }
        const auto makeBarrier = [](VkImage image, ResourceUsage previous, VkImageLayout oldLayout,
                                    VkImageLayout newLayout, VkAccessFlags sourceAccess,
                                    VkAccessFlags destinationAccess, std::uint32_t mipLevels,
                                    std::uint32_t layers) {
            VkImageMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.oldLayout = oldLayout;
            barrier.newLayout = newLayout;
            barrier.srcAccessMask = sourceAccess == 0 ? access_of(previous) : sourceAccess;
            barrier.dstAccessMask = destinationAccess;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, layers};
            return barrier;
        };
        const auto sourceToTransfer =
            makeBarrier(sourceResource.image, sourceUsage, layout_of(sourceUsage),
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
                        sourceResource.mipLevels, sourceResource.layers);
        const auto destinationOldLayout = destinationUsage == ResourceUsage::Unknown
                                              ? VK_IMAGE_LAYOUT_UNDEFINED
                                              : layout_of(destinationUsage);
        const auto destinationToTransfer =
            makeBarrier(destinationResource.image, destinationUsage, destinationOldLayout,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        destinationUsage == ResourceUsage::Unknown ? VK_ACCESS_NONE : 0,
                        VK_ACCESS_TRANSFER_WRITE_BIT, destinationResource.mipLevels,
                        destinationResource.layers);
        const std::array<VkImageMemoryBarrier, 2> before{sourceToTransfer, destinationToTransfer};
        vkCmdPipelineBarrier(activeCommandBuffer_, queue_stage_mask(sourceUsage),
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                             static_cast<std::uint32_t>(before.size()), before.data());
        for (std::uint32_t mip = 0; mip < sourceResource.mipLevels; ++mip) {
            VkImageResolve region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, sourceResource.layers};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, destinationResource.layers};
            region.extent = {std::max(1u, sourceResource.width >> mip),
                             std::max(1u, sourceResource.height >> mip), 1};
            vkCmdResolveImage(activeCommandBuffer_, sourceResource.image,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destinationResource.image,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
        const auto sourceAfter = makeBarrier(
            sourceResource.image, ResourceUsage::ShaderRead, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_SHADER_READ_BIT, sourceResource.mipLevels, sourceResource.layers);
        const auto destinationAfter = makeBarrier(
            destinationResource.image, ResourceUsage::ShaderRead,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, destinationResource.mipLevels,
            destinationResource.layers);
        const std::array<VkImageMemoryBarrier, 2> after{sourceAfter, destinationAfter};
        vkCmdPipelineBarrier(activeCommandBuffer_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                             static_cast<std::uint32_t>(after.size()), after.data());
        imageUsages_[sourceResource.image] = {ResourceUsage::ShaderRead, activeQueue_};
        imageUsages_[destinationResource.image] = {ResourceUsage::ShaderRead, activeQueue_};
        sourceIt->second.usage = ResourceUsage::ShaderRead;
        destinationIt->second.usage = ResourceUsage::ShaderRead;
        return true;
    }
    bool generate_mips(ResourceHandle texture) override {
        const auto it = resources_.find(texture.id);
        if (texture.kind != ResourceKind::Texture2D || it == resources_.end() ||
            it->second.kind != ResourceKind::Texture2D || it->second.image == VK_NULL_HANDLE ||
            it->second.depthStencil || texture_format_is_compressed(it->second.uploadFormat) ||
            it->second.mipLevels <= 1 || frameActive_ ||
            frame().graphics == VK_NULL_HANDLE) {
            lastError_ = "Vulkan mip generation handle or resource is invalid";
            return false;
        }
        auto &resource = it->second;
        if (!ensure_upload_command())
            return false;
        const auto command = uploadCommand_;
        VkImageMemoryBarrier firstSource{};
        firstSource.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        const auto usageIt = imageUsages_.find(resource.image);
        const auto previousUsage =
            usageIt == imageUsages_.end() ? ResourceUsage::Unknown : usageIt->second.usage;
        firstSource.oldLayout = previousUsage == ResourceUsage::Unknown ? VK_IMAGE_LAYOUT_UNDEFINED
                                                                        : layout_of(previousUsage);
        firstSource.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        firstSource.srcAccessMask = access_of(previousUsage);
        firstSource.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        firstSource.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        firstSource.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        firstSource.image = resource.image;
        firstSource.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier firstDestination = firstSource;
        firstDestination.oldLayout = firstSource.oldLayout;
        firstDestination.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        firstDestination.srcAccessMask = firstSource.srcAccessMask;
        firstDestination.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        firstDestination.subresourceRange.baseMipLevel = 1;
        firstDestination.subresourceRange.levelCount = resource.mipLevels - 1;
        firstSource.subresourceRange.layerCount = resource.layers;
        firstDestination.subresourceRange.layerCount = resource.layers;
        vkCmdPipelineBarrier(
            command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
            nullptr, 0, nullptr, 2,
            std::array<VkImageMemoryBarrier, 2>{firstSource, firstDestination}.data());
        std::int32_t sourceWidth = static_cast<std::int32_t>(resource.width);
        std::int32_t sourceHeight = static_cast<std::int32_t>(resource.height);
        for (std::uint32_t level = 1; level < resource.mipLevels; ++level) {
            const auto destinationWidth = std::max(1, sourceWidth / 2);
            const auto destinationHeight = std::max(1, sourceHeight / 2);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, resource.layers};
            blit.srcOffsets[1] = {sourceWidth, sourceHeight, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, resource.layers};
            blit.dstOffsets[1] = {destinationWidth, destinationHeight, 1};
            vkCmdBlitImage(command, resource.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           resource.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                           VK_FILTER_LINEAR);
            VkImageMemoryBarrier sourceAfter{};
            sourceAfter.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            sourceAfter.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            sourceAfter.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            sourceAfter.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            sourceAfter.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            sourceAfter.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            sourceAfter.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            sourceAfter.image = resource.image;
            sourceAfter.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0,
                                            resource.layers};
            VkImageMemoryBarrier destinationAfter = sourceAfter;
            destinationAfter.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            destinationAfter.newLayout = level + 1 < resource.mipLevels
                                             ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                             : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            destinationAfter.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            destinationAfter.dstAccessMask = level + 1 < resource.mipLevels
                                                 ? VK_ACCESS_TRANSFER_READ_BIT
                                                 : VK_ACCESS_SHADER_READ_BIT;
            destinationAfter.subresourceRange.baseMipLevel = level;
            vkCmdPipelineBarrier(
                command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                nullptr, 0, nullptr, 2,
                std::array<VkImageMemoryBarrier, 2>{sourceAfter, destinationAfter}.data());
            sourceWidth = destinationWidth;
            sourceHeight = destinationHeight;
        }
        imageUsages_[resource.image] = {ResourceUsage::ShaderRead, graphicsQueue_};
        resource.usage = ResourceUsage::ShaderRead;
        return true;
    }
    BindlessTableHandle create_bindless_table(const BindlessTableDesc &description) override {
        if (!descriptorIndexingEnabled_ || descriptorPool_ == VK_NULL_HANDLE ||
            bindlessLayout_ == VK_NULL_HANDLE || description.type != DescriptorType::Texture ||
            description.capacity == 0 || description.capacity > 4096) {
            lastError_ = "Vulkan bindless tables currently require texture descriptors with "
                         "capacity 1..4096";
            return {};
        }
        std::uint32_t variableCount = description.capacity;
        VkDescriptorSetVariableDescriptorCountAllocateInfo variableInfo{};
        variableInfo.sType =
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
        variableInfo.descriptorSetCount = 1;
        variableInfo.pDescriptorCounts = &variableCount;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (!allocate_descriptor_sets(1, &bindlessLayout_, &set, pool, &variableInfo)) {
            lastError_ = "Vulkan bindless descriptor set allocation failed";
            return {};
        }
        const auto id = nextBindlessTable_++;
        bindlessTables_[id] = {set, bindlessLayout_, pool,
                               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, description.capacity};
        return {id, 0, description.capacity};
    }
    bool update_bindless(BindlessTableHandle table, std::uint32_t slot, ResourceHandle resource,
                         DescriptorType type) override {
        const auto tableIt = bindlessTables_.find(table.id);
        const auto resourceIt = resources_.find(resource.id);
        if (tableIt == bindlessTables_.end() || slot >= tableIt->second.capacity ||
            resourceIt == resources_.end() || type != DescriptorType::Texture ||
            tableIt->second.descriptorType != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            lastError_ = "Vulkan bindless descriptor update type or slot is invalid";
            return false;
        }
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = tableIt->second.set;
        write.dstBinding = 0;
        write.dstArrayElement = slot;
        write.descriptorCount = 1;
        VkDescriptorImageInfo image{};
        if (type == DescriptorType::Texture && resourceIt->second.view != VK_NULL_HANDLE) {
            image.sampler = defaultSampler_;
            image.imageView = resourceIt->second.sampledView ? resourceIt->second.sampledView
                                                             : resourceIt->second.view;
            image.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &image;
        } else {
            lastError_ = "Vulkan bindless resource has no compatible native view";
            return false;
        }
        // UPDATE_AFTER_BIND still forbids changing descriptors that an
        // executing shader may be reading. Drain only a table actually bound.
        if (tableIt->second.bound) {
            if (frameActive_) {
                lastError_ = "Vulkan bindless table is already in use by this frame";
                return false;
            }
            for (const auto &slot : frames_)
                if (!wait_for_slot(slot))
                    return false;
            tableIt->second.bound = false;
        }
        vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
        return true;
    }
    void destroy_bindless_table(BindlessTableHandle table) override {
        const auto it = bindlessTables_.find(table.id);
        if (it == bindlessTables_.end())
            return;
        if (boundBindlessTable_ == table.id)
            boundBindlessTable_ = 0;
        frame().tables.push_back(it->second);
        bindlessTables_.erase(it);
    }
    void bind_bindless_table(BindlessTableHandle table) override {
        if (bindlessTables_.find(table.id) == bindlessTables_.end())
            return;
        boundBindlessTable_ = table.id;
        const auto pipeline = boundPipeline_;
        const auto it = bindlessTables_.find(table.id);
        if (pipeline && it != bindlessTables_.end() && pipeline->pipelineLayout != VK_NULL_HANDLE &&
            frameActive_) {
            it->second.bound = true;
            const auto bindPoint = pipeline->pipeline.computeShader
                                       ? VK_PIPELINE_BIND_POINT_COMPUTE
                                       : VK_PIPELINE_BIND_POINT_GRAPHICS;
            vkCmdBindDescriptorSets(recording_command(), bindPoint, pipeline->pipelineLayout, 0, 1,
                                    &it->second.set, 0, nullptr);
        }
    }
    void retire_resource(ResourceHandle handle) override {
        const auto it = resources_.find(handle.id);
        if (it == resources_.end() || it->second.kind != handle.kind)
            return;
        if (boundPipeline_ == &it->second)
            boundPipeline_ = nullptr;
        if (boundMaterial_ == &it->second)
            boundMaterial_ = nullptr;
        frame().resources.push_back(std::move(it->second));
        resources_.erase(it);
    }
    bool device_failure(const char *message) {
        lastError_ = message;
        capabilities_.deviceState = RenderDeviceState::Lost;
        return false;
    }
    bool create_frame_slots() {
        VkFenceCreateInfo fence{};
        fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(device_, &fence, nullptr, &uploadFence_) != VK_SUCCESS)
            return false;
        for (std::size_t index=0; index<capabilities_.framesInFlight; ++index) {
            auto &slot = frames_[index];
            const auto makePool = [&](std::uint32_t family, VkCommandPool &pool) {
                VkCommandPoolCreateInfo create{};
                create.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                create.queueFamilyIndex = family;
                return vkCreateCommandPool(device_, &create, nullptr, &pool) == VK_SUCCESS;
            };
            if (!makePool(graphicsFamily_, slot.graphics) ||
                !makePool(graphicsFamily_, slot.upload) ||
                (computeFamily_ != UINT32_MAX && computeFamily_ != graphicsFamily_ &&
                 !makePool(computeFamily_, slot.compute)) ||
                (copyFamily_ != UINT32_MAX && copyFamily_ != graphicsFamily_ &&
                 copyFamily_ != computeFamily_ && !makePool(copyFamily_, slot.copy)) ||
                vkCreateFence(device_, &fence, nullptr, &slot.fence) != VK_SUCCESS)
                return false;
            if (swapchain_) {
                VkSemaphoreCreateInfo semaphore{};
                semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
                if (vkCreateSemaphore(device_, &semaphore, nullptr, &slot.acquired) != VK_SUCCESS)
                    return false;
            }
            if (timestampPeriod_ > 0.0f) {
                VkQueryPoolCreateInfo query{};
                query.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
                query.queryType = VK_QUERY_TYPE_TIMESTAMP;
                query.queryCount = 512;
                if (vkCreateQueryPool(device_, &query, nullptr, &slot.timestamps) != VK_SUCCESS)
                    slot.timestamps = VK_NULL_HANDLE;
            }
        }
        return true;
    }
    template <class Predicate>
    void discard_framebuffers(FrameSlot &slot, Predicate discard) {
        for (auto it = slot.framebuffers.begin(); it != slot.framebuffers.end();) {
            if (discard(it->second)) {
                vkDestroyFramebuffer(device_, it->second.framebuffer, nullptr);
                it = slot.framebuffers.erase(it);
            } else {
                ++it;
            }
        }
    }
    void release_retired(FrameSlot &slot) {
        for (auto &resource : slot.resources) {
            release_resource(resource);
            ++stats_.resourceDestroys;
        }
        slot.resources.clear();
        for (auto &table : slot.tables)
            if (table.set && table.pool)
                vkFreeDescriptorSets(device_, table.pool, 1, &table.set);
        slot.tables.clear();
        for (const auto &group : slot.descriptors)
            if (!group.sets.empty())
                vkFreeDescriptorSets(device_, group.pool,
                                     static_cast<std::uint32_t>(group.sets.size()), group.sets.data());
        slot.descriptors.clear();
    }
    void release_page(UploadPage &page) {
        if (page.mapped)
            vkUnmapMemory(device_, page.memory);
        if (page.buffer)
            vkDestroyBuffer(device_, page.buffer, nullptr);
        if (page.memory)
            vkFreeMemory(device_, page.memory, nullptr);
        page = {};
    }
    void destroy_frame_slots() {
        for (auto &slot : frames_)
            discard_framebuffers(slot, [](const auto &) { return true; });
        for (auto &slot : frames_) {
            release_retired(slot);
            if (slot.transientPool)
                vkDestroyDescriptorPool(device_, slot.transientPool, nullptr);
            for (auto &page : slot.pages)
                release_page(page);
            slot.spareStreams.clear([this](auto &stream) { release_resource(stream); });
            for (auto &entry : slot.spareUniforms)
                for (auto &resource : entry.second)
                    release_resource(resource);
            for (const auto pool : {slot.graphics, slot.compute, slot.copy, slot.upload})
                if (pool)
                    vkDestroyCommandPool(device_, pool, nullptr);
            for (const auto semaphore : slot.producers)
                if (semaphore)
                    vkDestroySemaphore(device_, semaphore, nullptr);
            if (slot.acquired)
                vkDestroySemaphore(device_, slot.acquired, nullptr);
            if (slot.fence)
                vkDestroyFence(device_, slot.fence, nullptr);
            if (slot.platformFence)
                vkDestroyFence(device_, slot.platformFence, nullptr);
            if (slot.timestamps)
                vkDestroyQueryPool(device_, slot.timestamps, nullptr);
            slot = {};
        }
        if (uploadFence_)
            vkDestroyFence(device_, uploadFence_, nullptr);
        uploadFence_ = VK_NULL_HANDLE;
        uploadCommand_ = VK_NULL_HANDLE;
        frameIndex_ = 0;
        slotPrepared_ = false;
        batchSignals_.clear();
    }
    void collect_garbage() override {
        // A failed acquisition/return to WSI can leave a partially submitted
        // graph without its final slot fence. Resize drains the device first.
        if (!device_ || frameActive_ || capabilities_.deviceState != RenderDeviceState::Ready)
            return;
        bool idle = !uploadCommand_;
        for (auto &slot : frames_) {
            if (!slot.submitted) {
                idle = idle && !slot.uploadsPending;
                continue;
            }
            if (vkGetFenceStatus(device_, slot.fence) != VK_SUCCESS ||
                (slot.platformSubmitted &&
                 vkGetFenceStatus(device_, slot.platformFence) != VK_SUCCESS)) {
                idle = false;
                continue;
            }
            release_retired(slot);
        }
        if (idle && !frame().submitted)
            release_retired(frame());
    }
    bool wait_for_slot(const FrameSlot &slot) {
        const auto wait = [&](VkFence fence) {
            return vkWaitForFences(device_, 1, &fence, VK_TRUE, 5'000'000'000ull) == VK_SUCCESS ||
                   device_failure("Vulkan frame slot fence wait failed");
        };
        return (!slot.submitted || wait(slot.fence)) &&
               (!slot.platformSubmitted || wait(slot.platformFence));
    }
    bool reset_uploads(FrameSlot &slot) {
        if (vkResetCommandPool(device_, slot.upload, 0) != VK_SUCCESS)
            return device_failure("Vulkan upload pool reset failed");
        slot.commands[slot.upload].used = 0;
        slot.uploadBytes = 0;
        VkDeviceSize retained = 0;
        for (auto &page : slot.pages) {
            page.used = 0;
            if (retained + page.capacity > 24u * 1024u * 1024u)
                release_page(page);
            else
                retained += page.capacity;
        }
        slot.pages.erase(std::remove_if(slot.pages.begin(), slot.pages.end(),
                                        [](const auto &page) { return !page.buffer; }),
                         slot.pages.end());
        return true;
    }
    bool prepare_frame_slot() {
        if (capabilities_.deviceState != RenderDeviceState::Ready || frameActive_)
            return false;
        if (slotPrepared_)
            return true;
        // Retirement happens after end_frame. Leave frame() pointing at that
        // submission until the first upload/transient of the next graph.
        if (frame().submitted && timelineSemaphoreSupported_)
            frameIndex_ = (frameIndex_ + 1) % capabilities_.framesInFlight;
        auto &slot = frame();
        if (!wait_for_slot(slot))
            return false;
        read_timestamps();
        slot.timestampCount = 0;
        release_retired(slot);
        // Retain only the previous use of this slot. The slot fence protects
        // stale combinations even if their individual views are still live.
        discard_framebuffers(slot, [&](const auto &entry) {
            return entry.generation != slot.generation;
        });
        if (slot.transientPool && vkResetDescriptorPool(device_, slot.transientPool, 0) != VK_SUCCESS)
            return device_failure("Vulkan transient descriptor pool reset failed");
        slot.transientPoolFull = false;
        slot.platformSubmitted = false;
        slot.submitted = false;
        slot.uploadsPending = false;
        ++slot.generation;
        for (const auto pool : {slot.graphics, slot.compute, slot.copy}) {
            if (!pool)
                continue;
            if (vkResetCommandPool(device_, pool, 0) != VK_SUCCESS)
                return device_failure("Vulkan frame pool reset failed");
            slot.commands[pool].used = 0;
        }
        if (!reset_uploads(slot))
            return false;
        slotPrepared_ = true;
        return true;
    }
    VkCommandBuffer next_command(VkCommandPool pool) {
        auto &batch = frame().commands[pool];
        if (batch.used == batch.buffers.size()) {
            VkCommandBufferAllocateInfo allocation{};
            allocation.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            allocation.commandPool = pool;
            allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocation.commandBufferCount = 1;
            VkCommandBuffer next{};
            if (vkAllocateCommandBuffers(device_, &allocation, &next) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            batch.buffers.push_back(next);
        }
        return batch.buffers[batch.used++];
    }
    bool ensure_upload_command() {
        if (!prepare_frame_slot())
            return false;
        if (uploadCommand_)
            return true;
        const auto command = next_command(frame().upload);
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!command || vkBeginCommandBuffer(command, &begin) != VK_SUCCESS) {
            lastError_ = "Vulkan upload command buffer allocation failed";
            return false;
        }
        uploadCommand_ = command;
        return true;
    }
    bool create_page(VkDeviceSize capacity, UploadPage &page, bool readback = false) {
        VkBufferCreateInfo create{};
        create.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        create.size = capacity;
        create.usage = readback ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateBuffer(device_, &create, nullptr, &page.buffer) != VK_SUCCESS)
            return false;
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device_, page.buffer, &requirements);
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.allocationSize = requirements.size;
        constexpr auto visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        constexpr auto cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        constexpr auto coherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const auto types = requirements.memoryTypeBits;
        // Uploads are write-only. Reading the same write-combined memory back
        // through the CPU can cost more than the entire render.
        auto type = readback ? find_memory_type(types, visible | cached | coherent) : UINT32_MAX;
        if (readback && type == UINT32_MAX)
            type = find_memory_type(types, visible | cached);
        if (type == UINT32_MAX)
            type = find_memory_type(types, visible | coherent);
        if (readback && type == UINT32_MAX)
            type = find_memory_type(types, visible);
        allocation.memoryTypeIndex = type;
        void *mapped{};
        if (allocation.memoryTypeIndex == UINT32_MAX ||
            vkAllocateMemory(device_, &allocation, nullptr, &page.memory) != VK_SUCCESS ||
            vkBindBufferMemory(device_, page.buffer, page.memory, 0) != VK_SUCCESS ||
            vkMapMemory(device_, page.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
            release_page(page);
            return false;
        }
        page.mapped = static_cast<std::uint8_t *>(mapped);
        page.capacity = capacity;
        page.coherent = (memoryProperties_.memoryTypes[type].propertyFlags & coherent) != 0;
        return true;
    }
    bool stage_bytes(const std::vector<std::uint8_t> &data, VkBuffer &buffer, VkDeviceSize &offset) {
        if (!ensure_upload_command())
            return false;
        // Bound memory during asset loading even if no graph is submitted.
        if (frame().uploadBytes >= (64u << 20) &&
            (!submit_upload(true) || !ensure_upload_command()))
            return false;
        auto &pages = frame().pages;
        auto found = std::find_if(pages.begin(), pages.end(), [&](const auto &page) {
            return page.used <= page.capacity && data.size() <= page.capacity - page.used;
        });
        if (found == pages.end()) {
            UploadPage page;
            // Round reusable upload pages, not the copy. A changing instance
            // count must not force a new >1 MiB allocation for every tail.
            constexpr VkDeviceSize step = 1u << 20;
            const VkDeviceSize capacity = data.size() > StreamPool::maxStreamBytes ? data.size() :
                (data.size() + step - 1) & ~(step - 1);
            if (!create_page(capacity, page)) {
                lastError_ = "Vulkan upload staging page allocation failed";
                return false;
            }
            pages.push_back(page);
            found = std::prev(pages.end());
        }
        buffer = found->buffer;
        offset = found->used;
        std::memcpy(found->mapped + offset, data.data(), data.size());
        // 16 also satisfies transfer offsets for all supported texture formats.
        found->used = (offset + data.size() + 15u) & ~VkDeviceSize{15};
        frame().uploadBytes += found->used - offset;
        return true;
    }
    // Uploads and the last batch of each graph share a monotonically increasing
    // GPU timeline. No host wait is needed to overwrite a device-local buffer.
    bool submit_graphics_step(VkCommandBuffer command, VkFence fence,
                              VkCommandBuffer preceding = VK_NULL_HANDLE) {
        const VkCommandBuffer commands[]{preceding, command};
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = preceding ? 2u : (command ? 1u : 0u);
        submit.pCommandBuffers = preceding ? commands : &command;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const std::uint64_t signal = queueValue_ + 1;
        VkTimelineSemaphoreSubmitInfo timeline{};
        if (timelineSemaphoreSupported_) {
            timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            timeline.waitSemaphoreValueCount = submit.waitSemaphoreCount = queueValue_ ? 1u : 0u;
            timeline.pWaitSemaphoreValues = &queueValue_;
            timeline.signalSemaphoreValueCount = submit.signalSemaphoreCount = 1;
            timeline.pSignalSemaphoreValues = &signal;
            submit.pNext = &timeline;
            submit.pWaitSemaphores = submit.pSignalSemaphores = &queueTimeline_;
            submit.pWaitDstStageMask = &stage;
        }
        if ((fence && vkResetFences(device_, 1, &fence) != VK_SUCCESS) ||
            vkQueueSubmit(graphicsQueue_, 1, &submit, fence) != VK_SUCCESS)
            return device_failure("Vulkan ordered graphics submission failed");
        if (timelineSemaphoreSupported_)
            queueValue_ = signal;
        return true;
    }
    bool submit_upload(bool synchronous) {
        if (!uploadCommand_)
            return true;
        const auto command = std::exchange(uploadCommand_, VK_NULL_HANDLE);
        if (vkEndCommandBuffer(command) != VK_SUCCESS)
            return device_failure("Vulkan upload command buffer finalization failed");
        if (!submit_graphics_step(command, synchronous ? uploadFence_ : VK_NULL_HANDLE))
            return false;
        frame().uploadsPending = !synchronous;
        if (!synchronous)
            return true;
        if (vkWaitForFences(device_, 1, &uploadFence_, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
            return device_failure("Vulkan upload fence wait failed");
        return reset_uploads(frame());
    }
    // Updates before begin_graph are recorded too. begin_frame, readback,
    // resize and wait_idle flush them before any resource can be consumed.
    void begin_upload_batch() override {
        prepare_frame_slot();
    }
    bool flush_upload_batch() override {
        return capabilities_.deviceState == RenderDeviceState::Ready &&
               submit_upload(!timelineSemaphoreSupported_);
    }
    static VkImageLayout layout_of(ResourceUsage usage) {
        if (usage == ResourceUsage::ShaderRead)
            return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (usage == ResourceUsage::ShaderWrite || usage == ResourceUsage::StorageRead ||
            usage == ResourceUsage::StorageWrite)
            return VK_IMAGE_LAYOUT_GENERAL;
        if (is_color_attachment_usage(usage))
            return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        if (usage == ResourceUsage::DepthStencil)
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        if (usage == ResourceUsage::CopyDestination)
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        if (usage == ResourceUsage::CopySource)
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (usage == ResourceUsage::Present)
            return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        return VK_IMAGE_LAYOUT_GENERAL;
    }
    static VkAccessFlags access_of(ResourceUsage usage) {
        if (usage == ResourceUsage::ShaderRead || usage == ResourceUsage::StorageRead)
            return VK_ACCESS_SHADER_READ_BIT;
        if (usage == ResourceUsage::ShaderWrite || usage == ResourceUsage::StorageWrite)
            return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        if (is_color_attachment_usage(usage))
            return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        if (usage == ResourceUsage::DepthStencil)
            return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        if (usage == ResourceUsage::CopySource)
            return VK_ACCESS_TRANSFER_READ_BIT;
        if (usage == ResourceUsage::CopyDestination)
            return VK_ACCESS_TRANSFER_WRITE_BIT;
        if (usage == ResourceUsage::Present)
            return VK_ACCESS_MEMORY_READ_BIT;
        return 0;
    }
    static VkPipelineStageFlags stage_of(ResourceUsage usage) {
        if (usage == ResourceUsage::ShaderRead || usage == ResourceUsage::ShaderWrite ||
            usage == ResourceUsage::StorageRead || usage == ResourceUsage::StorageWrite) {
            return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        if (is_color_attachment_usage(usage))
            return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        if (usage == ResourceUsage::DepthStencil)
            return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        if (usage == ResourceUsage::CopySource || usage == ResourceUsage::CopyDestination)
            return VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (usage == ResourceUsage::Present)
            return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    }
    VkPipelineStageFlags queue_stage_mask(ResourceUsage usage) const {
        const auto stages = stage_of(usage);
        if (activeQueue_ == graphicsQueue_)
            return stages;
        if (activeQueueKind_ == RenderQueue::Copy && copyFamily_ != computeFamily_)
            return VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (activeQueueKind_ == RenderQueue::Compute || activeQueueKind_ == RenderQueue::Copy) {
            if (stages == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            if (stages == VK_PIPELINE_STAGE_TRANSFER_BIT)
                return VK_PIPELINE_STAGE_TRANSFER_BIT;
            return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        return stages;
    }
    VkPipelineStageFlags queue_buffer_stage_mask(ResourceUsage usage) const {
        const auto stages = buffer_stage_of(usage);
        if (activeQueue_ == graphicsQueue_)
            return stages;
        if (activeQueueKind_ == RenderQueue::Copy && copyFamily_ != computeFamily_)
            return VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (activeQueueKind_ == RenderQueue::Compute || activeQueueKind_ == RenderQueue::Copy) {
            if (stages == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT ||
                stages == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) {
                return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            }
            return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        return stages;
    }
    static VkAccessFlags buffer_access_of(ResourceUsage usage) {
        if (usage == ResourceUsage::VertexBuffer)
            return VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
        if (usage == ResourceUsage::IndexBuffer)
            return VK_ACCESS_INDEX_READ_BIT;
        if (usage == ResourceUsage::UniformBuffer)
            return VK_ACCESS_UNIFORM_READ_BIT;
        if (usage == ResourceUsage::IndirectArguments)
            return VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        return access_of(usage);
    }
    static VkPipelineStageFlags buffer_stage_of(ResourceUsage usage) {
        if (usage == ResourceUsage::VertexBuffer)
            return VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        if (usage == ResourceUsage::IndexBuffer)
            return VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        if (usage == ResourceUsage::UniformBuffer)
            return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        if (usage == ResourceUsage::IndirectArguments)
            return VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        return stage_of(usage);
    }
    static VkDescriptorType descriptor_type_of(DescriptorType type) {
        if (type == DescriptorType::UniformBuffer)
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (type == DescriptorType::StorageBuffer || type == DescriptorType::StructuredBuffer)
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (type == DescriptorType::Sampler)
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        if (type == DescriptorType::StorageTexture)
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    }
    bool create_bindless_layout() {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binding.descriptorCount = 4096;
        binding.stageFlags = VK_SHADER_STAGE_ALL;
        const VkDescriptorBindingFlags bindingFlags =
            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
            VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT |
            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{};
        flagsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
        flagsInfo.bindingCount = 1;
        flagsInfo.pBindingFlags = &bindingFlags;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        layoutInfo.bindingCount = 1;
        layoutInfo.pBindings = &binding;
        layoutInfo.pNext = &flagsInfo;
        return vkCreateDescriptorSetLayout(device_, &layoutInfo, nullptr, &bindlessLayout_) ==
               VK_SUCCESS;
    }
    void read_timestamps() {
        timestampFrame_ = frame().timestampFrame;
        stats_.gpuPassNanoseconds.clear();
        if (!frame().timestamps || frame().timestampCount < 2)
            return;
        std::array<std::uint64_t, 512> values;
        if (vkGetQueryPoolResults(device_, frame().timestamps, 0, frame().timestampCount,
                                  frame().timestampCount * sizeof(std::uint64_t), values.data(),
                                  sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return;
        stats_.gpuPassNanoseconds.reserve(frame().timestampCount / 2);
        for (std::uint32_t i = 0; i + 1 < frame().timestampCount; i += 2) {
            const auto ticks = values[i + 1] >= values[i] ? values[i + 1] - values[i] : 0;
            stats_.gpuPassNanoseconds.push_back(
                static_cast<std::uint64_t>(ticks * timestampPeriod_));
        }
    }
    bool transition_resource(ResourceHandle handle, ResourceUsage usage) override {
        if (!frameActive_ || activeCommandBuffer_ == VK_NULL_HANDLE) {
            lastError_ = "Vulkan resource transition command buffer is invalid";
            return false;
        }
        const auto it = resources_.find(handle.id);
        if (it == resources_.end() || it->second.kind != handle.kind) {
            lastError_ = "Vulkan resource transition handle is invalid";
            return false;
        }
        auto &resource = it->second;
        if (resource.rayOwner) {
            // The producer publishes writes to fragment reads before submission.
            // This read-only alias never owns a separate buffer state.
            if (usage == ResourceUsage::ShaderRead && activeQueue_ == graphicsQueue_)
                return true;
            lastError_ = "Vulkan ray buffer requires graphics shader reads";
            return false;
        }
        if (resource.buffer != VK_NULL_HANDLE) {
            auto &state = bufferUsages_.at(resource.buffer);
            const auto previous = state.usage;
            if (!record_ownership_transfer(handle, resource, previous, usage))
                return false;
            if (previous != usage || usage == ResourceUsage::StorageWrite ||
                usage == ResourceUsage::ShaderWrite) {
                if (renderPassActive_) {
                    vkCmdEndRenderPass(activeCommandBuffer_);
                    renderPassActive_ = false;
                    activeRenderPass_ = VK_NULL_HANDLE;
                }
                VkBufferMemoryBarrier barrier{};
                barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                // Concurrent buffers rely on graph semaphore waits between
                // queues and a timeline dependency across frames. A
                // compute-only queue cannot name a prior vertex-input access.
                const bool otherQueue = state.queue && state.queue != activeQueue_;
                VkPipelineStageFlags sourceStages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                if (!otherQueue)
                    sourceStages = queue_buffer_stage_mask(previous);
                const auto destinationStages = queue_buffer_stage_mask(usage);
                barrier.srcAccessMask = otherQueue ? 0u : buffer_access_of(previous);
                barrier.dstAccessMask = buffer_access_of(usage);
                barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.buffer = resource.buffer;
                barrier.offset = 0;
                barrier.size = VK_WHOLE_SIZE;
                vkCmdPipelineBarrier(activeCommandBuffer_, sourceStages, destinationStages, 0, 0,
                                     nullptr, 1, &barrier, 0, nullptr);
                ++stats_.barriers;
            }
            state = {usage, activeQueue_};
            resource.usage = usage;
            resource.ownerQueue = activeQueueKind_;
            resource.ownerBatch = currentBatchIndex_;
            return true;
        }
        if (resource.image != VK_NULL_HANDLE) {
            auto &state = imageUsages_[resource.image];
            const auto previous = state.usage;
            if (!record_ownership_transfer(handle, resource, previous, usage))
                return false;
            if (previous == usage && usage != ResourceUsage::StorageWrite &&
                usage != ResourceUsage::ShaderWrite) {
                state.queue = activeQueue_;
                resource.usage = usage;
                resource.ownerQueue = activeQueueKind_;
                resource.ownerBatch = currentBatchIndex_;
                return true;
            }
            if (renderPassActive_) {
                vkCmdEndRenderPass(activeCommandBuffer_);
                renderPassActive_ = false;
                activeRenderPass_ = VK_NULL_HANDLE;
            }
            VkImageMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.oldLayout = previous == ResourceUsage::Unknown ? VK_IMAGE_LAYOUT_UNDEFINED
                                                                   : layout_of(previous);
            barrier.newLayout = layout_of(usage);
            const bool otherQueue = state.queue && state.queue != activeQueue_;
            const VkPipelineStageFlags sourceStages =
                otherQueue ? VkPipelineStageFlags{VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT}
                           : queue_stage_mask(previous);
            barrier.srcAccessMask = otherQueue ? 0u : access_of(previous);
            barrier.dstAccessMask = access_of(usage);
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = resource.image;
            barrier.subresourceRange.aspectMask = image_aspect_mask(resource);
            barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
            barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
            vkCmdPipelineBarrier(activeCommandBuffer_, sourceStages,
                                 queue_stage_mask(usage), 0, 0, nullptr, 0, nullptr, 1, &barrier);
            ++stats_.barriers;
            state = {usage, activeQueue_};
            resource.usage = usage;
            resource.ownerQueue = activeQueueKind_;
            resource.ownerBatch = currentBatchIndex_;
            return true;
        }
        lastError_ = "Vulkan resource transition has no native image or buffer";
        return false;
    }
    VkFramebuffer cached_framebuffer(VkRenderPass pass, const VkImageView *views,
                                     std::uint32_t count, std::uint32_t width,
                                     std::uint32_t height) {
        auto &slot = frame();
        auto key = reinterpret_cast<std::uint64_t>(pass);
        for (std::uint32_t i = 0; i < count; ++i)
            key = key * 257ull + reinterpret_cast<std::uint64_t>(views[i]);
        const auto range = slot.framebuffers.equal_range(key);
        for (auto it = range.first; it != range.second; ++it) {
            auto &entry = it->second;
            if (entry.pass == pass && entry.width == width && entry.height == height &&
                entry.views.size() == count &&
                std::equal(entry.views.begin(), entry.views.end(), views)) {
                entry.generation = slot.generation;
                return entry.framebuffer;
            }
        }
        VkFramebufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        info.renderPass = pass;
        info.attachmentCount = count;
        info.pAttachments = views;
        info.width = width;
        info.height = height;
        info.layers = 1;
        VkFramebuffer framebuffer{};
        if (vkCreateFramebuffer(device_, &info, nullptr, &framebuffer) != VK_SUCCESS) {
            lastError_ = "Vulkan framebuffer creation failed";
            return VK_NULL_HANDLE;
        }
        slot.framebuffers.emplace(key, CachedFramebuffer{pass, framebuffer, {views, views + count},
                                                         width, height, slot.generation});
        return framebuffer;
    }
    void set_render_target(ResourceHandle target) override {
        if (!frameActive_ || !activeCommandBuffer_)
            return;
        if (renderPassActive_ && currentRenderTarget_ == target.id)
            return;
        const auto command = activeCommandBuffer_;
        if (renderPassActive_) {
            vkCmdEndRenderPass(command);
            renderPassActive_ = false;
            activeRenderPass_ = VK_NULL_HANDLE;
        }
        VkClearValue clear[2]{};
        clear[0].color = {{0.035f, 0.045f, 0.065f, 1.0f}};
        clear[1].depthStencil = {1.0f, 0};
        VkRenderPassBeginInfo renderPassBegin{};
        renderPassBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        renderPassBegin.renderPass = renderPass_;
        renderPassBegin.clearValueCount = 2;
        renderPassBegin.pClearValues = clear;
        if (target) {
            const auto it = resources_.find(target.id);
            if (it == resources_.end() || it->second.framebuffer == VK_NULL_HANDLE) {
                lastError_ = "Vulkan render target has no compatible framebuffer";
                return;
            }
            renderPassBegin.framebuffer = it->second.framebuffer;
            renderPassBegin.renderArea.extent = {it->second.width, it->second.height};
        } else {
            renderPassBegin.framebuffer = framebuffers_[imageIndex_];
            renderPassBegin.renderArea.extent = swapchainExtent_;
        }
        meshBindings_ = {};
        vkCmdBeginRenderPass(command, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
        const auto extent =
            target ? VkExtent2D{resources_[target.id].width, resources_[target.id].height}
                   : swapchainExtent_;
        VkViewport viewport{
            0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height),
            0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, extent};
        vkCmdSetViewport(command, 0, 1, &viewport);
        vkCmdSetScissor(command, 0, 1, &scissor);
        renderPassActive_ = true;
        activeRenderPass_ = renderPass_;
        currentRenderTarget_ = target.id;
        if (!target)
            set_editor_viewport(editorViewport_);
    }
    void set_render_targets(ResourceHandle color, ResourceHandle depth) override {
        set_render_targets(color, depth, true);
    }
    void set_render_targets(ResourceHandle color, ResourceHandle depth,
                            bool clearAttachments) override {
        if (!frameActive_ || !activeCommandBuffer_)
            return;
        const auto colorIt = resources_.find(color.id);
        const auto depthIt = resources_.find(depth.id);
        if (!color && depth && depthIt != resources_.end() &&
            depthIt->second.view != VK_NULL_HANDLE) {
            const auto renderPass = get_or_create_color_render_pass(
                {}, depthIt->second.format, depthIt->second.samples, clearAttachments);
            if (renderPass == VK_NULL_HANDLE) {
                lastError_ = "Vulkan depth-only render pass creation failed";
                return;
            }
            const auto framebuffer = cached_framebuffer(renderPass, &depthIt->second.view, 1,
                                                        depthIt->second.width, depthIt->second.height);
            if (framebuffer) {
                if (renderPassActive_)
                    vkCmdEndRenderPass(activeCommandBuffer_);
                renderPassActive_ = false;
                activeRenderPass_ = VK_NULL_HANDLE;
                VkClearValue clear{};
                clear.depthStencil = {1.0f, 0};
                VkRenderPassBeginInfo begin{};
                begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                begin.renderPass = renderPass;
                begin.framebuffer = framebuffer;
                begin.renderArea.extent = {depthIt->second.width, depthIt->second.height};
                begin.clearValueCount = clearAttachments ? 1u : 0u;
                begin.pClearValues = clearAttachments ? &clear : nullptr;
                meshBindings_ = {};
                vkCmdBeginRenderPass(activeCommandBuffer_, &begin, VK_SUBPASS_CONTENTS_INLINE);
                VkViewport viewport{0.0f,
                                    0.0f,
                                    static_cast<float>(depthIt->second.width),
                                    static_cast<float>(depthIt->second.height),
                                    0.0f,
                                    1.0f};
                VkRect2D scissor{{0, 0}, {depthIt->second.width, depthIt->second.height}};
                vkCmdSetViewport(activeCommandBuffer_, 0, 1, &viewport);
                vkCmdSetScissor(activeCommandBuffer_, 0, 1, &scissor);
                renderPassActive_ = true;
                activeRenderPass_ = begin.renderPass;
                currentRenderTarget_ = depth.id;
            }
            return;
        }
        if (color && depth && colorIt != resources_.end() && depthIt != resources_.end()) {
            if (colorIt->second.view == VK_NULL_HANDLE || depthIt->second.view == VK_NULL_HANDLE) {
                lastError_ = "Vulkan color/depth target has no image view";
                return;
            }
            if (colorIt->second.samples != depthIt->second.samples ||
                colorIt->second.width != depthIt->second.width ||
                colorIt->second.height != depthIt->second.height) {
                lastError_ =
                    "Vulkan color/depth targets must have matching extent and sample count";
                return;
            }
            const auto renderPass =
                get_or_create_color_render_pass({colorIt->second.format}, depthIt->second.format,
                                                colorIt->second.samples, clearAttachments);
            if (renderPass == VK_NULL_HANDLE) {
                lastError_ = "Vulkan color/depth render pass creation failed";
                return;
            }
            const VkImageView attachments[] = {colorIt->second.view, depthIt->second.view};
            const auto framebuffer = cached_framebuffer(renderPass, attachments, 2,
                                                        colorIt->second.width, colorIt->second.height);
            if (framebuffer) {
                if (renderPassActive_)
                    vkCmdEndRenderPass(activeCommandBuffer_);
                renderPassActive_ = false;
                activeRenderPass_ = VK_NULL_HANDLE;
                VkClearValue clear[2]{};
                clear[0].color = {{0, 0, 0, 1}};
                clear[1].depthStencil = {1.0f, 0};
                VkRenderPassBeginInfo begin{};
                begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                begin.renderPass = renderPass;
                begin.framebuffer = framebuffer;
                begin.renderArea.extent = {colorIt->second.width, colorIt->second.height};
                begin.clearValueCount = clearAttachments ? 2u : 0u;
                begin.pClearValues = clearAttachments ? clear : nullptr;
                meshBindings_ = {};
                vkCmdBeginRenderPass(activeCommandBuffer_, &begin, VK_SUBPASS_CONTENTS_INLINE);
                VkViewport viewport{0.0f,
                                    0.0f,
                                    static_cast<float>(colorIt->second.width),
                                    static_cast<float>(colorIt->second.height),
                                    0.0f,
                                    1.0f};
                VkRect2D scissor{{0, 0}, {colorIt->second.width, colorIt->second.height}};
                vkCmdSetViewport(activeCommandBuffer_, 0, 1, &viewport);
                vkCmdSetScissor(activeCommandBuffer_, 0, 1, &scissor);
                renderPassActive_ = true;
                activeRenderPass_ = begin.renderPass;
                currentRenderTarget_ = color.id;
            }
            return;
        }
        set_render_target(color);
    }
    void set_render_targets(const std::vector<ResourceHandle> &colors, ResourceHandle depth,
                            bool clearAttachments) override {
        if (!frameActive_ || activeCommandBuffer_ == VK_NULL_HANDLE)
            return;
        const auto singleColor =
            colors.size() == 1 ? resources_.find(colors.front().id) : resources_.end();
        const bool useDynamicSingleColor = singleColor != resources_.end() &&
                                           singleColor->second.view != VK_NULL_HANDLE &&
                                           singleColor->second.framebuffer == VK_NULL_HANDLE;
        if (colors.empty() || (colors.size() == 1 && !useDynamicSingleColor)) {
            set_render_targets(colors.empty() ? ResourceHandle{} : colors.front(), depth,
                               clearAttachments);
            return;
        }
        auto &colorResources = colorResources_;
        auto &attachments = attachmentViews_;
        auto &formats = attachmentFormats_;
        colorResources.clear();
        attachments.clear();
        formats.clear();
        for (const auto handle : colors) {
            const auto it = resources_.find(handle.id);
            if (it == resources_.end() || it->second.view == VK_NULL_HANDLE) {
                lastError_ = "Vulkan color attachment handle or image view is invalid";
                return;
            }
            colorResources.push_back(&it->second);
            attachments.push_back(it->second.view);
            formats.push_back(it->second.format);
        }
        ResourceRecord *depthResource = nullptr;
        if (depth) {
            const auto it = resources_.find(depth.id);
            if (it == resources_.end() || it->second.view == VK_NULL_HANDLE) {
                lastError_ = "Vulkan depth attachment handle or image view is invalid";
                return;
            }
            depthResource = &it->second;
            attachments.push_back(it->second.view);
        }
        if (formats.empty() && !depthResource) {
            set_render_target({});
            return;
        }
        const auto samples =
            colorResources.empty() ? depthResource->samples : colorResources.front()->samples;
        const auto width =
            colorResources.empty() ? depthResource->width : colorResources.front()->width;
        const auto height =
            colorResources.empty() ? depthResource->height : colorResources.front()->height;
        for (const auto *resource : colorResources) {
            if (resource->samples != samples || resource->width != width ||
                resource->height != height) {
                lastError_ = "Vulkan color attachments must have matching extent and sample count";
                return;
            }
        }
        if (depthResource && (depthResource->samples != samples || depthResource->width != width ||
                              depthResource->height != height)) {
            lastError_ = "Vulkan depth attachment must match color extent and sample count";
            return;
        }
        const auto renderPass = get_or_create_color_render_pass(
            formats, depthResource ? depthResource->format : VK_FORMAT_UNDEFINED, samples,
            clearAttachments);
        if (renderPass == VK_NULL_HANDLE)
            return;
        const auto framebuffer = cached_framebuffer(renderPass, attachments.data(),
                                                    static_cast<std::uint32_t>(attachments.size()),
                                                    width, height);
        if (!framebuffer)
            return;
        if (renderPassActive_)
            vkCmdEndRenderPass(activeCommandBuffer_);
        renderPassActive_ = false;
        auto &clears = clearValues_;
        clears.resize(attachments.size());
        for (std::size_t index = 0; index < colorResources.size(); ++index)
            clears[index].color = {{0, 0, 0, 1}};
        if (depthResource)
            clears.back().depthStencil = {1.0f, 0};
        VkRenderPassBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        begin.renderPass = renderPass;
        begin.framebuffer = framebuffer;
        begin.renderArea.extent = {width, height};
        begin.clearValueCount = clearAttachments ? static_cast<std::uint32_t>(clears.size()) : 0u;
        begin.pClearValues = clearAttachments ? clears.data() : nullptr;
        meshBindings_ = {};
        vkCmdBeginRenderPass(activeCommandBuffer_, &begin, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height),
                            0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {width, height}};
        vkCmdSetViewport(activeCommandBuffer_, 0, 1, &viewport);
        vkCmdSetScissor(activeCommandBuffer_, 0, 1, &scissor);
        renderPassActive_ = true;
        activeRenderPass_ = renderPass;
        currentRenderTarget_ = colors.empty() ? depth.id : colors.front().id;
    }
    bool clear_render_attachments(const std::vector<ResourceHandle> &colors, ResourceHandle depth,
                                  bool clearColors, bool clearDepth) override {
        if (!renderPassActive_)
            return false;
        std::vector<VkClearAttachment> attachments;
        if (clearColors)
            for (std::size_t index = 0; index < colors.size(); ++index) {
                VkClearAttachment clear{};
                clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                clear.colorAttachment = static_cast<std::uint32_t>(index);
                clear.clearValue.color = {{0, 0, 0, 1}};
                attachments.push_back(clear);
            }
        if (clearDepth && depth) {
            VkClearAttachment clear{};
            clear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            const auto found = resources_.find(depth.id);
            if (found == resources_.end())
                return false;
            if (found->second.format == depthStencilFormat_)
                clear.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            clear.clearValue.depthStencil = {1, 0};
            attachments.push_back(clear);
        }
        const auto target = resources_.find(colors.empty() ? depth.id : colors.front().id);
        if (target == resources_.end())
            return false;
        VkClearRect rectangle{{{0, 0}, {target->second.width, target->second.height}}, 0, 1};
        if (!attachments.empty())
            vkCmdClearAttachments(recording_command(),
                                  static_cast<std::uint32_t>(attachments.size()),
                                  attachments.data(), 1, &rectangle);
        return true;
    }
    void set_viewport(float x, float y, float width, float height, float minDepth,
                      float maxDepth) override {
        if (!frameActive_ || activeCommandBuffer_ == VK_NULL_HANDLE)
            return;
        VkViewport viewport{x, y, width, height, minDepth, maxDepth};
        VkRect2D scissor{{static_cast<int32_t>(std::floor(x)), static_cast<int32_t>(std::floor(y))},
                         {static_cast<std::uint32_t>(std::max(0.0f, std::ceil(width))),
                          static_cast<std::uint32_t>(std::max(0.0f, std::ceil(height)))}};
        vkCmdSetViewport(activeCommandBuffer_, 0, 1, &viewport);
        vkCmdSetScissor(activeCommandBuffer_, 0, 1, &scissor);
    }
    bool set_editor_viewport(const EditorViewportSeam &seam) override {
        if (seam.enabled &&
            (!seam.viewport.valid() || (seam.scissor.width != 0 && !seam.scissor.valid()))) {
            lastError_ = "Vulkan editor viewport or scissor is invalid";
            return false;
        }
        editorViewport_ = seam;
        if (frameActive_ && activeCommandBuffer_ && currentRenderTarget_ == 0) {
            const auto viewport =
                seam.enabled ? seam.viewport
                             : EditorViewportRect{0, 0, static_cast<float>(swapchainExtent_.width),
                                                  static_cast<float>(swapchainExtent_.height)};
            set_viewport(viewport.x, viewport.y, viewport.width, viewport.height, 0, 1);
            const auto clip = seam.enabled && seam.scissor.valid() ? seam.scissor : viewport;
            const auto x = static_cast<int32_t>(std::max(0.0f, std::floor(clip.x))),
                       y = static_cast<int32_t>(std::max(0.0f, std::floor(clip.y)));
            const VkRect2D rect{{x, y},
                                {static_cast<std::uint32_t>(std::max(
                                     0.0f, std::min(static_cast<float>(swapchainExtent_.width),
                                                    std::ceil(clip.x + clip.width)) -
                                               x)),
                                 static_cast<std::uint32_t>(std::max(
                                     0.0f, std::min(static_cast<float>(swapchainExtent_.height),
                                                    std::ceil(clip.y + clip.height)) -
                                               y))}};
            vkCmdSetScissor(activeCommandBuffer_, 0, 1, &rect);
        }
        return true;
    }
    void begin_frame() override {
        ++stats_.frames;
        if (!prepare_frame_slot() || !flush_upload_batch())
            return;
        // Transients have all been acquired and the slot fence is complete.
        // Discard unmatched sizes so an old scene cannot fill the stream pool.
        frame().spareStreams.clear([this](auto &stream) { release_resource(stream); });
        transientTextures_.begin_frame(
            [this](auto &old) { frame().resources.push_back(std::move(old)); });
        batchSignals_.clear();
        imageAcquired_ = false;
        timestampCursor_ = 0;
        timestampEnd_ = 0;
        frameActive_ = true;
        activeCommandBuffer_ = VK_NULL_HANDLE;
        currentBatchIndex_ = 0;
        swapchainPrepared_ = false;
        currentBatchWaitsForAcquire_ = false;
        currentRenderTarget_ = 0;
    }
    bool begin_queue(RenderQueue queue) override {
        return begin_queue(queue, currentBatchIndex_, {});
    }
    bool begin_queue(RenderQueue queue, std::uint32_t batchIndex,
                     const std::vector<std::uint32_t> &waitBatches) override {
        if (!frameActive_ || device_ == VK_NULL_HANDLE)
            return false;
        if (activeCommandBuffer_ != VK_NULL_HANDLE)
            return false;
        currentBatchIndex_ = batchIndex;
        currentWaitBatches_ = waitBatches;
        for (const auto waitBatch : currentWaitBatches_) {
            const bool isPendingProducer =
                pendingCommandBuffer_ != VK_NULL_HANDLE && waitBatch == pendingBatchIndex_;
            if (!isPendingProducer &&
                (waitBatch >= batchSignals_.size() || batchSignals_[waitBatch] == VK_NULL_HANDLE)) {
                lastError_ = "Vulkan queue batch wait references an unsignaled batch";
                return false;
            }
        }
        const auto pool = pool_for(queue);
        if (pool == VK_NULL_HANDLE)
            return false;
        const auto command = next_command(pool);
        if (!command)
            return false;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(command, &begin) != VK_SUCCESS)
            return false;
        // Compute-only, copy-only and fully culled graphs never acquire WSI
        // images. Acquire only after a graphics command buffer is available.
        const bool acquire = queue == RenderQueue::Graphics && !swapchainPrepared_ &&
                             swapchain_ != VK_NULL_HANDLE;
        if (acquire) {
            const auto result = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX,
                                                      frame().acquired, VK_NULL_HANDLE, &imageIndex_);
            if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
                lastError_ =
                    "Vulkan acquire failed result=" + std::to_string(static_cast<int>(result));
                capabilities_.deviceState = result == VK_ERROR_DEVICE_LOST
                                                ? RenderDeviceState::Lost
                                                : RenderDeviceState::NeedsResize;
                return false;
            }
            imageAcquired_ = true;
        }
        activeCommandBuffer_ = command;
        // A pooled command handle may be identical to last frame's handle.
        // Binding state starts empty on every recording, on every queue.
        meshBindings_ = {};
        activeQueue_ = queue_for(queue);
        activeQueueKind_ = queue;
        currentBatchWaitsForAcquire_ = acquire;
        timestampEnd_ = timestampCursor_;
        if (acquire) {
            VkImageMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.srcAccessMask = 0;
            barrier.dstAccessMask =
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.oldLayout = swapchainInitialized_[imageIndex_] ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                                                                   : VK_IMAGE_LAYOUT_UNDEFINED;
            barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            barrier.image = swapchainImages_[imageIndex_];
            barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            barrier.subresourceRange.levelCount = 1;
            barrier.subresourceRange.layerCount = 1;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &barrier);
            swapchainPrepared_ = true;
            swapchainInitialized_[imageIndex_] = true;
        }
        return true;
    }
    bool end_queue(RenderQueue queue, std::uint32_t batchIndex, bool lastBatch,
                   bool present) override {
        if (activeCommandBuffer_ == VK_NULL_HANDLE || activeQueue_ == VK_NULL_HANDLE)
            return false;
        if (renderPassActive_) {
            vkCmdEndRenderPass(activeCommandBuffer_);
            renderPassActive_ = false;
            activeRenderPass_ = VK_NULL_HANDLE;
            currentRenderTarget_ = 0;
        }
        const bool willPresent =
            present && imageAcquired_ && activeQueueKind_ == RenderQueue::Graphics;
        if (willPresent) {
            VkImageMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.dstAccessMask = 0;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            barrier.image = swapchainImages_[imageIndex_];
            barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            barrier.subresourceRange.levelCount = 1;
            barrier.subresourceRange.layerCount = 1;
            vkCmdPipelineBarrier(
                activeCommandBuffer_, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }
        if (!lastBatch && !present) {
            if (!finalize_pending_queue_batch())
                return false;
            pendingCommandBuffer_ = activeCommandBuffer_;
            pendingQueue_ = activeQueue_;
            pendingCommandPool_ = pool_for(activeQueueKind_);
            pendingQueueKind_ = activeQueueKind_;
            pendingBatchIndex_ = batchIndex;
            pendingWaitBatches_ = currentWaitBatches_;
            // A later independent queue may be the first reader of uploaded
            // data. All batches can wait on this same timeline value.
            pendingBatchUploadWaitValue_ = queueValue_;
            pendingBatchWaitsForAcquire_ = currentBatchWaitsForAcquire_;
            activeCommandBuffer_ = VK_NULL_HANDLE;
            activeQueue_ = VK_NULL_HANDLE;
            currentBatchWaitsForAcquire_ = false;
            (void)queue;
            return capabilities_.deviceState == RenderDeviceState::Ready;
        }
        if (!finalize_pending_queue_batch())
            return false;
        const bool submitted = submit_batch(activeCommandBuffer_, activeQueue_, batchIndex,
                                            currentWaitBatches_, currentBatchWaitsForAcquire_,
                                            queueValue_, lastBatch, willPresent);
        activeCommandBuffer_ = VK_NULL_HANDLE;
        activeQueue_ = VK_NULL_HANDLE;
        currentBatchWaitsForAcquire_ = false;
        if (!submitted)
            return false;
        if (willPresent) {
            if (swapchainReadbackSupported_)
                capture_ui_surface(swapchainImages_[imageIndex_], swapchainFormat_,
                                   swapchainExtent_, 0);
            VkPresentInfoKHR present{};
            present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            present.waitSemaphoreCount = 1;
            present.pWaitSemaphores = &presentSemaphores_[imageIndex_];
            present.swapchainCount = 1;
            present.pSwapchains = &swapchain_;
            present.pImageIndices = &imageIndex_;
            const auto result = vkQueuePresentKHR(presentQueue_, &present);
            imageAcquired_ = false;
            if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
                lastError_ =
                    "Vulkan present failed result=" + std::to_string(static_cast<int>(result));
                capabilities_.deviceState = result == VK_ERROR_DEVICE_LOST
                                                ? RenderDeviceState::Lost
                                                : RenderDeviceState::NeedsResize;
            }
        }
        (void)queue;
        return capabilities_.deviceState == RenderDeviceState::Ready;
    }
    void execute(const RenderPassContext &) override {
        ++stats_.passes;
    }
    void prepare_pass_timestamps(std::size_t passCount) override {
        if (!frame().timestamps || !activeCommandBuffer_ || activeQueueKind_ == RenderQueue::Copy)
            return;
        // Independent batches may execute concurrently. Reset only the slots
        // written by this command buffer, before opening its first render pass.
        const auto pairs = std::min<std::size_t>(passCount, (512 - timestampCursor_) / 2);
        if (pairs) {
            timestampEnd_ = timestampCursor_ + static_cast<std::uint32_t>(pairs * 2);
            vkCmdResetQueryPool(activeCommandBuffer_, frame().timestamps, timestampCursor_,
                                timestampEnd_ - timestampCursor_);
        }
    }
    void begin_pass() override {
        meshBindings_ = {};
        if (frameActive_ && timestampCursor_ + 1 < timestampEnd_) {
            vkCmdWriteTimestamp(recording_command(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                frame().timestamps, timestampCursor_++);
        }
    }
    void end_pass() override {
        if (frameActive_ && timestampCursor_ < timestampEnd_) {
            vkCmdWriteTimestamp(recording_command(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                frame().timestamps, timestampCursor_++);
        }
    }
    void set_debug_name(ResourceHandle handle, std::string_view name) override {
        if (!setDebugUtilsObjectName_ || device_ == VK_NULL_HANDLE)
            return;
        const auto resource = resources_.find(handle.id);
        if (resource == resources_.end())
            return;
        VkObjectType objectType = VK_OBJECT_TYPE_UNKNOWN;
        std::uint64_t objectHandle = 0;
        if (resource->second.buffer != VK_NULL_HANDLE) {
            objectType = VK_OBJECT_TYPE_BUFFER;
            objectHandle = reinterpret_cast<std::uint64_t>(resource->second.buffer);
        } else if (resource->second.image != VK_NULL_HANDLE) {
            objectType = VK_OBJECT_TYPE_IMAGE;
            objectHandle = reinterpret_cast<std::uint64_t>(resource->second.image);
        } else if (resource->second.shader != VK_NULL_HANDLE) {
            objectType = VK_OBJECT_TYPE_SHADER_MODULE;
            objectHandle = reinterpret_cast<std::uint64_t>(resource->second.shader);
        } else if (resource->second.graphicsPipeline != VK_NULL_HANDLE) {
            objectType = VK_OBJECT_TYPE_PIPELINE;
            objectHandle = reinterpret_cast<std::uint64_t>(resource->second.graphicsPipeline);
        }
        if (objectType == VK_OBJECT_TYPE_UNKNOWN)
            return;
        VkDebugUtilsObjectNameInfoEXT info{};
        info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
        info.objectType = objectType;
        info.objectHandle = objectHandle;
        const std::string label(name);
        info.pObjectName = label.c_str();
        setDebugUtilsObjectName_(device_, &info);
    }
    void begin_debug_label(std::string_view name) override {
        ++stats_.debugMarkers;
        if (!cmdBeginDebugUtilsLabel_ || recording_command() == VK_NULL_HANDLE)
            return;
        VkDebugUtilsLabelEXT label{};
        label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
        const auto &stored = debugLabelStorage_.emplace_back(name);
        label.pLabelName = stored.c_str();
        label.color[0] = 0.2f;
        label.color[1] = 0.6f;
        label.color[2] = 1.0f;
        label.color[3] = 1.0f;
        cmdBeginDebugUtilsLabel_(recording_command(), &label);
    }
    void end_debug_label() override {
        if (cmdEndDebugUtilsLabel_ && recording_command() != VK_NULL_HANDLE)
            cmdEndDebugUtilsLabel_(recording_command());
        if (!debugLabelStorage_.empty())
            debugLabelStorage_.pop_back();
    }
    bool create_graphics_layout(ResourceRecord &record, const ResourceRecord &vertex,
                                const ResourceRecord &fragment) {
        std::vector<ShaderBinding> mergedShaderBindings;
        if (!merge_shader_bindings(vertex.shaderBindings, mergedShaderBindings,
                                   lastError_) ||
            !merge_shader_bindings(fragment.shaderBindings, mergedShaderBindings,
                                   lastError_))
            return false;
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        std::vector<std::vector<VkDescriptorSetLayoutBinding>> bindingsBySpace;
        record.shaderBindings = mergedShaderBindings;
        record.dynamicObjectBinding = false;
        const bool usesBindlessSet =
            descriptorIndexingEnabled_ &&
            std::any_of(
                mergedShaderBindings.begin(), mergedShaderBindings.end(),
                [](const auto &binding) { return binding.space == 0 && binding.unbounded; });
        const auto ensureSpace = [&bindingsBySpace](std::uint32_t space) {
            if (space >= 16)
                return false;
            if (bindingsBySpace.size() <= space)
                bindingsBySpace.resize(space + 1);
            return true;
        };
        const auto addDescriptorBinding = [&](std::uint32_t space, std::uint32_t slot,
                                              VkDescriptorType type, std::uint32_t count = 1,
                                              bool unbounded = false) {
            if (!ensureSpace(space))
                return;
            // ObjectFrame is the sole dynamic range in a graphics layout.
            // Keep arrays, compute layouts and bindless sets unchanged.
            if (capabilities_.supportsUniformBufferRanges && space == 0 && slot == 3 &&
                type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && count == 1 && !unbounded) {
                type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                record.dynamicObjectBinding = true;
            }
            auto &descriptorBindings = bindingsBySpace[space];
            const auto existing =
                std::find_if(descriptorBindings.begin(), descriptorBindings.end(),
                             [slot](const auto &binding) { return binding.binding == slot; });
            if (existing != descriptorBindings.end()) {
                if (existing->descriptorType != type ||
                    existing->descriptorCount != (unbounded ? 1024u : count))
                    lastError_ = "Vulkan descriptor layout conflict";
                return;
            }
            VkDescriptorSetLayoutBinding layoutBinding{};
            layoutBinding.binding = slot;
            layoutBinding.descriptorCount = unbounded ? 1024u : count;
            layoutBinding.stageFlags = VK_SHADER_STAGE_ALL;
            layoutBinding.descriptorType = type;
            descriptorBindings.push_back(layoutBinding);
        };
        for (const auto shaderId : {record.pipeline.vertexShader, record.pipeline.fragmentShader}) {
            const auto shader = resources_.find(shaderId);
            if (shader == resources_.end())
                continue;
            for (const auto &reflected : shader->second.shaderBindings) {
                if (usesBindlessSet && reflected.space == 0)
                    continue;
                const auto type =
                    reflected.type == "texture"
                        ? (reflected.separateImage ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                   : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
                        : (reflected.type == "storage_texture"
                               ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                               : (reflected.type == "sampler"
                                      ? VK_DESCRIPTOR_TYPE_SAMPLER
                                      : (reflected.type == "uniform_buffer"
                                             ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                             : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)));
                addDescriptorBinding(reflected.space, reflected.slot, type, reflected.count,
                                     reflected.unbounded);
            }
        }
        record.descriptorLayouts.clear();
        const auto setCount =
            std::max<std::size_t>(bindingsBySpace.size(), usesBindlessSet ? 1u : 0u);
        record.descriptorLayouts.reserve(setCount);
        for (std::size_t set = 0; set < setCount; ++set) {
            if (usesBindlessSet && set == 0) {
                record.descriptorLayouts.push_back(bindlessLayout_);
                continue;
            }
            const auto &descriptorBindings = set < bindingsBySpace.size()
                                                 ? bindingsBySpace[set]
                                                 : std::vector<VkDescriptorSetLayoutBinding>{};
            VkDescriptorSetLayoutCreateInfo descriptorInfo{};
            descriptorInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            descriptorInfo.bindingCount = static_cast<std::uint32_t>(descriptorBindings.size());
            descriptorInfo.pBindings = descriptorBindings.data();
            VkDescriptorSetLayout layout = VK_NULL_HANDLE;
            if (vkCreateDescriptorSetLayout(device_, &descriptorInfo, nullptr, &layout) !=
                VK_SUCCESS)
                return false;
            record.descriptorLayouts.push_back(layout);
        }
        layoutInfo.setLayoutCount = static_cast<std::uint32_t>(record.descriptorLayouts.size());
        layoutInfo.pSetLayouts = record.descriptorLayouts.data();
        if (vkCreatePipelineLayout(device_, &layoutInfo, nullptr, &record.pipelineLayout) !=
            VK_SUCCESS)
            return false;
        return true;
    }
    bool ensure_pipeline(ResourceRecord &record) {
        if (record.computePipeline != VK_NULL_HANDLE)
            return true;
        const auto activePass =
            activeRenderPass_ != VK_NULL_HANDLE ? activeRenderPass_ : renderPass_;
        const auto target = resources_.find(currentRenderTarget_);
        const bool dynamicDepthOnlyPass = activeRenderPass_ != VK_NULL_HANDLE &&
                                          activeRenderPass_ != renderPass_ &&
                                          target != resources_.end() && target->second.depthStencil;
        const bool depthOnlyPass = activePass == depthOnlyRenderPass_ ||
                                   activePass == depthOnlyLoadRenderPass_ || dynamicDepthOnlyPass;
        // Attachment compatibility affects the graphics PSO, while descriptor
        // and pipeline layouts are determined solely by these same shaders.
        for (const auto &variant : record.graphicsVariants) {
            if (variant.depthOnly != depthOnlyPass)
                continue;
            if (variant.pass != activePass) {
                const auto a = renderPassCompatibility_.find(variant.pass);
                const auto b = renderPassCompatibility_.find(activePass);
                if (a == renderPassCompatibility_.end() || b == renderPassCompatibility_.end() ||
                    a->second != b->second)
                    continue;
            }
            record.graphicsPipeline = variant.pipeline;
            return true;
        }
        if (!record.pipeline.computeShader && !activePass)
            return false;
        if (record.pipeline.computeShader != 0) {
            const auto compute = resources_.find(record.pipeline.computeShader);
            if (compute == resources_.end() || compute->second.shader == VK_NULL_HANDLE)
                return false;
            if (!validate_backend_shader_layout(compute->second.shaderBindings, lastError_))
                return false;
            record.shaderBindings = compute->second.shaderBindings;
            const bool usesBindlessSet =
                descriptorIndexingEnabled_ &&
                std::any_of(
                    compute->second.shaderBindings.begin(), compute->second.shaderBindings.end(),
                    [](const auto &binding) { return binding.space == 0 && binding.unbounded; });
            std::vector<std::vector<VkDescriptorSetLayoutBinding>> bindingsBySpace;
            const auto addDescriptorBinding = [&](std::uint32_t space, std::uint32_t slot,
                                                  VkDescriptorType type, std::uint32_t count = 1,
                                                  bool unbounded = false) {
                if (space >= 16)
                    return false;
                if (bindingsBySpace.size() <= space)
                    bindingsBySpace.resize(space + 1);
                auto &descriptorBindings = bindingsBySpace[space];
                const auto existing =
                    std::find_if(descriptorBindings.begin(), descriptorBindings.end(),
                                 [slot](const auto &b) { return b.binding == slot; });
                if (existing != descriptorBindings.end())
                    return existing->descriptorType == type &&
                           existing->descriptorCount == (unbounded ? 1024u : count);
                VkDescriptorSetLayoutBinding binding{};
                binding.binding = slot;
                binding.descriptorCount = unbounded ? 1024u : count;
                binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                binding.descriptorType = type;
                descriptorBindings.push_back(binding);
                return true;
            };
            for (const auto &reflected : compute->second.shaderBindings) {
                const auto type =
                    reflected.type == "texture"
                        ? (reflected.separateImage ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                   : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
                        : (reflected.type == "storage_texture"
                               ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                               : (reflected.type == "sampler"
                                      ? VK_DESCRIPTOR_TYPE_SAMPLER
                                      : (reflected.type == "uniform_buffer"
                                             ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                             : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)));
                if (!addDescriptorBinding(reflected.space, reflected.slot, type, reflected.count,
                                          reflected.unbounded))
                    return false;
            }
            record.descriptorLayouts.clear();
            const auto setCount =
                std::max<std::size_t>(bindingsBySpace.size(), usesBindlessSet ? 1u : 0u);
            record.descriptorLayouts.reserve(setCount);
            for (std::size_t set = 0; set < setCount; ++set) {
                if (usesBindlessSet && set == 0) {
                    record.descriptorLayouts.push_back(bindlessLayout_);
                    continue;
                }
                const auto &descriptorBindings = set < bindingsBySpace.size()
                                                     ? bindingsBySpace[set]
                                                     : std::vector<VkDescriptorSetLayoutBinding>{};
                VkDescriptorSetLayoutCreateInfo descriptorInfo{};
                descriptorInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                descriptorInfo.bindingCount = static_cast<std::uint32_t>(descriptorBindings.size());
                descriptorInfo.pBindings = descriptorBindings.data();
                VkDescriptorSetLayout layout = VK_NULL_HANDLE;
                if (vkCreateDescriptorSetLayout(device_, &descriptorInfo, nullptr, &layout) !=
                    VK_SUCCESS)
                    return false;
                record.descriptorLayouts.push_back(layout);
            }
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = static_cast<std::uint32_t>(record.descriptorLayouts.size());
            layoutInfo.pSetLayouts = record.descriptorLayouts.data();
            if (vkCreatePipelineLayout(device_, &layoutInfo, nullptr, &record.pipelineLayout) !=
                VK_SUCCESS)
                return false;
            VkPipelineShaderStageCreateInfo stage{};
            stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            stage.module = compute->second.shader;
            stage.pName = "main";
            VkComputePipelineCreateInfo pipelineInfo{};
            pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            pipelineInfo.stage = stage;
            pipelineInfo.layout = record.pipelineLayout;
            const auto result = vkCreateComputePipelines(device_, pipelineCache_, 1, &pipelineInfo,
                                                         nullptr, &record.computePipeline);
            if (result != VK_SUCCESS) {
                lastError_ = "Vulkan compute pipeline creation failed VkResult=" +
                             std::to_string(static_cast<int>(result));
                return false;
            }
            return true;
        }
        if (!is_supported_sample_count(record.pipeline.sampleCount) ||
            (record.pipeline.fillMode != "solid" && record.pipeline.fillMode != "wireframe") ||
            (record.pipeline.cullMode != "back" && record.pipeline.cullMode != "front" &&
             record.pipeline.cullMode != "none") ||
            (record.pipeline.topology != "triangle" && record.pipeline.topology != "line" &&
             record.pipeline.topology != "point") ||
            record.pipeline.colorFormats.size() > 8 ||
            std::any_of(
                record.pipeline.colorFormats.begin(), record.pipeline.colorFormats.end(),
                [](const std::string &format) { return !is_supported_color_format(format); }) ||
            !is_supported_color_format(record.pipeline.colorFormat) ||
            !is_supported_pipeline_depth_format(record.pipeline.depthFormat)) {
            lastError_ = "Vulkan pipeline fixed-function state or attachment format is unsupported";
            return false;
        }
        VkSampleCountFlagBits pipelineSamples = VK_SAMPLE_COUNT_1_BIT;
        switch (record.pipeline.sampleCount) {
        case 1:
            pipelineSamples = VK_SAMPLE_COUNT_1_BIT;
            break;
        case 2:
            pipelineSamples = VK_SAMPLE_COUNT_2_BIT;
            break;
        case 4:
            pipelineSamples = VK_SAMPLE_COUNT_4_BIT;
            break;
        case 8:
            pipelineSamples = VK_SAMPLE_COUNT_8_BIT;
            break;
        default:
            return false;
        }
        const auto activeTargetSamples =
            target != resources_.end() && target->second.image != VK_NULL_HANDLE
                ? target->second.samples
                : VK_SAMPLE_COUNT_1_BIT;
        if (pipelineSamples != activeTargetSamples) {
            lastError_ = "Vulkan pipeline sample count does not match the active render target";
            return false;
        }
        const auto expectedColorFormat =
            format_of(record.pipeline.colorFormats.empty()
                          ? std::string_view(record.pipeline.colorFormat)
                          : std::string_view(record.pipeline.colorFormats.front()));
        if (depthOnlyPass) {
            if (target == resources_.end() || !target->second.depthStencil ||
                format_of(record.pipeline.depthFormat) != target->second.format) {
                lastError_ = "Vulkan pipeline depth format does not match the active depth target";
                return false;
            }
        } else if (target != resources_.end() && target->second.image != VK_NULL_HANDLE) {
            if (target->second.depthStencil || target->second.format != expectedColorFormat) {
                lastError_ = "Vulkan pipeline color format does not match the active render target";
                return false;
            }
        } else if (swapchainFormat_ != VK_FORMAT_UNDEFINED &&
                   swapchainFormat_ != expectedColorFormat) {
            lastError_ = "Vulkan pipeline color format does not match the swapchain";
            return false;
        }
        const auto vertex = resources_.find(record.pipeline.vertexShader);
        const auto fragment = resources_.find(record.pipeline.fragmentShader);
        if (vertex == resources_.end() || fragment == resources_.end() ||
            vertex->second.shader == VK_NULL_HANDLE || fragment->second.shader == VK_NULL_HANDLE)
            return false;
        if (!record.pipelineLayout &&
            !create_graphics_layout(record, vertex->second, fragment->second)) {
            for (const auto layout : record.descriptorLayouts)
                if (layout && layout != bindlessLayout_)
                    vkDestroyDescriptorSetLayout(device_, layout, nullptr);
            record.descriptorLayouts.clear();
            record.pipelineLayout = VK_NULL_HANDLE;
            return false;
        }
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex->second.shader;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragment->second.shader;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        const auto layout = resolve_vertex_layout(record.pipeline);
        std::vector<VkVertexInputBindingDescription> vertexBindings;
        std::vector<VkVertexInputAttributeDescription> vertexAttributes;
        constexpr VkFormat formats[]{VK_FORMAT_R32_SFLOAT,         VK_FORMAT_R32G32_SFLOAT,
                                     VK_FORMAT_R32G32B32_SFLOAT,   VK_FORMAT_R32G32B32A32_SFLOAT,
                                     VK_FORMAT_R32_UINT,           VK_FORMAT_R32G32_UINT,
                                     VK_FORMAT_R32G32B32_UINT,     VK_FORMAT_R32G32B32A32_UINT,
                                     VK_FORMAT_R32_SINT,           VK_FORMAT_R32G32_SINT,
                                     VK_FORMAT_R32G32B32_SINT,     VK_FORMAT_R32G32B32A32_SINT,
                                     VK_FORMAT_R8G8B8A8_UNORM,     VK_FORMAT_R8G8B8A8_SNORM,
                                     VK_FORMAT_R8G8B8A8_UINT,      VK_FORMAT_R16G16_UNORM,
                                     VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16_SFLOAT,
                                     VK_FORMAT_R16G16B16A16_SFLOAT};
        for (const auto &binding : layout.bindings)
            vertexBindings.push_back({binding.binding, binding.stride,
                                      binding.perInstance ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                          : VK_VERTEX_INPUT_RATE_VERTEX});
        for (const auto &attribute : layout.attributes)
            vertexAttributes.push_back({attribute.location, attribute.binding,
                                        formats[static_cast<unsigned>(attribute.format)],
                                        attribute.offset});
        vertexInput.vertexBindingDescriptionCount =
            static_cast<std::uint32_t>(vertexBindings.size());
        vertexInput.pVertexBindingDescriptions = vertexBindings.data();
        vertexInput.vertexAttributeDescriptionCount =
            static_cast<std::uint32_t>(vertexAttributes.size());
        vertexInput.pVertexAttributeDescriptions = vertexAttributes.data();
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = topology(record.pipeline.topology);
        VkPipelineViewportStateCreateInfo viewportState{};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.pViewports = nullptr;
        viewportState.scissorCount = 1;
        viewportState.pScissors = nullptr;
        const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                                VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamicState{};
        dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamicState.dynamicStateCount = 2;
        dynamicState.pDynamicStates = dynamicStates;
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = fill_mode(record.pipeline.fillMode);
        raster.cullMode = cull_mode(record.pipeline.cullMode);
        // SPIR-V compilation already flips clip Y. Framebuffer winding now
        // matches the DirectX top-left convention; do not invert it again.
        raster.frontFace = record.pipeline.rasterizerState.frontCounterClockwise
                               ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                               : VK_FRONT_FACE_CLOCKWISE;
        raster.depthClampEnable = !record.pipeline.rasterizerState.depthClip;
        raster.depthBiasEnable = record.pipeline.rasterizerState.depthBias != 0 ||
                                 record.pipeline.rasterizerState.slopeScaledDepthBias != 0.0f;
        raster.depthBiasConstantFactor =
            static_cast<float>(record.pipeline.rasterizerState.depthBias);
        raster.depthBiasClamp = record.pipeline.rasterizerState.depthBiasClamp;
        raster.depthBiasSlopeFactor = record.pipeline.rasterizerState.slopeScaledDepthBias;
        if ((raster.depthClampEnable && !fixedFunctionFeatures_.depthClamp) ||
            (raster.depthBiasClamp != 0.0f && !fixedFunctionFeatures_.depthBiasClamp) ||
            (raster.polygonMode != VK_POLYGON_MODE_FILL &&
             !fixedFunctionFeatures_.fillModeNonSolid)) {
            lastError_ = "Vulkan device does not support the requested rasterizer state";
            return false;
        }
        raster.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = pipelineSamples;
        VkPipelineDepthStencilStateCreateInfo depthState{};
        depthState.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        const auto depth = resolve_depth_stencil(record.pipeline);
        depthState.depthTestEnable = depth.depthTest;
        depthState.depthWriteEnable = depth.depthWrite;
        depthState.depthCompareOp = static_cast<VkCompareOp>(depth.depthCompare);
        depthState.stencilTestEnable = depth.stencilTest;
        const auto stencil = [&](const StencilFaceState &face) {
            return VkStencilOpState{static_cast<VkStencilOp>(face.fail),
                                    static_cast<VkStencilOp>(face.pass),
                                    static_cast<VkStencilOp>(face.depthFail),
                                    static_cast<VkCompareOp>(face.compare),
                                    depth.stencilReadMask,
                                    depth.stencilWriteMask,
                                    depth.stencilReference};
        };
        depthState.front = stencil(depth.front);
        depthState.back = stencil(depth.back);
        const auto colorFormats = depthOnlyPass
                                      ? std::vector<std::string>{}
                                      : (record.pipeline.colorFormats.empty()
                                             ? std::vector<std::string>{record.pipeline.colorFormat}
                                             : record.pipeline.colorFormats);
        const auto attachments = resolve_blend_attachments(record.pipeline);
        std::vector<VkPipelineColorBlendAttachmentState> blendAttachments;
        for (std::size_t index = 0; index < colorFormats.size(); ++index) {
            const auto &blend = attachments[index];
            blendAttachments.push_back({blend.enabled, static_cast<VkBlendFactor>(blend.srcColor),
                                        static_cast<VkBlendFactor>(blend.dstColor),
                                        static_cast<VkBlendOp>(blend.colorOp),
                                        static_cast<VkBlendFactor>(blend.srcAlpha),
                                        static_cast<VkBlendFactor>(blend.dstAlpha),
                                        static_cast<VkBlendOp>(blend.alphaOp), blend.writeMask});
        }
        const auto sameBlend = [](const auto &a, const auto &b) {
            return a.blendEnable == b.blendEnable &&
                   a.srcColorBlendFactor == b.srcColorBlendFactor &&
                   a.dstColorBlendFactor == b.dstColorBlendFactor &&
                   a.colorBlendOp == b.colorBlendOp &&
                   a.srcAlphaBlendFactor == b.srcAlphaBlendFactor &&
                   a.dstAlphaBlendFactor == b.dstAlphaBlendFactor &&
                   a.alphaBlendOp == b.alphaBlendOp && a.colorWriteMask == b.colorWriteMask;
        };
        if (blendAttachments.size() > 1 && !fixedFunctionFeatures_.independentBlend &&
            !std::all_of(
                blendAttachments.begin() + 1, blendAttachments.end(),
                [&](const auto &state) { return sameBlend(state, blendAttachments.front()); })) {
            lastError_ = "Vulkan independent attachment blending is unavailable";
            return false;
        }
        const auto dualSource = [](auto factor) { return factor >= VK_BLEND_FACTOR_SRC1_COLOR; };
        if (!fixedFunctionFeatures_.dualSrcBlend &&
            std::any_of(blendAttachments.begin(), blendAttachments.end(), [&](const auto &state) {
                return state.blendEnable && (dualSource(state.srcColorBlendFactor) ||
                                             dualSource(state.dstColorBlendFactor) ||
                                             dualSource(state.srcAlphaBlendFactor) ||
                                             dualSource(state.dstAlphaBlendFactor));
            })) {
            lastError_ = "Vulkan dual-source blending is unavailable";
            return false;
        }
        VkPipelineColorBlendStateCreateInfo blendState{};
        blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blendState.blendConstants[0] = record.pipeline.blendConstants.x;
        blendState.blendConstants[1] = record.pipeline.blendConstants.y;
        blendState.blendConstants[2] = record.pipeline.blendConstants.z;
        blendState.blendConstants[3] = record.pipeline.blendConstants.w;
        blendState.attachmentCount = static_cast<std::uint32_t>(blendAttachments.size());
        blendState.pAttachments = blendAttachments.data();
        VkGraphicsPipelineCreateInfo pipelineInfo{};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        // A depth-only pass still needs its fragment shader: it may discard
        // cutout pixels, write depth or restrict coverage. The opaque shadow
        // program already supplies an empty fragment shader.
        pipelineInfo.stageCount = 2;
        pipelineInfo.pStages = stages;
        pipelineInfo.pVertexInputState = &vertexInput;
        pipelineInfo.pInputAssemblyState = &inputAssembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &raster;
        pipelineInfo.pMultisampleState = &multisample;
        pipelineInfo.pDepthStencilState = &depthState;
        pipelineInfo.pColorBlendState = depthOnlyPass ? nullptr : &blendState;
        pipelineInfo.pDynamicState = &dynamicState;
        pipelineInfo.layout = record.pipelineLayout;
        pipelineInfo.renderPass = activePass;
        pipelineInfo.subpass = 0;
        VkPipeline pipeline{};
        const auto result = vkCreateGraphicsPipelines(device_, pipelineCache_, 1, &pipelineInfo,
                                                      nullptr, &pipeline);
        if (result != VK_SUCCESS) {
            lastError_ = "Vulkan graphics pipeline creation failed VkResult=" +
                         std::to_string(static_cast<int>(result));
            return false;
        }
        // Four variants cover the common color, color/depth, depth-only and
        // swapchain cases. Evicted PSOs may still be referenced by prior draws.
        auto &variants = record.graphicsVariants;
        if (variants.size() == 4) {
            ResourceRecord previous;
            previous.kind = ResourceKind::Pipeline;
            previous.graphicsVariants.push_back(variants.front());
            frame().resources.push_back(std::move(previous));
            variants.erase(variants.begin());
        }
        variants.push_back({activePass, pipeline, depthOnlyPass});
        record.graphicsPipeline = pipeline;
        return true;
    }
    void bind_pipeline(std::string_view name) override {
        for (auto &[id, resource] : resources_) {
            if (resource.kind == ResourceKind::Pipeline && resource.pipeline.name == name) {
                bind_pipeline(ResourceHandle{id, ResourceKind::Pipeline});
                return;
            }
        }
        boundPipeline_ = nullptr;
        lastError_ = "Vulkan pipeline name is invalid: " + std::string(name);
    }
    void bind_pipeline(ResourceHandle handle) override {
        const auto it = resources_.find(handle.id);
        boundPipeline_ = it != resources_.end() && it->second.kind == ResourceKind::Pipeline &&
                                 handle.kind == ResourceKind::Pipeline
                             ? &it->second
                             : nullptr;
        if (!boundPipeline_) {
            lastError_ = "Vulkan pipeline handle is invalid";
            return;
        }
        if (boundPipeline_ && ensure_pipeline(*boundPipeline_)) {
            if (boundPipeline_->pipeline.computeShader) {
                vkCmdBindPipeline(recording_command(), VK_PIPELINE_BIND_POINT_COMPUTE,
                                  boundPipeline_->computePipeline);
            } else {
                vkCmdBindPipeline(recording_command(), VK_PIPELINE_BIND_POINT_GRAPHICS,
                                  boundPipeline_->graphicsPipeline);
            }
        } else if (boundPipeline_) {
            if (lastError_.empty())
                lastError_ = "Vulkan pipeline binding failed";
            boundPipeline_ = nullptr;
        }
    }
    void bind_material(ResourceHandle handle) override {
        const auto material = resources_.find(handle.id);
        if (material == resources_.end() || material->second.kind != ResourceKind::Material ||
            handle.kind != ResourceKind::Material) {
            lastError_ = "Vulkan material handle is invalid";
            return;
        }
        ++stats_.materialBinds;
        boundMaterial_ = &material->second;
        boundMaterialHandle_ = handle;
        bind_pipeline(material->second.material.pipeline);
        if (!boundPipeline_)
            return;
        const auto pipeline = resources_.find(material->second.material.pipeline.id);
        if (pipeline == resources_.end() || pipeline->second.pipelineLayout == VK_NULL_HANDLE ||
            descriptorPool_ == VK_NULL_HANDLE) {
            lastError_ = "Vulkan material binding has invalid pipeline layout or descriptor pool";
            return;
        }
        const auto bindlessTable = bindlessTables_.find(boundBindlessTable_);
        if (material->second.material.bindless) {
            if (bindlessTable != bindlessTables_.end()) {
                bindlessTable->second.bound = true;
                const auto bindPoint = pipeline->second.pipeline.computeShader
                                           ? VK_PIPELINE_BIND_POINT_COMPUTE
                                           : VK_PIPELINE_BIND_POINT_GRAPHICS;
                vkCmdBindDescriptorSets(recording_command(), bindPoint,
                                        pipeline->second.pipelineLayout, 0, 1,
                                        &bindlessTable->second.set, 0, nullptr);
            }
            return;
        }
        stats_.descriptorBinds += material->second.material.bindings.size();
        if (material->second.descriptorFrame && material->second.descriptorFrame != stats_.frames)
            release_descriptor_sets(material->second);
        if (material->second.descriptorSets.empty()) {
            for (const auto &binding : material->second.material.bindings) {
                bool reflectionAvailable = false;
                bool found = false;
                for (const auto shaderId :
                     {pipeline->second.pipeline.vertexShader, pipeline->second.pipeline.fragmentShader,
                      pipeline->second.pipeline.computeShader}) {
                    const auto shader = resources_.find(shaderId);
                    if (shader == resources_.end() || shader->second.shaderBindings.empty())
                        continue;
                    reflectionAvailable = true;
                    found |=
                        std::any_of(shader->second.shaderBindings.begin(),
                                    shader->second.shaderBindings.end(), [&](const auto &reflected) {
                                        return shader_binding_matches(reflected, binding);
                                    });
                }
                if (reflectionAvailable && !found) {
                    lastError_ = "Vulkan material '" + material->second.material.name + "' binding '" +
                                 binding.name +
                                 "' does not match shader set=" + std::to_string(binding.space) +
                                 " binding=" + std::to_string(binding.slot) +
                                 " type=" + descriptor_type_name(binding.type);
                    return;
                }
            }
        }
        if (pipeline->second.descriptorLayouts.empty())
            return;
        if (material->second.descriptorSets.empty()) {
            VkDescriptorSetAllocateInfo allocation{};
            allocation.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            const bool pipelineUsesBindlessSet =
                descriptorIndexingEnabled_ && !pipeline->second.descriptorLayouts.empty() &&
                pipeline->second.descriptorLayouts.front() == bindlessLayout_;
            const auto firstMaterialSet =
                pipeline->second.pipeline.computeShader ? 0u : (pipelineUsesBindlessSet ? 1u : 0u);
            if (pipeline->second.descriptorLayouts.size() <= firstMaterialSet)
                return;
            allocation.descriptorSetCount =
                static_cast<std::uint32_t>(pipeline->second.descriptorLayouts.size()) -
                firstMaterialSet;
            allocation.pSetLayouts = pipeline->second.descriptorLayouts.data() + firstMaterialSet;
            material->second.descriptorSets.resize(pipeline->second.descriptorLayouts.size(),
                                                   VK_NULL_HANDLE);
            if (!allocate_material_sets(material->second, allocation,
                                        material->second.descriptorSets.data() + firstMaterialSet,
                                        pipelineUsesBindlessSet)) {
                material->second.descriptorSets.clear();
                lastError_ = "Vulkan material descriptor allocation failed";
                return;
            }
            material->second.descriptorSet = material->second.descriptorSets.empty()
                                                 ? VK_NULL_HANDLE
                                                 : material->second.descriptorSets.back();
            auto &writes = descriptorWrites_;
            auto &images = descriptorImages_;
            auto &buffers = descriptorBuffers_;
            writes.clear();
            images.clear();
            buffers.clear();
            std::size_t imageReserve = 0;
            std::size_t bufferReserve = 0;
            for (const auto &binding : material->second.material.bindings) {
                const auto count = binding.resources.empty()
                                       ? (binding.resource ? 1u : 0u)
                                       : static_cast<std::uint32_t>(binding.resources.size());
                if (binding.type == DescriptorType::Texture ||
                    binding.type == DescriptorType::StorageTexture ||
                    binding.type == DescriptorType::Sampler) {
                    imageReserve += count;
                } else {
                    bufferReserve += count;
                }
            }
            writes.reserve(material->second.material.bindings.size());
            images.reserve(imageReserve);
            buffers.reserve(bufferReserve);
            for (const auto &binding : material->second.material.bindings) {
                if (binding.space >= material->second.descriptorSets.size() ||
                    (pipelineUsesBindlessSet && binding.space == 0))
                    continue;
                const auto *handles = binding.resources.empty() ? &binding.resource
                                                                : binding.resources.data();
                const auto count = binding.resources.empty() ? 1u : binding.resources.size();
                if (count == 1 && !handles[0])
                    continue;
                VkWriteDescriptorSet write{};
                write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                write.dstSet = material->second.descriptorSets[binding.space];
                write.dstBinding = binding.slot;
                write.descriptorCount = static_cast<std::uint32_t>(count);
                if (binding.type == DescriptorType::Texture) {
                    const bool separateImage =
                        std::any_of(boundPipeline_->shaderBindings.begin(),
                                    boundPipeline_->shaderBindings.end(), [&](const auto &value) {
                                        return value.slot == binding.slot &&
                                               value.space == binding.space && value.separateImage;
                                    });
                    const auto first = images.size();
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto resource = resources_.find(handles[i].id);
                        if (resource == resources_.end() ||
                            resource->second.view == VK_NULL_HANDLE) {
                            lastError_ = "Vulkan texture array binding '" + binding.name +
                                         "' contains an invalid resource";
                            release_descriptor_sets(material->second);
                            return;
                        }
                        images.push_back({separateImage ? VK_NULL_HANDLE : defaultSampler_,
                                          resource->second.sampledView
                                              ? resource->second.sampledView
                                              : resource->second.view,
                                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
                    }
                    write.descriptorType = separateImage
                                               ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                               : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = images.data() + first;
                } else if (binding.type == DescriptorType::StorageTexture) {
                    const auto first = images.size();
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto resource = resources_.find(handles[i].id);
                        if (resource == resources_.end() ||
                            resource->second.view == VK_NULL_HANDLE) {
                            lastError_ = "Vulkan storage texture array binding '" + binding.name +
                                         "' contains an invalid resource";
                            release_descriptor_sets(material->second);
                            return;
                        }
                        images.push_back(
                            {VK_NULL_HANDLE, resource->second.view, VK_IMAGE_LAYOUT_GENERAL});
                    }
                    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    write.pImageInfo = images.data() + first;
                } else if (binding.type == DescriptorType::Sampler) {
                    const auto first = images.size();
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto resource = resources_.find(handles[i].id);
                        if (resource == resources_.end() ||
                            resource->second.sampler == VK_NULL_HANDLE) {
                            lastError_ = "Vulkan sampler array binding '" + binding.name +
                                         "' contains an invalid resource";
                            release_descriptor_sets(material->second);
                            return;
                        }
                        images.push_back(
                            {resource->second.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
                    }
                    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
                    write.pImageInfo = images.data() + first;
                } else {
                    const auto first = buffers.size();
                    const bool dynamic = pipeline->second.dynamicObjectBinding && !binding.space &&
                                         binding.slot == 3;
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto resource = resources_.find(handles[i].id);
                        if (resource == resources_.end() ||
                            resource->second.buffer == VK_NULL_HANDLE) {
                            lastError_ = "Vulkan buffer array binding '" + binding.name +
                                         "' contains an invalid resource";
                            release_descriptor_sets(material->second);
                            return;
                        }
                        const VkDeviceSize range = dynamic && material->second.objectRange
                                                       ? material->second.objectRange
                                                       : VK_WHOLE_SIZE;
                        const auto bytes = range == VK_WHOLE_SIZE ? resource->second.size : range;
                        if (binding.type == DescriptorType::UniformBuffer &&
                            (bytes > uniformLimit_ || bytes > resource->second.size)) {
                            lastError_ = "Vulkan uniform binding exceeds its buffer or device limit";
                            release_descriptor_sets(material->second);
                            return;
                        }
                        buffers.push_back({resource->second.buffer, 0, bytes});
                        if (dynamic && binding.type == DescriptorType::UniformBuffer &&
                            binding.resources.empty()) {
                            material->second.objectBufferId = handles[i].id;
                            material->second.objectBuffer = resource->second.buffer;
                            material->second.objectLayout = pipeline->second.pipelineLayout;
                        }
                    }
                    write.descriptorType =
                        dynamic ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
                                : (binding.type == DescriptorType::UniformBuffer
                                       ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                       : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
                    write.pBufferInfo = buffers.data() + first;
                }
                writes.push_back(write);
            }
            vkUpdateDescriptorSets(device_, static_cast<std::uint32_t>(writes.size()),
                                   writes.data(), 0, nullptr);
        }
        const auto bindPoint = pipeline->second.pipeline.computeShader
                                   ? VK_PIPELINE_BIND_POINT_COMPUTE
                                   : VK_PIPELINE_BIND_POINT_GRAPHICS;
        const bool pipelineUsesBindlessSet =
            descriptorIndexingEnabled_ && !pipeline->second.descriptorLayouts.empty() &&
            pipeline->second.descriptorLayouts.front() == bindlessLayout_;
        const auto firstMaterialSet =
            pipeline->second.pipeline.computeShader ? 0u : (pipelineUsesBindlessSet ? 1u : 0u);
        const auto materialSetCount =
            static_cast<std::uint32_t>(material->second.descriptorSets.size()) - firstMaterialSet;
        if (materialSetCount > 0) {
            const std::uint32_t offset = 0;
            vkCmdBindDescriptorSets(recording_command(), bindPoint, pipeline->second.pipelineLayout,
                                    firstMaterialSet, materialSetCount,
                                    material->second.descriptorSets.data() + firstMaterialSet,
                                    pipeline->second.dynamicObjectBinding ? 1u : 0u, &offset);
        }
    }
    bool update_material(ResourceHandle handle, const MaterialDesc &description) override {
        const auto material = resources_.find(handle.id);
        if (handle.kind != ResourceKind::Material || material == resources_.end() ||
            material->second.kind != ResourceKind::Material) {
            lastError_ = "Vulkan material handle not found";
            return false;
        }
        if (material->second.material.pipeline.id != description.pipeline.id) {
            lastError_ = "Vulkan material pipeline cannot be changed after creation";
            return false;
        }
        material->second.material = description;
        material->second.objectRange = 0;
        release_descriptor_sets(material->second);
        material->second.descriptorSet = VK_NULL_HANDLE;
        material->second.descriptorSets.clear();
        boundMaterial_ = nullptr;
        return true;
    }
    bool bind_uniform_range(ResourceHandle handle, std::uint32_t slot, std::uint32_t space,
                            std::uint32_t byteOffset, std::uint32_t byteSize) override {
        const auto buffer = resources_.find(handle.id);
        if (!activeCommandBuffer_ || !boundMaterial_ || !boundPipeline_ ||
            !boundPipeline_->dynamicObjectBinding || slot != 3 || space != 0 ||
            handle.kind != ResourceKind::Buffer || buffer == resources_.end() ||
            !buffer->second.buffer || !byteSize || byteSize > uniformLimit_ ||
            byteOffset % uniformAlignment_ || byteOffset > buffer->second.size ||
            byteSize > buffer->second.size - byteOffset) {
            lastError_ = "Vulkan dynamic object buffer range is invalid";
            return false;
        }
        const bool samePage = device_ && buffer->second.kind == ResourceKind::Buffer &&
                              boundMaterial_->objectBufferId == handle.id &&
                              boundMaterial_->objectBuffer == buffer->second.buffer &&
                              boundMaterial_->objectRange == byteSize &&
                              boundMaterial_->objectLayout == boundPipeline_->pipelineLayout &&
                              (!boundMaterial_->descriptorFrame ||
                               boundMaterial_->descriptorFrame == stats_.frames) &&
                              !boundMaterial_->descriptorSets.empty() &&
                              boundMaterial_->descriptorSets.front();
        if (!samePage)
            set_uniform_buffer(handle, slot, space, byteSize);
        if (!lastError_.empty() || !boundPipeline_ || !boundMaterial_ ||
            boundMaterial_->descriptorSets.empty())
            return false;
        // Dynamic offsets are command state, so all draws within this page
        // retain the same immutable descriptor snapshot.
        vkCmdBindDescriptorSets(activeCommandBuffer_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                boundPipeline_->pipelineLayout, 0, 1,
                                boundMaterial_->descriptorSets.data(), 1, &byteOffset);
        return true;
    }
    void bind_uniform_buffer(ResourceHandle handle, std::uint32_t slot,
                             std::uint32_t space) override {
        set_uniform_buffer(handle, slot, space, 0);
    }
    void set_uniform_buffer(ResourceHandle handle, std::uint32_t slot, std::uint32_t space,
                            std::uint32_t byteSize) {
        if (!device_ || !boundMaterial_) {
            if (lastError_.empty())
                lastError_ = "Vulkan uniform buffer binding has invalid command state";
            return;
        }
        const auto resource = resources_.find(handle.id);
        if (handle.kind != ResourceKind::Buffer || resource == resources_.end() ||
            resource->second.kind != ResourceKind::Buffer ||
            resource->second.buffer == VK_NULL_HANDLE) {
            lastError_ = "Vulkan uniform buffer handle is invalid";
            return;
        }
        const auto pipeline = resources_.find(boundMaterial_->material.pipeline.id);
        if (pipeline == resources_.end() || pipeline->second.pipelineLayout == VK_NULL_HANDLE) {
            lastError_ = "Vulkan uniform buffer pipeline layout is invalid";
            return;
        }
        const auto pipelineUsesBindlessSet =
            descriptorIndexingEnabled_ && !pipeline->second.descriptorLayouts.empty() &&
            pipeline->second.descriptorLayouts.front() == bindlessLayout_;
        if (space >= boundMaterial_->descriptorSets.size() ||
            (pipelineUsesBindlessSet && space == 0)) {
            lastError_ = "Vulkan uniform buffer descriptor set or space is invalid";
            return;
        }
        auto &bindings = boundMaterial_->material.bindings;
        const auto binding = std::find_if(bindings.begin(), bindings.end(), [&](const auto &value) {
            return value.space == space && value.slot == slot &&
                   value.type == DescriptorType::UniformBuffer;
        });
        const bool object = slot == 3 && !space && pipeline->second.dynamicObjectBinding;
        if (binding != bindings.end() && binding->resource.id == handle.id &&
            binding->resource.kind == handle.kind && binding->resources.empty() &&
            (!object || (boundMaterial_->objectRange == byteSize &&
                         boundMaterial_->objectBuffer == resource->second.buffer &&
                         boundMaterial_->objectLayout == pipeline->second.pipelineLayout &&
                         (!boundMaterial_->descriptorFrame ||
                          boundMaterial_->descriptorFrame == stats_.frames))))
            return;
        if (object)
            boundMaterial_->objectRange = byteSize;
        if (binding == bindings.end())
            bindings.push_back({"", handle, DescriptorType::UniformBuffer, slot, space});
        else {
            binding->resource = handle;
            binding->resources.clear();
        }
        // Already-recorded draws retain their descriptor snapshots. Updating a
        // bound set in place invalidates those commands and makes shared-material
        // instances all observe the last object's constants.
        const auto materialHandle = boundMaterialHandle_;
        release_descriptor_sets(*boundMaterial_);
        bind_material(materialHandle);
    }
    bool bind_mesh_stream(const ResourceRecord &vertex, std::uint32_t binding, VkDeviceSize offset) {
        if (vertex.kind != ResourceKind::Buffer || offset >= vertex.size ||
            vertex.size - offset > UINT_MAX) {
            lastError_ = "vertex stream buffer or offset is invalid";
            return false;
        }
        if (!vertex.buffer) {
            lastError_ = "missing Vulkan vertex buffer";
            return false;
        }
        auto &stream = meshBindings_.vertices[binding];
        if (stream.buffer != vertex.buffer || stream.offset != offset) {
            vkCmdBindVertexBuffers(recording_command(), binding, 1, &vertex.buffer, &offset);
            stream = {vertex.buffer, offset};
        }
        return true;
    }
    bool bind_mesh_vertices(ResourceHandle primary, const ResourceRecord &vertex,
                            const std::vector<VertexBufferBinding> &explicitBindings) {
        const auto &layout = boundPipeline_->pipeline.vertexLayout;
        // Common implicit stream: draw_mesh already validated the primary
        // handle. Fall through to the shared validator for every other layout.
        if (explicitBindings.empty() && layout.bindings.size() <= 1 && primary) {
            const auto slot = layout.bindings.empty() ? 0u : layout.bindings.front().binding;
            if (slot < meshBindings_.vertices.size())
                return bind_mesh_stream(vertex, slot, 0);
        }
        DrawVertexBindings bindings;
        if (!draw_vertex_bindings(boundPipeline_->pipeline, primary, explicitBindings, bindings,
                                  lastError_))
            return false;
        for (const auto &binding : bindings) {
            const auto *stream = &vertex;
            if (binding.buffer.id != primary.id) {
                const auto found = resources_.find(binding.buffer.id);
                if (found == resources_.end()) {
                    lastError_ = "vertex stream buffer or offset is invalid";
                    return false;
                }
                stream = &found->second;
            }
            if (!bind_mesh_stream(*stream, binding.binding, binding.offset))
                return false;
        }
        return true;
    }
    void draw_sprite(const SpriteDraw &) override {
        ++stats_.drawCalls;
        ++stats_.spriteCalls;
        if (frameActive_ && boundPipeline_ && boundPipeline_->graphicsPipeline)
            vkCmdDraw(recording_command(), 6, 1, 0, 0);
    }
    void bind_mesh_index(const ResourceRecord &index) {
        const auto type = index.indexStride == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        // The bind offset is always zero. Each draw supplies firstIndex.
        if (meshBindings_.index != index.buffer || meshBindings_.indexType != type) {
            vkCmdBindIndexBuffer(recording_command(), index.buffer, 0, type);
            meshBindings_.index = index.buffer;
            meshBindings_.indexType = type;
        }
    }
    void draw_mesh(const MeshDraw &draw) override {
        ++stats_.drawCalls;
        ++stats_.meshCalls;
        if (!frameActive_ || !activeCommandBuffer_ || !boundPipeline_ ||
            !boundPipeline_->graphicsPipeline || !draw.indexCount) {
            if (lastError_.empty())
                lastError_ = "Vulkan mesh draw has invalid command state";
            return;
        }
        const auto vertex = resources_.find(draw.vertexBuffer.id);
        const auto index = resources_.find(draw.indexBuffer.id);
        if (vertex == resources_.end() || index == resources_.end() ||
            draw.vertexBuffer.kind != ResourceKind::Buffer ||
            draw.indexBuffer.kind != ResourceKind::Buffer ||
            vertex->second.kind != ResourceKind::Buffer ||
            index->second.kind != ResourceKind::Buffer || vertex->second.buffer == VK_NULL_HANDLE ||
            index->second.buffer == VK_NULL_HANDLE || !index->second.indexStride ||
            !indexed_range_fits(index->second.size, draw.firstIndex, draw.indexCount,
                                index->second.indexStride)) {
            lastError_ = "Vulkan mesh draw buffers are invalid";
            return;
        }
        if (!bind_mesh_vertices(draw.vertexBuffer, vertex->second, draw.vertexBindings))
            return;
        bind_mesh_index(index->second);
        if (!draw.instanceCount) {
            lastError_ = "instance count must be non-zero";
            return;
        }
        vkCmdDrawIndexed(recording_command(), draw.indexCount, draw.instanceCount, draw.firstIndex,
                         draw.vertexOffset, draw.firstInstance);
    }
    bool dispatch(const DispatchDesc &dispatch) override {
        if (!frameActive_ || !boundPipeline_ || dispatch.groupCountX == 0 ||
            dispatch.groupCountY == 0 || dispatch.groupCountZ == 0) {
            lastError_ = "Vulkan dispatch has invalid command state or zero group count";
            return false;
        }
        if (!boundPipeline_->pipeline.computeShader || !ensure_pipeline(*boundPipeline_)) {
            lastError_ = "Vulkan dispatch requires a compute shader pipeline";
            return false;
        }
        if (renderPassActive_) {
            vkCmdEndRenderPass(recording_command());
            renderPassActive_ = false;
            activeRenderPass_ = VK_NULL_HANDLE;
            currentRenderTarget_ = 0;
        }
        vkCmdBindPipeline(recording_command(), VK_PIPELINE_BIND_POINT_COMPUTE,
                          boundPipeline_->computePipeline);
        vkCmdDispatch(recording_command(), dispatch.groupCountX, dispatch.groupCountY,
                      dispatch.groupCountZ);
        ++stats_.dispatchCalls;
        return true;
    }
    void draw_mesh_indirect(const IndirectMeshDraw &draw) override {
        const auto vertex = resources_.find(draw.vertexBuffer.id);
        const auto index = resources_.find(draw.indexBuffer.id);
        const auto arguments = resources_.find(draw.argumentBuffer.id);
        if (!frameActive_ || !activeCommandBuffer_ || !boundPipeline_ ||
            !boundPipeline_->graphicsPipeline ||
            vertex == resources_.end() || index == resources_.end() ||
            arguments == resources_.end() || vertex->second.buffer == VK_NULL_HANDLE ||
            index->second.buffer == VK_NULL_HANDLE || arguments->second.buffer == VK_NULL_HANDLE ||
            draw.maxDrawCount == 0 || draw.vertexBuffer.kind != ResourceKind::Buffer ||
            draw.indexBuffer.kind != ResourceKind::Buffer ||
            draw.argumentBuffer.kind != ResourceKind::Buffer ||
            vertex->second.kind != ResourceKind::Buffer ||
            index->second.kind != ResourceKind::Buffer ||
            arguments->second.kind != ResourceKind::Buffer ||
            !index->second.indexStride || index->second.size < index->second.indexStride ||
            !indirect_arguments_fit(arguments->second.size, draw)) {
            lastError_ = "Vulkan indirect draw has invalid command state or buffer";
            return;
        }
        if (!bind_mesh_vertices(draw.vertexBuffer, vertex->second, draw.vertexBindings))
            return;
        bind_mesh_index(index->second);
        // The range check above covers all commands, including the last byte
        // of the final chunk. Devices without multiDrawIndirect use count 1.
        for (std::uint32_t first = 0; first < draw.maxDrawCount;) {
            const auto count = std::min(draw.maxDrawCount - first, maxIndirectDrawCount_);
            const auto offset = draw.argumentOffset + static_cast<VkDeviceSize>(first) * draw.stride;
            vkCmdDrawIndexedIndirect(recording_command(), arguments->second.buffer, offset, count,
                                     draw.stride);
            ++stats_.drawCalls;
            ++stats_.meshCalls;
            ++stats_.indirectDrawCalls;
            first += count;
        }
    }
    // Complete partially recorded frames through the same submission path.
    // If a non-graphics batch failed after the window image was acquired,
    // finish it and use a graphics command buffer for the return-to-WSI barrier.
    bool finish_frame_commands() {
        if (frame().submitted)
            return true;
        if (capabilities_.deviceState == RenderDeviceState::Lost)
            return false;
        if (imageAcquired_ &&
            (!activeCommandBuffer_ || activeQueueKind_ != RenderQueue::Graphics)) {
            if (activeCommandBuffer_ &&
                !end_queue(activeQueueKind_, currentBatchIndex_, false, false))
                return false;
            const auto next = pendingCommandBuffer_
                                  ? pendingBatchIndex_ + 1
                                  : static_cast<std::uint32_t>(batchSignals_.size());
            if (!begin_queue(RenderQueue::Graphics, next, {})) {
                lastError_ = "Vulkan could not return the acquired swapchain image";
                capabilities_.deviceState = RenderDeviceState::NeedsResize;
                return false;
            }
        }
        if (activeCommandBuffer_)
            return end_queue(activeQueueKind_, currentBatchIndex_, true, imageAcquired_);
        // An acquire error can leave a pending compute/copy producer. Its
        // command buffer still needs to be submitted and fenced exactly once.
        if (pendingCommandBuffer_)
            return finalize_pending_queue_batch(true);
        if (!batchSignals_.empty()) {
            // A later begin_queue can fail after an earlier graphics batch
            // presented. Join its signals before reusing the slot.
            const auto tail = next_command(frame().graphics);
            VkCommandBufferBeginInfo begin{};
            begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            if (!tail || vkBeginCommandBuffer(tail, &begin) != VK_SUCCESS)
                return device_failure("Vulkan failed to fence partial frame");
            return submit_batch(tail, graphicsQueue_, static_cast<std::uint32_t>(batchSignals_.size()),
                                {}, false, queueValue_, true, false);
        }
        if (frame().uploadsPending || !frame().resources.empty() || !frame().tables.empty() ||
            !frame().descriptors.empty()) {
            // Even a culled graph may own uploaded or newly retired resources.
            // Join older work before reclaiming this slot.
            if (!submit_graphics_step(VK_NULL_HANDLE, frame().fence))
                return false;
            frame().submitted = true;
        }
        return true;
    }
    void end_frame() override {
        if (!frameActive_)
            return;
        if (!finish_frame_commands()) {
            discard_frame();
            return;
        }
        frameActive_ = false;
        slotPrepared_ = !frame().submitted;
#if defined(SHINKOU_WITH_IMGUI)
        if (imguiPlatformPending_ &&
            (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable)) {
            ImGui::RenderPlatformWindowsDefault(nullptr, this);
            if (ImGui::GetPlatformIO().Viewports.Size > 1) {
                if (frame().platformFence == VK_NULL_HANDLE) {
                    VkFenceCreateInfo create{};
                    create.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                    vkCreateFence(device_, &create, nullptr, &frame().platformFence);
                }
                if (frame().platformFence != VK_NULL_HANDLE &&
                    submit_graphics_step(VK_NULL_HANDLE, frame().platformFence))
                    frame().platformSubmitted = true;
                else {
                    lastError_ = "Vulkan secondary-window completion fence failed";
                    capabilities_.deviceState = RenderDeviceState::Lost;
                }
            }
        }
#endif
        imguiPlatformPending_ = false;
    }
    void discard_frame() override {
        if (!frameActive_)
            return;
        ++stats_.discardedFrames;
        imguiPlatformPending_ = false;
        // OUT_OF_DATE can arrive after submission. Do not resubmit a fence,
        // consume an acquisition twice, or wait on a binary semaphore twice.
        if (!frame().submitted && capabilities_.deviceState != RenderDeviceState::Lost &&
            (!imageAcquired_ || capabilities_.deviceState == RenderDeviceState::Ready))
            finish_frame_commands();
        if (imageAcquired_ && capabilities_.deviceState == RenderDeviceState::Ready)
            capabilities_.deviceState = RenderDeviceState::NeedsResize;
        activeCommandBuffer_ = VK_NULL_HANDLE;
        pendingCommandBuffer_ = VK_NULL_HANDLE;
        pendingQueue_ = VK_NULL_HANDLE;
        pendingCommandPool_ = VK_NULL_HANDLE;
        pendingBatchIndex_ = UINT32_MAX;
        pendingWaitBatches_.clear();
        pendingBatchUploadWaitValue_ = 0;
        pendingBatchWaitsForAcquire_ = false;
        activeQueue_ = VK_NULL_HANDLE;
        currentBatchWaitsForAcquire_ = false;
        currentWaitBatches_.clear();
        swapchainPrepared_ = false;
        renderPassActive_ = false;
        activeRenderPass_ = VK_NULL_HANDLE;
        frameActive_ = false;
        slotPrepared_ = !frame().submitted;
        boundPipeline_ = nullptr;
        boundMaterial_ = nullptr;
    }
    void wait_idle() override {
        if (!device_)
            return;
        if (!frameActive_ && !submit_upload(true))
            return;
        if (vkDeviceWaitIdle(device_) != VK_SUCCESS) {
            device_failure("Vulkan wait idle failed");
            return;
        }
        if (!frameActive_)
            for (auto &slot : frames_) {
                slot.uploadsPending = false;
                release_retired(slot);
            }
    }
    GpuTimeSample gpu_time_sample() const noexcept override {
        return GpuTimeSample::from_passes(timestampFrame_, stats_.gpuPassNanoseconds);
    }
    RenderPassCounters pass_counters() const noexcept override {
        return {stats_.drawCalls, stats_.barriers};
    }
    RenderStats stats() const noexcept override {
        return stats_;
    }
};
} // namespace
std::unique_ptr<IRenderBackend> create_vulkan_backend() {
    return std::make_unique<VulkanBackend>();
}
} // namespace shinkou::render
#endif
