#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace shinkou::render {
// One submission slot per independent ray workload. Only its own fence gates
// descriptor updates, AS refits, upload reuse and explicit CPU reads.
class VulkanRayCommands {
  protected:
    VkDevice device{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR limits{};
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkDescriptorSetLayout layout{};
    VkDescriptorPool descriptors{};
    VkDescriptorSet set{};
    VkPipelineLayout pipelineLayout{};
    VkPipeline pipeline{};
    VkShaderModule shader{};
    PFN_vkCreateAccelerationStructureKHR createAS{};
    PFN_vkDestroyAccelerationStructureKHR destroyAS{};
    PFN_vkGetAccelerationStructureBuildSizesKHR getSizes{};
    PFN_vkCmdBuildAccelerationStructuresKHR buildAS{};
    PFN_vkGetAccelerationStructureDeviceAddressKHR getAddress{};
    PFN_vkGetBufferDeviceAddress bufferAddress{};
    VkFence fence{};
    bool pending{};
    VkPhysicalDeviceLimits gpuLimits{};
    static constexpr auto inputUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    struct Buffer {
        VkDevice owner{};
        VkBuffer handle{};
        VkDeviceMemory mem{};
        VkDeviceAddress address{};
        VkDeviceSize size{};
        Buffer() = default;
        Buffer(const Buffer &) = delete;
        void reset() noexcept {
            if (handle) vkDestroyBuffer(owner,handle,nullptr);
            if (mem) vkFreeMemory(owner,mem,nullptr);
            handle = {};
            mem = {};
            size = address = 0;
        }
        ~Buffer() { reset(); }
    };
    struct Acceleration {
        Buffer storage, scratch;
        VkAccelerationStructureKHR handle{};
    } blas, tlas;
    Buffer instance;
    static void check(VkResult code) {
        if (code != VK_SUCCESS)
            throw std::runtime_error("Vulkan ray query result " + std::to_string(code));
    }
    void reserve(Buffer &out, VkDeviceSize bytes, VkBufferUsageFlags usage, bool host=false) {
        if (!bytes || ((usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) && bytes>gpuLimits.maxStorageBufferRange))
            throw std::runtime_error("Invalid Vulkan ray buffer size");
        if (out.size >= bytes) return;
        out.reset();
        out.owner = device;
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = bytes;
        info.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        check(vkCreateBuffer(device, &info, nullptr, &out.handle));
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, out.handle, &req);
        const VkMemoryPropertyFlags wanted =
            host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                 : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        VkMemoryAllocateFlagsInfo flags{};
        flags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.pNext = &flags;
        alloc.allocationSize = req.size;
        for (; alloc.memoryTypeIndex < memory.memoryTypeCount; ++alloc.memoryTypeIndex) {
            const auto i = alloc.memoryTypeIndex;
            if ((req.memoryTypeBits & (1u << i)) &&
                (memory.memoryTypes[i].propertyFlags & wanted) == wanted)
                break;
        }
        if (alloc.memoryTypeIndex == memory.memoryTypeCount)
            throw std::runtime_error("no compatible ray buffer heap");
        check(vkAllocateMemory(device, &alloc, nullptr, &out.mem));
        check(vkBindBufferMemory(device, out.handle, out.mem, 0));
        VkBufferDeviceAddressInfo address{};
        address.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        address.buffer = out.handle;
        out.address = bufferAddress(device, &address);
        if (!out.address) throw std::runtime_error("Vulkan ray buffer has no device address");
        out.size = bytes;
    }
    void upload(Buffer &out, const void *data, VkDeviceSize bytes, VkBufferUsageFlags usage) {
        reserve(out,bytes,usage,true);
        void *mapped{};
        check(vkMapMemory(device,out.mem,0,bytes,0,&mapped));
        std::memcpy(mapped,data,size_t(bytes));
        vkUnmapMemory(device,out.mem);
    }
    void barrier(VkPipelineStageFlags srcStage, VkAccessFlags src,
                 VkPipelineStageFlags dstStage, VkAccessFlags dst) {
        VkMemoryBarrier b{};
        b.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask=src;
        b.dstAccessMask=dst;
        vkCmdPipelineBarrier(cmd,srcStage,dstStage,0,1,&b,0,nullptr,0,nullptr);
    }
    void build(Acceleration &as, const VkAccelerationStructureGeometryKHR *geometry,
               unsigned n, const unsigned *counts,
               const VkAccelerationStructureBuildRangeInfoKHR *ranges,
               bool dynamic=false, bool update=false) {
        if (!n || n>limits.maxGeometryCount)
            throw std::runtime_error("Invalid Vulkan ray geometry count");
        VkAccelerationStructureBuildGeometryInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        info.type = geometry->geometryType == VK_GEOMETRY_TYPE_TRIANGLES_KHR
                        ? VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR
                        : VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        if (dynamic) info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        info.geometryCount = n;
        info.pGeometries = geometry;
        VkAccelerationStructureBuildSizesInfoKHR sizes{};
        sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        getSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts, &sizes);
        if (!sizes.accelerationStructureSize) throw std::runtime_error("Unsupported Vulkan AS");
        if (!as.handle || as.storage.size < sizes.accelerationStructureSize) {
            if (as.handle) destroyAS(device,as.handle,nullptr);
            as.handle = {};
            reserve(as.storage,sizes.accelerationStructureSize,
                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
            VkAccelerationStructureCreateInfoKHR create{};
            create.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
            create.buffer = as.storage.handle;
            create.size = as.storage.size;
            create.type = info.type;
            check(createAS(device,&create,nullptr,&as.handle));
            update = false;
        }
        if (update) {
            info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
            info.srcAccelerationStructure = as.handle;
        }
        info.dstAccelerationStructure = as.handle;
        const VkDeviceSize mask = limits.minAccelerationStructureScratchOffsetAlignment-1;
        const auto scratchBytes = update ? sizes.updateScratchSize : sizes.buildScratchSize;
        if (scratchBytes) {
            reserve(as.scratch,scratchBytes+mask,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            info.scratchData.deviceAddress = (as.scratch.address+mask)&~mask;
        }
        buildAS(cmd,1,&info,&ranges);
        barrier(VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    }
    void build_top() {
        VkAccelerationStructureDeviceAddressInfoKHR address{};
        address.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        address.accelerationStructure = blas.handle;
        VkAccelerationStructureInstanceKHR model{};
        for (int i = 0; i < 3; ++i)
            model.transform.matrix[i][i] = 1;
        model.mask = 255;
        model.accelerationStructureReference = getAddress(device, &address);
        if (!model.accelerationStructureReference) throw std::runtime_error("Missing Vulkan BLAS address");
        upload(instance,&model,sizeof(model),inputUsage);
        VkAccelerationStructureGeometryKHR top{};
        top.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        top.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        top.geometry.instances.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        top.geometry.instances.data.deviceAddress = instance.address;
        const unsigned count=1;
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount=count;
        build(tlas,&top,1,&count,&range);
    }
    VkResult wait() noexcept {
        if (!pending) return VK_SUCCESS;
        auto result=vkWaitForFences(device,1,&fence,VK_TRUE,UINT64_MAX);
        if (result==VK_SUCCESS) pending=false;
        return result;
    }
    void begin() {
        check(wait());
        check(vkResetCommandPool(device, pool, 0));
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cmd, &begin));
    }
    void submit(VkQueue queue) {
        check(vkEndCommandBuffer(cmd));
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        check(vkResetFences(device,1,&fence));
        check(vkQueueSubmit(queue,1,&submit,fence));
        pending=true;
    }
    ~VulkanRayCommands() {
        if (!device)
            return;
        wait();
        if (fence) vkDestroyFence(device,fence,nullptr);
        if (pool)
            vkDestroyCommandPool(device, pool, nullptr);
        if (pipeline)
            vkDestroyPipeline(device, pipeline, nullptr);
        if (shader)
            vkDestroyShaderModule(device, shader, nullptr);
        if (pipelineLayout)
            vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        if (descriptors)
            vkDestroyDescriptorPool(device, descriptors, nullptr);
        if (layout)
            vkDestroyDescriptorSetLayout(device, layout, nullptr);
        if (tlas.handle) destroyAS(device,tlas.handle,nullptr);
        if (blas.handle) destroyAS(device,blas.handle,nullptr);
    }
    void initialize_kernel(VkDevice d, VkPhysicalDevice gpu, unsigned family,
                           const void *code, size_t bytes, unsigned count) {
        device = d;
        const auto load = [&](auto &fn, const char *name) {
            auto address = vkGetDeviceProcAddr(device, name);
            if (!address)
                throw std::runtime_error(name);
            std::memcpy(&fn, &address, sizeof(fn));
        };
        load(createAS, "vkCreateAccelerationStructureKHR");
        load(destroyAS, "vkDestroyAccelerationStructureKHR");
        load(getSizes, "vkGetAccelerationStructureBuildSizesKHR");
        load(buildAS, "vkCmdBuildAccelerationStructuresKHR");
        load(getAddress, "vkGetAccelerationStructureDeviceAddressKHR");
        load(bufferAddress, "vkGetBufferDeviceAddress");
        vkGetPhysicalDeviceMemoryProperties(gpu, &memory);
        limits.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
        VkPhysicalDeviceProperties2 props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props.pNext = &limits;
        vkGetPhysicalDeviceProperties2(gpu, &props);
        gpuLimits=props.properties.limits;
        if ((count!=3 && count!=9) || !code || !bytes || bytes%4)
            throw std::runtime_error("Invalid Vulkan ray kernel");
        const unsigned storageCount = count==9 ? 7u : 2u;
        if (storageCount>gpuLimits.maxPerStageDescriptorStorageBuffers ||
            storageCount>gpuLimits.maxDescriptorSetStorageBuffers)
            throw std::runtime_error("Insufficient storage buffer slots for Vulkan rays");
        VkFenceCreateInfo f{};
        f.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        check(vkCreateFence(device,&f,nullptr,&fence));
        VkCommandPoolCreateInfo cp{};
        cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cp.queueFamilyIndex = family;
        check(vkCreateCommandPool(device, &cp, nullptr, &pool));
        VkCommandBufferAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        alloc.commandPool = pool;
        alloc.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device, &alloc, &cmd));
        VkDescriptorSetLayoutBinding bindings[9]{};
        for (unsigned i=0;i<count;++i) {
            bindings[i].binding = i;
            bindings[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                           : VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            if (i==8) bindings[i].descriptorType=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dl{};
        dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dl.bindingCount = count;
        dl.pBindings = bindings;
        check(vkCreateDescriptorSetLayout(device, &dl, nullptr, &layout));
        VkDescriptorPoolSize sizes[] = {{bindings[0].descriptorType, 1},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, storageCount}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1}};
        VkDescriptorPoolCreateInfo dp{};
        dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dp.maxSets = 1;
        dp.poolSizeCount = count==9 ? 3 : 2;
        dp.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(device, &dp, nullptr, &descriptors));
        VkDescriptorSetAllocateInfo ds{};
        ds.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ds.descriptorPool = descriptors;
        ds.descriptorSetCount = 1;
        ds.pSetLayouts = &layout;
        check(vkAllocateDescriptorSets(device, &ds, &set));
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
        VkPipelineLayoutCreateInfo pl{};
        pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &layout;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &pl, nullptr, &pipelineLayout));
        std::vector<std::uint32_t> words(bytes/4);
        std::memcpy(words.data(), code, bytes);
        VkShaderModuleCreateInfo module{};
        module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        module.codeSize = words.size() * 4;
        module.pCode = words.data();
        check(vkCreateShaderModule(device, &module, nullptr, &shader));
        VkComputePipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.layout = pipelineLayout;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = shader;
        ci.stage.pName = "main";
        check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline));
    }
    void bind(const VkDescriptorBufferInfo *buffers, unsigned count) {
        VkWriteDescriptorSetAccelerationStructureKHR as{};
        as.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        as.accelerationStructureCount = 1;
        as.pAccelerationStructures = &tlas.handle;
        VkWriteDescriptorSet writes[9]{};
        for (unsigned i=0;i<count;++i) {
            auto &w = writes[i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
            w.dstBinding = i;
            w.descriptorCount = 1;
            w.descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                 : VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            if (i==8) w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            if (i)
                w.pBufferInfo = &buffers[i - 1];
            else
                w.pNext = &as;
        }
        vkUpdateDescriptorSets(device, count, writes, 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0,
                                nullptr);
    }
};
} // namespace shinkou::render
