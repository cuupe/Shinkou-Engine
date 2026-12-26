#pragma once
#include "RayLightingCache.h"
#include "VulkanRayCommands.h"
#ifdef SHINKOU_RAY_SPIRV
#include "LightingSpirv.h"
#include "LightingOpaqueSpirv.h"
#endif

namespace shinkou::render {
struct VulkanRayTarget : NativeRayProvider {
    virtual bool create_ray_view(VkBuffer, std::shared_ptr<void>, ResourceHandle, std::size_t) = 0;
};

class VulkanLighting final : public DxrLighting {
    struct Kernel : VulkanRayCommands, ray_detail::LightingScene {
        using ray_detail::LightingScene::prepare;
        struct LightingFrame {
            Buffer vertices, indices, ranges, atlas;
            Buffer surfaces, lightData, camera, readback;
            std::uint64_t surfaceVersion{};
            // A skipped / failed graph might never acquire its own reference.
            // Retain the dispatch output at least through the producer fence.
            std::shared_ptr<Buffer> output;
            VkDeviceSize counterOffset{}, counterBytes{};
            unsigned height{}, rowPixels{};
            bool graphOutput{}, fullSplitUpload{};
        };
        std::array<LightingFrame,maxSlots> frames;
        struct GeometryLayout {
            unsigned split{}, prefixVertices{}, geometries{}, firstStatic{};
            size_t vertexCount{}, indexCount{};
        } committedLayout;
        ray_detail::LightingBlasPolicy buildPolicy;
        unsigned staticScratchSlot{UINT32_MAX};
        ray_detail::IrradianceCache irradiance;
        Buffer vertices, indices, ranges, atlas;
        std::shared_ptr<Buffer> result;
        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> offsets;
        std::vector<unsigned> counts;
        VkQueue queue{};
        ray_detail::BuildRetirement retirement;
        VkPipeline opaquePipeline{};
        bool opaqueAttempted{};

        Kernel(VkDevice d, VkPhysicalDevice gpu, unsigned family, VkQueue q) : queue(q) {
#ifdef SHINKOU_RAY_SPIRV
            initialize_kernel(d,gpu,family,shinkouLightingSpirv,sizeof(shinkouLightingSpirv),9,
                              maxSlots);
#else
            (void)d; (void)gpu; (void)family;
            throw std::runtime_error("Vulkan lighting SPIR-V unavailable");
#endif
        }
        ~Kernel() {
            wait_all();
            if (opaquePipeline) vkDestroyPipeline(device, opaquePipeline, nullptr);
        }

        VkPipeline lighting_pipeline() {
#ifdef SHINKOU_RAY_SPIRV
            // Both slots may still reference the other variant. Keep both
            // alive and choose once per dispatch pair, including probe rays.
            if (allOpaque_) {
                if (!opaqueAttempted) {
                    opaqueAttempted = true;
                    try {
                        opaquePipeline = create_kernel_pipeline(shinkouLightingOpaqueSpirv,
                                                               sizeof(shinkouLightingOpaqueSpirv));
                    } catch (const std::exception &) {
                        // An optional specialization must not disable ray
                        // tracing or trigger a compiler retry on every frame.
                        return pipeline;
                    }
                }
                if (opaquePipeline) return opaquePipeline;
            }
#endif
            return pipeline;
        }

        template<class T> void stage(Buffer &gpu, Buffer &staging, const std::vector<T> &v,
                                     VkBufferUsageFlags extra=0, size_t prefix=0) {
            // A prefix upload must preserve both the rest of the vertex data
            // and the device address used to build the static hierarchy.
            if (prefix && (prefix>v.size() || gpu.size<sizeof(T)*v.size()))
                throw std::runtime_error("Invalid Vulkan ray vertex prefix");
            const auto bytes=sizeof(T)*(prefix ? prefix : v.size());
            if (!prefix)
                reserve(gpu,bytes,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                        VK_BUFFER_USAGE_TRANSFER_DST_BIT | extra);
            upload(staging,v.data(),bytes,VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            const VkBufferCopy copy{0,0,bytes};
            vkCmdCopyBuffer(cmd,staging.handle,gpu.handle,1,&copy);
        }

        GeometryLayout prepare_layout() {
            const auto n = geometry_count();
            const auto split = splitGeometryCount_;
            const auto triangles = unsigned(indexData_.size()/3);
            if (!n || split>=n || split>0xffffffu || split>limits.maxGeometryCount ||
                n-split>limits.maxGeometryCount || (split && limits.maxInstanceCount<2))
                throw std::runtime_error("Scene exceeds Vulkan acceleration structure limits");
            const auto firstStatic = split ? geometry_data()[split].firstTriangle : 0u;
            if (split && (!dynamicVertexCount_ || dynamicVertexCount_>=vertexData_.size() ||
                          !firstStatic || firstStatic>=triangles))
                throw std::runtime_error("Invalid Vulkan dynamic/static partition");
            if (firstStatic>triangles || firstStatic>limits.maxPrimitiveCount ||
                triangles-firstStatic>limits.maxPrimitiveCount)
                throw std::runtime_error("Scene exceeds Vulkan ray primitive limits");
            const auto &old=committedLayout;
            const bool same=split==old.split && dynamicVertexCount_==old.prefixVertices &&
                n==old.geometries && firstStatic==old.firstStatic &&
                vertexData_.size()==old.vertexCount && indexData_.size()==old.indexCount;
            if (prefixOnly_) {
                if (!split || !same || newIndices || !newVertices || !rebuild ||
                    !dynamicBlas.handle || !blas.handle || !tlas.handle || !indices.handle ||
                    !vertices.handle || !ranges.handle)
                    throw std::runtime_error("Vulkan vertex prefix has no matching static scene");
            } else if ((split || old.split) && (!same || newIndices)) {
                // Changing the partition can change instance IDs even when
                // the global index stream itself is byte-identical.
                rebuild=newIndices=newVertices=true;
                refit=false;
            }
            return {split,dynamicVertexCount_,n,firstStatic,vertexData_.size(),indexData_.size()};
        }

        void build_scene() {
            const auto n=geometry_count(), split=splitGeometryCount_;
            const auto &descriptors=geometry_data();
            const auto triangles=unsigned(indexData_.size()/3);
            // All indices and primitive offsets stay global. The second
            // instance adds the geometry base only when looking up a hit.
            const auto changed = prefixOnly_ ? split : n;
            geometries.resize(changed);
            offsets.resize(changed);
            counts.resize(changed);
            for (unsigned i=0;i<changed;++i) {
                auto &mesh=geometries[i];
                mesh.sType=VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
                mesh.geometryType=VK_GEOMETRY_TYPE_TRIANGLES_KHR;
                mesh.flags=(descriptors[i].opaque & 1u) ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
                auto &g=mesh.geometry.triangles;
                g.sType=VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
                g.vertexFormat=VK_FORMAT_R32G32B32_SFLOAT;
                g.vertexData.deviceAddress=vertices.address;
                g.vertexStride=sizeof(PbrMeshVertex);
                g.maxVertex=i<split ? dynamicVertexCount_-1 : unsigned(vertexData_.size()-1);
                g.indexType=VK_INDEX_TYPE_UINT32;
                g.indexData.deviceAddress=indices.address;
                const auto first=descriptors[i].firstTriangle;
                const auto end=i+1<n ? descriptors[i+1].firstTriangle : triangles;
                counts[i]=end-first;
                offsets[i]={counts[i],first*12u,0,0};
            }
            if (split) {
                buildPolicy={};
                refit=prefixOnly_ && refit;
                build(dynamicBlas,geometries.data(),split,counts.data(),offsets.data(),true,refit);
                // Even a periodic rebuild of the moving prefix leaves the
                // much larger static BLAS and its FAST_TRACE layout intact.
                if (!prefixOnly_)
                    build(blas,geometries.data()+split,n-split,counts.data()+split,offsets.data()+split);
            } else {
                if (dynamicBlas.storage.handle) {
                    retire(dynamicBlas.storage,dynamicBlas.handle);
                    dynamicBlas.handle={};
                }
                if (dynamicBlas.scratch.handle) retire(dynamicBlas.scratch);
                buildPolicy.begin_build(blas.handle!=VK_NULL_HANDLE,indexData_.size(),activeSlot,refit);
                build(blas,geometries.data(),n,counts.data(),offsets.data(),buildPolicy.updateable,refit);
            }
            build_top(split);
        }

        void counters(RayLightingStats &stats) noexcept {
            const auto &frame=frames[activeSlot];
            if (!stats.primary || !frame.counterBytes || wait()!=VK_SUCCESS) return;
            void *mapped{};
            if (vkMapMemory(device,frame.readback.mem,0,frame.counterOffset+frame.counterBytes,
                            0,&mapped)!=VK_SUCCESS)
                return;
            const auto *c=reinterpret_cast<const unsigned *>(
                static_cast<const std::uint8_t *>(mapped)+frame.counterOffset);
            stats.hits=stats.reflections=stats.visibility=0;
            for (VkDeviceSize i=0;i<frame.counterBytes;i+=16,c+=4) {
                stats.hits+=c[0];
                stats.reflections+=c[1];
                stats.visibility+=c[2];
            }
            vkUnmapMemory(device,frame.readback.mem);
        }

        void execute(TextureDesc &output, RayLightingStats &stats, bool transfer) {
            const auto sceneLayout=prepare_layout();
            const auto selected=lighting_pipeline();
            begin();
            auto &frame=frames[activeSlot];
            // For split geometry the suffix only uses construction scratch
            // during a full build. Subsequent frames can keep refitting the
            // prefix while we reclaim the large upload and scratch allocations.
            const bool fullUploadDone = frame.fullSplitUpload && (!rebuild || prefixOnly_);
            const bool staticScratchDone = staticScratchSlot == activeSlot && (!rebuild || prefixOnly_);
            if (staticScratchSlot == activeSlot) staticScratchSlot = UINT32_MAX;
            if (fullUploadDone) {
                if (staticScratchDone) retirement.release(frame.vertices, frame.indices, frame.ranges, blas.scratch);
                else retirement.release(frame.vertices, frame.indices, frame.ranges);
                frame.fullSplitUpload = false;
            } else if (staticScratchDone) {
                blas.scratch.reset();
            }
            // begin() completed the slot which issued the static build. No
            // following trace reads staging or the construction scratch.
            if (buildPolicy.release_static_build(activeSlot,rebuild)) {
                retirement.release(frame.vertices, frame.indices, frame.ranges, blas.scratch, tlas.scratch);
                decltype(geometries){}.swap(geometries);
                decltype(offsets){}.swap(offsets);
                decltype(counts){}.swap(counts);
            }
            if (!dirtyAtlas_) frame.atlas.reset();
            frame.graphOutput=false;
            frame.height=params.h;
            const unsigned gx=(params.w+7)/8, gy=(params.h+7)/8;
            frame.rowPixels=(params.w+31u)&~31u;
            const VkDeviceSize pixels=VkDeviceSize(frame.rowPixels)*params.h*8;
            frame.counterBytes=VkDeviceSize(gx)*gy*16;
            frame.counterOffset=transfer ? 0 : pixels;
            const VkDeviceSize bytes=pixels+frame.counterBytes+
                (params.indirect>0 ? ray_detail::probeCount*24 : 0);
            const bool reuseProbes = irradiance.reuse(params,lights,surfaces_,surfaceVersion_,
                rebuild || dirtyAtlas_ || !result || result->size<bytes);
            // Ray dispatches and graph reads run on the same graphics queue.
            // Prior shader/AS reads must finish before geometry overwrites
            // and in-place refits. Publish prior writes for scratch reuse.
            if (result && (rebuild || dirtyAtlas_)) {
                constexpr auto stages=VK_PIPELINE_STAGE_TRANSFER_BIT |
                    VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                barrier(stages | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_MEMORY_WRITE_BIT,stages,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
            } else if (result && result->size>=bytes) {
                // Static geometry stays read-only. Order both the counter
                // readback and the graph's HDR sampling before reusing the output.
                barrier(VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            }
            if (!result || result->size<bytes) {
                auto larger=std::make_shared<Buffer>();
                reserve(*larger,bytes,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
                result=std::move(larger);
            }
            frame.output=result;
            const auto copyBytes=frame.counterOffset+frame.counterBytes;
            reserve(frame.readback,copyBytes,VK_BUFFER_USAGE_TRANSFER_DST_BIT,true);
            if (newIndices) {
                stage(indices,frame.indices,indexData_,inputUsage);
                stage(ranges,frame.ranges,geometry_data());
            }
            if (newVertices)
                stage(vertices,frame.vertices,vertexData_,inputUsage,
                      prefixOnly_ ? dynamicVertexCount_ : 0);
            if (dirtyAtlas_) stage(atlas,frame.atlas,atlas_);
            if (rebuild || dirtyAtlas_) {
                barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
            }
            if (rebuild) build_scene();
            upload(frame.camera,&params,sizeof(params),VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
            if (frame.surfaceVersion != surfaceVersion_) {
                upload(frame.surfaces,surfaces_.data(),surfaces_.size()*sizeof(ray_detail::Surface),
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
                frame.surfaceVersion = surfaceVersion_;
            }
            upload(frame.lightData,lights.data(),lights.size()*sizeof(GpuLightData),
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            const VkDescriptorBufferInfo buffers[]={
                {vertices.handle,0,VK_WHOLE_SIZE},{indices.handle,0,VK_WHOLE_SIZE},
                {ranges.handle,0,VK_WHOLE_SIZE},{frame.surfaces.handle,0,VK_WHOLE_SIZE},
                {atlas.handle,0,VK_WHOLE_SIZE},{frame.lightData.handle,0,VK_WHOLE_SIZE},
                {result->handle,0,bytes},{frame.camera.handle,0,sizeof(params)}};
            bind(buffers,9,selected);
            const auto pass=[&](unsigned value) {
                vkCmdPushConstants(cmd,pipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,4,&value);
            };
            if (params.indirect>0 && !reuseProbes) {
                pass(1);
                vkCmdDispatch(cmd,ray_detail::gridX,ray_detail::gridY,ray_detail::gridZ);
                barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
            }
            pass(0);
            vkCmdDispatch(cmd,gx,gy,1);
            barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
            // The graph consumes HDR on the GPU. Direct callers explicitly
            // requesting a TextureDesc also get tightly packed host pixels.
            VkBufferCopy copy{transfer ? pixels : 0,0,copyBytes};
            vkCmdCopyBuffer(cmd,result->handle,frame.readback.handle,1,&copy);
            barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
            submit(queue);
            committedLayout=sceneLayout;
            if (rebuild && !prefixOnly_) {
                frame.fullSplitUpload=splitGeometryCount_!=0;
                staticScratchSlot=splitGeometryCount_ ? activeSlot : UINT32_MAX;
            }
            commit(output,stats,RayExecution::VulkanRayQuery);
            stats.reusedIrradiance=reuseProbes;
            if (reuseProbes) stats.indirect=0;
            frame.graphOutput=stats.gpuTransfer=transfer;
            if (transfer) return;
            check(wait());
            const auto stride=size_t(params.w)*8;
            output.initialData.resize(stride*params.h);
            void *mapped{};
            check(vkMapMemory(device,frame.readback.mem,0,pixels,0,&mapped));
            for (unsigned y=0;y<params.h;++y)
                std::memcpy(output.initialData.data()+y*stride,
                            static_cast<const char *>(mapped)+size_t(y)*frame.rowPixels*8,stride);
            vkUnmapMemory(device,frame.readback.mem);
            counters(stats);
        }
        void invalidate() noexcept {
            // A failed recording may already have replaced GPU allocations.
            // The next attempt must upload all streams before it can refit.
            built_=false;
            dirtyAtlas_=true;
            irradiance.invalidate();
        }
        unsigned output_pitch_pixels() const noexcept {
            const auto &frame=frames[activeSlot];
            return frame.graphOutput && frame.output ? frame.rowPixels : 0;
        }
        bool create_view(VulkanRayTarget &target,ResourceHandle dst,std::size_t bytes) {
            const auto &frame=frames[activeSlot];
            return output_pitch_pixels() && bytes == size_t(frame.rowPixels)*frame.height*8 &&
                   target.create_ray_view(frame.output->handle,frame.output,dst,bytes);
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
    unsigned output_pitch_pixels() const noexcept override {
        return gpu_ ? gpu_->output_pitch_pixels() : 0;
    }
    bool create_output_view(IRenderBackend &backend, ResourceHandle handle,
                            const BufferDesc &desc) override {
        return belongs_to(backend) && gpu_->create_view(*owner_,handle,desc.size);
    }
    void copy_to(IRenderBackend &, ResourceHandle) override {
        throw std::runtime_error("Vulkan lighting requires a buffer view");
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
            if (gpu_) gpu_->invalidate();
            error=e.what();
            return false;
        }
    }
};
} // namespace shinkou::render
