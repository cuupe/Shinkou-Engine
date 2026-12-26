#pragma once
#include <vulkan/vulkan.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace shinkou::render {
// Synchronous queries need one slot. Lighting rotates two independent sets of
// recording and host state while keeping the device-local scene on one queue.
class VulkanRayCommands {
  protected:
    VkDevice device{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR limits{};
    VkCommandBuffer cmd{};
    VkDescriptorSetLayout layout{};
    VkDescriptorPool descriptors{};
    VkPipelineLayout pipelineLayout{};
    VkPipeline pipeline{};
    PFN_vkCreateAccelerationStructureKHR createAS{};
    PFN_vkDestroyAccelerationStructureKHR destroyAS{};
    PFN_vkGetAccelerationStructureBuildSizesKHR getSizes{};
    PFN_vkCmdBuildAccelerationStructuresKHR buildAS{};
    PFN_vkGetAccelerationStructureDeviceAddressKHR getAddress{};
    PFN_vkGetBufferDeviceAddress bufferAddress{};
    VkPhysicalDeviceLimits gpuLimits{};
    static constexpr auto inputUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    struct Buffer {
        VkDevice owner{};
        VkBuffer handle{};
        VkDeviceMemory mem{};
        VkDeviceAddress address{};
        VkDeviceSize size{};
        void *mapped{};
        Buffer() = default;
        Buffer(const Buffer &) = delete;
        Buffer(Buffer &&other) noexcept { swap(other); }
        void swap(Buffer &other) noexcept {
            std::swap(owner,other.owner);
            std::swap(handle,other.handle);
            std::swap(mem,other.mem);
            std::swap(address,other.address);
            std::swap(size,other.size);
            std::swap(mapped,other.mapped);
        }
        void reset() noexcept {
            if (mapped) vkUnmapMemory(owner,mem);
            if (handle) vkDestroyBuffer(owner,handle,nullptr);
            if (mem) vkFreeMemory(owner,mem,nullptr);
            handle = {};
            mem = {};
            mapped = nullptr;
            size = address = 0;
        }
        ~Buffer() { reset(); }
    };
    struct Acceleration {
        Buffer storage, scratch;
        VkAccelerationStructureKHR handle{};
    } blas, tlas, dynamicBlas;
    struct Retired {
        Buffer buffer;
        VkAccelerationStructureKHR structure{};
        Retired(Buffer &&old, VkAccelerationStructureKHR as) noexcept
            : buffer(std::move(old)), structure(as) {}
    };
    struct Submission {
        VkCommandPool pool{};
        VkCommandBuffer command{};
        VkDescriptorSet set{};
        VkFence fence{};
        bool pending{};
        Buffer instance;
        std::vector<Retired> retired;
    };
    static constexpr unsigned maxSlots = 2;
    std::array<Submission,maxSlots> slots{};
    unsigned slotCount{1}, activeSlot{}, nextSlot{};

    void release_retired(Submission &slot) noexcept {
        for (auto &old : slot.retired)
            if (old.structure)
                destroyAS(device,old.structure,nullptr);
        slot.retired.clear();
    }
    void retire(Buffer &buffer, VkAccelerationStructureKHR structure={}) {
        // All submissions use the same queue. The most recent pending fence
        // covers every earlier use of a replaced stream, scratch buffer or AS.
        for (unsigned i=1;i<=slotCount;++i) {
            auto &slot=slots[(nextSlot+slotCount-i)%slotCount];
            if (!slot.pending) continue;
            slot.retired.emplace_back(std::move(buffer),structure);
            return;
        }
        if (structure) destroyAS(device,structure,nullptr);
        buffer.reset();
    }
    static void check(VkResult code) {
        if (code != VK_SUCCESS)
            throw std::runtime_error("Vulkan ray query result " + std::to_string(code));
    }
    void reserve(Buffer &target, VkDeviceSize bytes, VkBufferUsageFlags usage, bool host=false,
                 bool buildScratch=false) {
        // Only descriptors are subject to maxStorageBufferRange. AS scratch
        // is consumed exclusively by device address at the queried build size.
        if (!bytes || (!buildScratch && (usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
                       bytes>gpuLimits.maxStorageBufferRange))
            throw std::runtime_error("Invalid Vulkan ray buffer size");
        if (target.size >= bytes) return;
        Buffer out;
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
        const auto findType = [&](VkMemoryPropertyFlags properties) {
            for (unsigned i=0; i<memory.memoryTypeCount; ++i)
                if ((req.memoryTypeBits & (1u << i)) &&
                    (memory.memoryTypes[i].propertyFlags & properties) == properties)
                    return i;
            return memory.memoryTypeCount;
        };
        const bool readback = host && (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        alloc.memoryTypeIndex = findType(readback ? wanted | VK_MEMORY_PROPERTY_HOST_CACHED_BIT
                                                  : wanted);
        if (readback && alloc.memoryTypeIndex == memory.memoryTypeCount)
            alloc.memoryTypeIndex = findType(wanted);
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
        // Host buffers are private to the already-fenced active slot.
        if (target.handle && !host) retire(target);
        target.swap(out);
    }
    void upload(Buffer &out, const void *data, VkDeviceSize bytes, VkBufferUsageFlags usage) {
        reserve(out,bytes,usage,true);
        if (!out.mapped) check(vkMapMemory(device,out.mem,0,out.size,0,&out.mapped));
        std::memcpy(out.mapped,data,size_t(bytes));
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
            if (as.handle) retire(as.storage,as.handle);
            as.handle = {};
            reserve(as.storage,sizes.accelerationStructureSize,
                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
            VkAccelerationStructureCreateInfoKHR create{};
            create.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
            create.buffer = as.storage.handle;
            create.size = as.storage.size;
            create.type = info.type;
            // Keep the member empty on failure. The next frame may retry the
            // build with this allocation, and teardown only owns valid handles.
            VkAccelerationStructureKHR created{};
            check(createAS(device,&create,nullptr,&created));
            as.handle = created;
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
            if (scratchBytes > UINT64_MAX-mask)
                throw std::runtime_error("Vulkan AS scratch size overflow");
            reserve(as.scratch,scratchBytes+mask,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,false,true);
            info.scratchData.deviceAddress = (as.scratch.address+mask)&~mask;
        }
        buildAS(cmd,1,&info,&ranges);
        barrier(VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    }
    void build_top(unsigned prefixGeometries=0) {
        const unsigned count=prefixGeometries ? 2u : 1u;
        if (count>limits.maxInstanceCount || prefixGeometries>0xffffffu)
            throw std::runtime_error("Invalid Vulkan ray instance count or geometry base");
        VkAccelerationStructureInstanceKHR models[2]{};
        for (unsigned i=0;i<count;++i) {
            VkAccelerationStructureDeviceAddressInfoKHR address{};
            address.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
            address.accelerationStructure = prefixGeometries && !i ? dynamicBlas.handle : blas.handle;
            auto &model=models[i];
            for (int axis=0;axis<3;++axis)
                model.transform.matrix[axis][axis] = 1;
            model.mask = 255;
            model.instanceCustomIndex = i ? prefixGeometries : 0;
            model.accelerationStructureReference = getAddress(device, &address);
            if (!model.accelerationStructureReference)
                throw std::runtime_error("Missing Vulkan BLAS address");
        }
        auto &instance=slots[activeSlot].instance;
        upload(instance,models,count*sizeof(models[0]),inputUsage);
        VkAccelerationStructureGeometryKHR top{};
        top.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        top.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        top.geometry.instances.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        top.geometry.instances.data.deviceAddress = instance.address;
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount=count;
        build(tlas,&top,1,&count,&range);
    }
    VkResult wait_for(Submission &slot) noexcept {
        if (!slot.pending) return VK_SUCCESS;
        auto result=vkWaitForFences(device,1,&slot.fence,VK_TRUE,UINT64_MAX);
        if (result==VK_SUCCESS) {
            slot.pending=false;
            release_retired(slot);
        }
        return result;
    }
    VkResult wait() noexcept { return wait_for(slots[activeSlot]); }
    void wait_all() noexcept {
        for (auto &slot : slots) wait_for(slot);
    }
    void begin() {
        activeSlot=nextSlot;
        check(wait());
        auto &slot=slots[activeSlot];
        cmd=slot.command;
        check(vkResetCommandPool(device, slot.pool, 0));
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cmd, &begin));
    }
    void submit(VkQueue queue) {
        auto &slot=slots[activeSlot];
        check(vkEndCommandBuffer(cmd));
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        check(vkResetFences(device,1,&slot.fence));
        check(vkQueueSubmit(queue,1,&submit,slot.fence));
        slot.pending=true;
        nextSlot=(activeSlot+1)%slotCount;
    }
    ~VulkanRayCommands() {
        if (!device)
            return;
        wait_all();
        for (auto &slot : slots) {
            release_retired(slot);
            if (slot.fence) vkDestroyFence(device,slot.fence,nullptr);
            if (slot.pool) vkDestroyCommandPool(device,slot.pool,nullptr);
        }
        if (pipeline)
            vkDestroyPipeline(device, pipeline, nullptr);
        if (pipelineLayout)
            vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        if (descriptors)
            vkDestroyDescriptorPool(device, descriptors, nullptr);
        if (layout)
            vkDestroyDescriptorSetLayout(device, layout, nullptr);
        if (tlas.handle) destroyAS(device,tlas.handle,nullptr);
        if (dynamicBlas.handle) destroyAS(device,dynamicBlas.handle,nullptr);
        if (blas.handle) destroyAS(device,blas.handle,nullptr);
    }
    void initialize_kernel(VkDevice d, VkPhysicalDevice gpu, unsigned family,
                           const void *code, size_t bytes, unsigned count, unsigned submissions=1) {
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
        if ((count!=3 && count!=9) || !code || !bytes || bytes%4 ||
            !submissions || submissions>maxSlots)
            throw std::runtime_error("Invalid Vulkan ray kernel");
        slotCount=submissions;
        const unsigned storageCount = count==9 ? 7u : 2u;
        if (storageCount>gpuLimits.maxPerStageDescriptorStorageBuffers ||
            storageCount>gpuLimits.maxDescriptorSetStorageBuffers)
            throw std::runtime_error("Insufficient storage buffer slots for Vulkan rays");
        VkFenceCreateInfo f{};
        f.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkCommandPoolCreateInfo cp{};
        cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cp.queueFamilyIndex = family;
        VkCommandBufferAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        alloc.commandBufferCount = 1;
        for (unsigned i=0;i<slotCount;++i) {
            auto &slot=slots[i];
            check(vkCreateFence(device,&f,nullptr,&slot.fence));
            check(vkCreateCommandPool(device,&cp,nullptr,&slot.pool));
            alloc.commandPool=slot.pool;
            check(vkAllocateCommandBuffers(device,&alloc,&slot.command));
        }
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
        VkDescriptorPoolSize sizes[] = {{bindings[0].descriptorType, slotCount},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, storageCount*slotCount},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,slotCount}};
        VkDescriptorPoolCreateInfo dp{};
        dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dp.maxSets = slotCount;
        dp.poolSizeCount = count==9 ? 3 : 2;
        dp.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(device, &dp, nullptr, &descriptors));
        VkDescriptorSetAllocateInfo ds{};
        ds.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ds.descriptorPool = descriptors;
        ds.descriptorSetCount = 1;
        ds.pSetLayouts = &layout;
        for (unsigned i=0;i<slotCount;++i)
            check(vkAllocateDescriptorSets(device,&ds,&slots[i].set));
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
        VkPipelineLayoutCreateInfo pl{};
        pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &layout;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &pl, nullptr, &pipelineLayout));
        pipeline = create_kernel_pipeline(code, bytes);
    }
    VkPipeline create_kernel_pipeline(const void *code, size_t bytes) const {
        if (!code || !bytes || bytes%4)
            throw std::runtime_error("Invalid Vulkan ray shader");
        // Embedded byte arrays need not have SPIR-V word alignment.
        std::vector<std::uint32_t> words(bytes/4);
        std::memcpy(words.data(), code, bytes);
        VkShaderModuleCreateInfo module{};
        module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        module.codeSize = words.size() * 4;
        module.pCode = words.data();
        VkShaderModule shader{};
        check(vkCreateShaderModule(device, &module, nullptr, &shader));
        VkComputePipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.layout = pipelineLayout;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = shader;
        ci.stage.pName = "main";
        VkPipeline created{};
        const auto status = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &created);
        vkDestroyShaderModule(device, shader, nullptr);
        check(status);
        return created;
    }
    void bind(const VkDescriptorBufferInfo *buffers, unsigned count, VkPipeline selected = VK_NULL_HANDLE) {
        const auto set=slots[activeSlot].set;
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
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, selected ? selected : pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0,
                                nullptr);
    }
};
} // namespace shinkou::render
