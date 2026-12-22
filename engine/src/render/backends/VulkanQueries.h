#pragma once
#include "shinkou/render/GpuFeatures.h"
#include <cstring>
#ifdef SHINKOU_RAY_SPIRV
#include "RaySpirv.h"
#endif
#include <stdexcept>
#include "VulkanRayCommands.h"

namespace shinkou::render {
class VulkanQueries : private VulkanRayCommands {
    Buffer vertices, input, output;
    std::uint64_t revision{};
    void build_scene(const RayScene &scene) {
        const auto &tri = scene.triangles();
        if (tri.size() > limits.maxPrimitiveCount)
            throw std::runtime_error("ray geometry exceeds Vulkan limit");
        upload(vertices,tri.data(),tri.size()*sizeof(RayTriangle),inputUsage);
        VkAccelerationStructureGeometryKHR mesh{};
        mesh.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        mesh.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        mesh.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        auto &g = mesh.geometry.triangles;
        g.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        g.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        g.vertexData.deviceAddress = vertices.address;
        g.vertexStride = 12;
        g.maxVertex = unsigned(tri.size() * 3 - 1);
        g.indexType = VK_INDEX_TYPE_NONE_KHR;
        const auto count=unsigned(tri.size());
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount=count;
        build(blas,&mesh,1,&count,&range);
        build_top();
    }
  public:
    ~VulkanQueries() { wait(); }
    void initialize(VkDevice d, VkPhysicalDevice gpu, unsigned family) {
#ifdef SHINKOU_RAY_SPIRV
        initialize_kernel(d,gpu,family,shinkouRaySpirv,sizeof(shinkouRaySpirv),3);
#else
        (void)d; (void)gpu; (void)family;
        throw std::runtime_error("Vulkan ray query kernel unavailable");
#endif
    }
    void trace(VkQueue queue, const RayScene &scene, const std::vector<TraceRay> &rays,
               std::vector<RayHit> &hits) {
        begin();
        if (revision != scene.revision())
            build_scene(scene);
        const auto count = unsigned(rays.size());
        const auto bytes = count * sizeof(RayHit);
        upload(input,rays.data(),count*sizeof(TraceRay),VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        reserve(output,bytes,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,true);
        const VkDescriptorBufferInfo buffers[]={{input.handle,0,count*sizeof(TraceRay)},
                                                 {output.handle,0,bytes}};
        bind(buffers,3);
        vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &count);
        vkCmdDispatch(cmd, (count + 63) / 64, 1, 1);
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
        submit(queue);
        check(wait());
        revision = scene.revision();
        hits.resize(count);
        void *ptr{};
        check(vkMapMemory(device, output.mem, 0, bytes, 0, &ptr));
        std::memcpy(hits.data(), ptr, bytes);
        vkUnmapMemory(device, output.mem);
    }
};
} // namespace shinkou::render
