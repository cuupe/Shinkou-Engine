#pragma once
#include "RayLightingScene.h"
#include "VulkanRayCommands.h"
#ifdef SHINKOU_RAY_SPIRV
#include "LightingSpirv.h"
#endif

namespace shinkou::render {
struct VulkanRayTarget : NativeRayProvider {
    virtual void copy_ray_buffer(VkBuffer, std::shared_ptr<void>, ResourceHandle,
                                 unsigned, unsigned, unsigned) = 0;
};

class VulkanLighting final : public DxrLighting {
    struct Kernel : VulkanRayCommands, ray_detail::LightingScene {
        using ray_detail::LightingScene::prepare;
        struct StreamBuffer { Buffer gpu, upload; };
        StreamBuffer vertices, indices, ranges, atlas;
        Buffer surfaces, lightData, camera, readback;
        std::shared_ptr<Buffer> result;
        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> offsets;
        std::vector<unsigned> counts;
        VkQueue queue{};
        VkDeviceSize counterOffset{}, counterBytes{};
        unsigned rowPixels{};
        bool graphOutput{};

        Kernel(VkDevice d, VkPhysicalDevice gpu, unsigned family, VkQueue q) : queue(q) {
#ifdef SHINKOU_RAY_SPIRV
            initialize_kernel(d,gpu,family,shinkouLightingSpirv,sizeof(shinkouLightingSpirv),9);
#else
            (void)d; (void)gpu; (void)family;
            throw std::runtime_error("Vulkan lighting SPIR-V unavailable");
#endif
        }
        ~Kernel() { wait(); }

        template<class T> void stage(StreamBuffer &stream, const std::vector<T> &v,
                                     VkBufferUsageFlags extra=0) {
            const auto bytes=sizeof(T)*v.size();
            reserve(stream.gpu,bytes,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT | extra);
            upload(stream.upload,v.data(),bytes,VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            const VkBufferCopy copy{0,0,bytes};
            vkCmdCopyBuffer(cmd,stream.upload.handle,stream.gpu.handle,1,&copy);
        }

        void build_scene() {
            const auto n = unsigned(ranges_.size());
            if (n>limits.maxGeometryCount || indexData_.size()/3>limits.maxPrimitiveCount)
                throw std::runtime_error("Scene exceeds Vulkan acceleration structure limits");
            geometries.resize(n);
            offsets.resize(n);
            counts.resize(n);
            for (unsigned i=0;i<n;++i) {
                auto &mesh=geometries[i];
                mesh.sType=VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
                mesh.geometryType=VK_GEOMETRY_TYPE_TRIANGLES_KHR;
                mesh.flags=ranges_[i].opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
                auto &g=mesh.geometry.triangles;
                g.sType=VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
                g.vertexFormat=VK_FORMAT_R32G32B32_SFLOAT;
                g.vertexData.deviceAddress=vertices.gpu.address;
                g.vertexStride=sizeof(PbrMeshVertex);
                g.maxVertex=unsigned(vertexData_.size()-1);
                g.indexType=VK_INDEX_TYPE_UINT32;
                g.indexData.deviceAddress=indices.gpu.address;
                const auto first=ranges_[i].firstTriangle;
                const auto end=i+1<n ? ranges_[i+1].firstTriangle : unsigned(indexData_.size()/3);
                counts[i]=end-first;
                offsets[i]={counts[i],first*12u,0,0};
            }
            build(blas,geometries.data(),n,counts.data(),offsets.data(),true,refit);
            build_top();
        }

        void counters(RayLightingStats &stats) noexcept {
            if (!stats.primary || !counterBytes || wait()!=VK_SUCCESS) return;
            void *mapped{};
            if (vkMapMemory(device,readback.mem,0,counterOffset+counterBytes,0,&mapped)!=VK_SUCCESS)
                return;
            const auto *c=reinterpret_cast<const unsigned *>(
                static_cast<const std::uint8_t *>(mapped)+counterOffset);
            stats.hits=stats.reflections=stats.visibility=0;
            for (VkDeviceSize i=0;i<counterBytes;i+=16,c+=4) {
                stats.hits+=c[0];
                stats.reflections+=c[1];
                stats.visibility+=c[2];
            }
            vkUnmapMemory(device,readback.mem);
        }

        void execute(TextureDesc &output, RayLightingStats &stats, bool transfer) {
            const unsigned gx=(params.w+7)/8, gy=(params.h+7)/8;
            rowPixels=(params.w+31u)&~31u;
            const VkDeviceSize pixels=VkDeviceSize(rowPixels)*params.h*8;
            counterBytes=VkDeviceSize(gx)*gy*16;
            counterOffset=transfer ? 0 : pixels;
            const VkDeviceSize bytes=pixels+counterBytes+
                (params.indirect>0 ? ray_detail::probeCount*24 : 0);
            begin();
            // The previous graph may still read this buffer for its texture copy.
            // Submissions share the graphics queue. Keep the wait on the GPU.
            if (!result || result->size<bytes) {
                result=std::make_shared<Buffer>();
                reserve(*result,bytes,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            } else {
                barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT);
            }
            reserve(readback,counterOffset+counterBytes,VK_BUFFER_USAGE_TRANSFER_DST_BIT,true);
            if (newIndices) {
                stage(indices,indexData_,inputUsage);
                stage(ranges,ranges_);
            }
            if (newVertices) stage(vertices,vertexData_,inputUsage);
            if (dirtyAtlas_) stage(atlas,atlas_);
            if (rebuild || dirtyAtlas_) {
                barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
            }
            if (rebuild) build_scene();
            upload(camera,&params,sizeof(params),VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
            upload(surfaces,surfaces_.data(),surfaces_.size()*sizeof(ray_detail::Surface),
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            upload(lightData,lights.data(),lights.size()*sizeof(GpuLightData),VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            const VkDescriptorBufferInfo buffers[]={
                {vertices.gpu.handle,0,VK_WHOLE_SIZE},{indices.gpu.handle,0,VK_WHOLE_SIZE},
                {ranges.gpu.handle,0,VK_WHOLE_SIZE},{surfaces.handle,0,VK_WHOLE_SIZE},
                {atlas.gpu.handle,0,VK_WHOLE_SIZE},{lightData.handle,0,VK_WHOLE_SIZE},
                {result->handle,0,bytes},{camera.handle,0,sizeof(params)}};
            bind(buffers,9);
            const auto pass=[&](unsigned value) {
                vkCmdPushConstants(cmd,pipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,4,&value);
            };
            if (params.indirect>0) {
                pass(1);
                vkCmdDispatch(cmd,ray_detail::gridX,ray_detail::gridY,ray_detail::gridZ);
                barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
            }
            pass(0);
            vkCmdDispatch(cmd,gx,gy,1);
            barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
            // The graph consumes HDR on the GPU. Direct callers explicitly
            // requesting a TextureDesc also get tightly packed host pixels.
            VkBufferCopy copy{transfer ? pixels : 0,0,counterOffset+counterBytes};
            vkCmdCopyBuffer(cmd,result->handle,readback.handle,1,&copy);
            barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
            submit(queue);
            commit(output,stats,RayExecution::VulkanRayQuery);
            graphOutput=stats.gpuTransfer=transfer;
            if (transfer) return;
            check(wait());
            const auto stride=size_t(params.w)*8;
            output.initialData.resize(stride*params.h);
            void *mapped{};
            check(vkMapMemory(device,readback.mem,0,pixels,0,&mapped));
            for (unsigned y=0;y<params.h;++y)
                std::memcpy(output.initialData.data()+y*stride,
                            static_cast<const char *>(mapped)+size_t(y)*rowPixels*8,stride);
            vkUnmapMemory(device,readback.mem);
            counters(stats);
        }
        void copy(VulkanRayTarget &target,ResourceHandle dst) {
            if (!graphOutput || !result) throw std::runtime_error("Missing Vulkan ray output");
            target.copy_ray_buffer(result->handle,result,dst,params.w,params.h,rowPixels);
        }
    };

    VulkanRayTarget *owner_;
    std::unique_ptr<Kernel> gpu_;

  public:
    VulkanLighting(VulkanRayTarget &owner,VkDevice d,VkPhysicalDevice gpu,unsigned family,VkQueue q)
        : owner_(&owner),gpu_(std::make_unique<Kernel>(d,gpu,family,q)) {}
    // A pipeline may outlive the backend across device recovery.
    void detach() noexcept { gpu_.reset(); owner_=nullptr; }
    bool belongs_to(const IRenderBackend &backend) const noexcept override {
        return gpu_ && dynamic_cast<const VulkanRayTarget *>(&backend)==owner_;
    }
    bool native_transfer() const noexcept override { return true; }
    void copy_to(IRenderBackend &backend, ResourceHandle handle) override {
        if (!belongs_to(backend)) throw std::runtime_error("Stale Vulkan ray lighting device");
        gpu_->copy(*owner_,handle);
    }
    void resolve_counters(RayLightingStats &stats) noexcept override {
        if (gpu_) gpu_->counters(stats);
    }
    bool render(Renderer &r,const RenderScene &scene,const RayMaterials &library,
                const RenderView &view,const RayLightingSettings &s,unsigned width,
                unsigned height,TextureDesc &output,RayLightingStats &stats,
                std::string &error,bool allowTransfer) override {
        try {
            if (!gpu_) throw std::runtime_error("Vulkan ray lighting device lost");
            if (gpu_->prepare(r,scene,library,view,s,width,height))
                gpu_->execute(output,stats,allowTransfer);
            return true;
        } catch (const std::exception &e) {
            error=e.what();
            return false;
        }
    }
};
} // namespace shinkou::render
