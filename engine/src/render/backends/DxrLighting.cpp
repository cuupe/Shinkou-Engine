#include "DxrLighting.h"
#include "shinkou/render/Renderer.h"

#if defined(SHINKOU_PLATFORM_WINDOWS) && defined(SHINKOU_RAY_SHADERS)
#include "DxrQueries.h"
#include "RayLightingCache.h"
#include "Dx12RayTarget.h"
#include "DxrExchange.h"
#include "LightingDxil.h"
#include "LightingOpaqueDxil.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdexcept>

namespace shinkou::render {
namespace {
using namespace ray_detail;

// The presentation device may be D3D11. Match the DXGI LUID explicitly so
// laptops never run the companion queue on a different, integrated adapter.
class NativeLighting final : public DxrLighting, private DxrCommands, private LightingScene {
    Ptr<ID3D12CommandQueue> queue_;
    Ptr<ID3D12PipelineState> opaquePipeline_;
    bool triedOpaquePipeline_{};
    ID3D12PipelineState *lighting_pipeline() noexcept {
        if (!allOpaque_)
            return pipeline.Get();
        // Both PSOs share the same root layout and outlive both command slots.
        // Keep the cutout-capable kernel if this driver rejects the specialization.
        if (!triedOpaquePipeline_) {
            triedOpaquePipeline_ = true;
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = root.Get();
            desc.CS = {shinkouLightingOpaqueDxil, sizeof(shinkouLightingOpaqueDxil)};
            if (FAILED(device->CreateComputePipelineState(
                    &desc, IID_PPV_ARGS(opaquePipeline_.GetAddressOf()))))
                opaquePipeline_.Reset();
        }
        return opaquePipeline_ ? opaquePipeline_.Get() : pipeline.Get();
    }
    // Only CPU-visible memory and command storage need independent copies.
    // Device-local streams, AS and output stay ordered on one direct queue.
    Buffer vertices_, indices_, materialIds_, textures_;
    // In a split scene blas is the updateable prefix. staticBlas_ and its
    // global vertex/index addresses stay valid while only the prefix moves.
    Buffer lowerScratch_, upperScratch_, staticBlas_, result_;
    struct GeometryLayout {
        unsigned split{}, dynamicVertices{}, geometries{};
        size_t vertices{}, indices{};
        bool matches(const GeometryLayout &other) const noexcept {
            return split == other.split && dynamicVertices == other.dynamicVertices &&
                   geometries == other.geometries && vertices == other.vertices &&
                   indices == other.indices;
        }
    } committedLayout_;
    struct LightingSlot {
        Ptr<ID3D12CommandAllocator> allocator;
        Ptr<ID3D12GraphicsCommandList4> commands;
        Buffer vertices, indices, atlas, ranges, instance, materials, lights, camera, readback;
        // reserve() can replace any of these on scene or resolution changes.
        std::array<Buffer, 11> retained;
        bool stagedSplit{};
        DxrExchange exchange;
        UINT64 submitted{}, surfaceVersion{};
    };
    std::array<LightingSlot, 2> slots_{};
    size_t nextSlot_{};
    BuildRetirement retirement_;
    LightingSlot *latest_{};
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries_;
    LightingBlasPolicy buildPolicy_;
    IrradianceCache irradiance_;
    bool native_{};
    std::uint64_t adapter_{};
    bool shared_{}, exchangeAvailable_{true}, signalFailed_{};
    unsigned width_{}, height_{}, pitch_{}, blocks_{};
    size_t pixelBytes_{}, counterOffset_{};
    void wait_for(UINT64 value) {
        if (fence->GetCompletedValue() < value)
            check(fence->SetEventOnCompletion(value,nullptr));
        check(device->GetDeviceRemovedReason());
    }
    LightingSlot &acquire_slot() {
        if (signalFailed_)
            throw std::runtime_error("DXR queue signal failed; recreate the lighting device");
        auto &slot = slots_[nextSlot_];
        wait_for(slot.submitted);
        slot.retained = {};
        slot.atlas.Reset();
        allocator = slot.allocator;
        list = slot.commands;
        return slot;
    }
    void submit(LightingSlot &slot) {
        ID3D12CommandList *lists[] = {list.Get()};
        queue_->ExecuteCommandLists(1, lists);
        const auto hr = queue_->Signal(fence.Get(), serial+1);
        signalFailed_ = FAILED(hr);
        check(hr);
        slot.submitted = ++serial;
    }
    void finish() {
        wait_for(serial);
    }
    void read_pixels(std::vector<std::uint8_t> &output) {
        finish();
        const size_t row = size_t(width_)*8;
        output.resize(row*height_);
        void *mapped{};
        D3D12_RANGE read{0,pixelBytes_}, written{};
        check(latest_->readback->Map(0,&read,&mapped));
        for (unsigned y=0; y<height_; ++y)
            std::memcpy(output.data()+row*y,static_cast<const char *>(mapped)+size_t(pitch_)*y,row);
        latest_->readback->Unmap(0,&written);
    }
    bool belongs_to(const IRenderBackend &b) const noexcept override {
        if (native_) {
            auto *sink = dynamic_cast<const Dx12RayTarget *>(&b);
            return sink && sink->ray_queue() == queue_.Get();
        }
        const auto caps = b.capabilities();
        return caps.api==BackendApi::DirectX11 && caps.hardware.adapter.luid==adapter_;
    }
    unsigned output_pitch_pixels() const noexcept override {
        return native_ && shared_ && latest_ ? pitch_ / 8 : 0;
    }
    bool create_output_view(IRenderBackend &backend, ResourceHandle handle,
                            const BufferDesc &desc) override {
        return output_pitch_pixels() && belongs_to(backend) && desc.size == pixelBytes_ &&
               dynamic_cast<Dx12RayTarget &>(backend).create_ray_view(result_.Get(),handle,desc.size);
    }
    void copy_to(IRenderBackend &backend, ResourceHandle handle) override {
        if (!latest_)
            throw std::runtime_error("No completed DXR lighting submission");
        if (native_) throw std::runtime_error("Native DX12 lighting requires a buffer view");
        if (shared_ && latest_->exchange.copy(backend,handle)) return;
        // Some DX11 runtimes expose the adapter but cannot open NT shared
        // resources. Recover this very frame, then use the portable path.
        finish();
        exchangeAvailable_ = false;
        counterOffset_ = pixelBytes_;
        const size_t total = pixelBytes_+size_t(blocks_)*16;
        reserve(latest_->readback,total,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        check(allocator->Reset());
        check(list->Reset(allocator.Get(),nullptr));
        // A separate submission promotes the completed result from COMMON.
        list->CopyBufferRegion(latest_->readback.Get(),0,result_.Get(),0,total);
        check(list->Close());
        submit(*latest_);
        shared_ = false;
        std::vector<std::uint8_t> pixels;
        read_pixels(pixels);
        if (!backend.update_texture({handle,0,0,width_,height_,size_t(width_)*8,std::move(pixels)}))
            throw std::runtime_error("DXR texture transfer failed");
    }
    void resolve_counters(RayLightingStats &stats) noexcept override {
        if (stats.primary==0 || !latest_ || !latest_->readback) return;
        // Map diagnostic data only on an explicit statistics request.
        if ((fence->GetCompletedValue()<serial &&
             FAILED(fence->SetEventOnCompletion(serial,nullptr))) ||
            FAILED(device->GetDeviceRemovedReason())) return;
        void *mapped{};
        D3D12_RANGE range{counterOffset_,counterOffset_+size_t(blocks_)*16};
        if (FAILED(latest_->readback->Map(0,&range,&mapped))) return;
        auto *c = reinterpret_cast<const unsigned *>(static_cast<const char *>(mapped)+counterOffset_);
        stats.hits = stats.reflections = stats.visibility = 0;
        for (unsigned i=0; i<blocks_; ++i,c+=4) {
            stats.hits += c[0];
            stats.reflections += c[1];
            stats.visibility += c[2];
        }
        D3D12_RANGE empty{};
        latest_->readback->Unmap(0,&empty);
        stats.gpuTransfer = shared_;
    }

    using DxrCommands::update;
    template <class T> void update(Buffer &gpu, const std::vector<T> &v) {
        update(gpu, v.data(), v.size() * sizeof(T));
    }
    void copy_stream(Buffer &gpu, Buffer &upload, size_t bytes) {
        // Buffers decay to COMMON at completion of ExecuteCommandLists.
        // CopyBufferRegion implicitly promotes the destination to COPY_DEST.
        list->CopyBufferRegion(gpu.Get(),0,upload.Get(),0,bytes);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {gpu.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        list->ResourceBarrier(1,&barrier);
    }
    // Hit shaders revisit these streams incoherently. Stage once per change
    // instead of servicing random loads from system memory over PCIe.
    template <class T> void stage(Buffer &gpu, Buffer &upload, const std::vector<T> &v) {
        const auto bytes = v.size()*sizeof(T);
        update(upload,v);
        reserve(gpu,bytes,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COMMON);
        copy_stream(gpu,upload,bytes);
    }
    void stage_prefix(Buffer &upload) {
        const auto bytes = size_t(dynamicVertexCount_) * sizeof(PbrMeshVertex);
        // Never replace the backing buffer on this path. The suffix holds
        // vertices for both committed hits and cutout candidate queries.
        update(upload, vertexData_.data(), bytes);
        copy_stream(vertices_, upload, bytes);
    }
    GeometryLayout prepare_layout() {
        const auto n = geometry_count();
        const auto split = splitGeometryCount_;
        constexpr auto limit = D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE;
        if (!n || split >= n || split > 0xffffffu || split > limit || n - split > limit)
            throw std::runtime_error("Scene exceeds DXR bottom-level geometry limit");
        if (split && (!dynamicVertexCount_ || dynamicVertexCount_ >= vertexData_.size() ||
                      !geometry_data()[split].firstTriangle ||
                      geometry_data()[split].firstTriangle >= indexData_.size() / 3))
            throw std::runtime_error("Invalid DXR dynamic/static partition");
        const GeometryLayout layout{split, dynamicVertexCount_, n, vertexData_.size(),
                                    indexData_.size()};
        if (prefixOnly_) {
            if (!split || newIndices || !newVertices || !rebuild ||
                !layout.matches(committedLayout_) || !blas || !staticBlas_ || !tlas ||
                !indices_ || !materialIds_ || !vertices_ ||
                vertices_->GetDesc().Width < vertexData_.size() * sizeof(PbrMeshVertex))
                throw std::runtime_error("DXR vertex prefix has no matching static scene");
        } else if ((split || committedLayout_.split) &&
                   (!layout.matches(committedLayout_) || newIndices)) {
            // A boundary change may leave the global indices byte-identical
            // while changing both geometry numbering and the instance IDs.
            rebuild = newIndices = newVertices = true;
            refit = false;
        }
        if (bool(split) != bool(staticBlas_)) {
            // Do not pin a former full-scene BLAS as the small dynamic one.
            // Older submissions own all replaced resources through retained.
            blas.Reset();
            lowerScratch_.Reset();
            staticBlas_.Reset();
            buildPolicy_ = {};
        }
        return layout;
    }
    void build_scene(Buffer &instance, Buffer &staticScratch) {
        const auto &ranges = geometry_data();
        const auto n = geometry_count();
        const auto split = splitGeometryCount_;
        // Prefix updates stop at the first static descriptor. The last
        // dynamic range still ends at the global static triangle boundary.
        const auto described = prefixOnly_ ? split : n;
        const auto vertexAddress = vertices_->GetGPUVirtualAddress();
        const auto indexAddress = indices_->GetGPUVirtualAddress();
        geometries_.resize(described);
        for (size_t i=0; i<described; ++i) {
            auto &mesh = geometries_[i];
            mesh.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            mesh.Flags = (ranges[i].opaque & 1u) ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE :
                                            D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
            const auto start = ranges[i].firstTriangle*3;
            auto &t = mesh.Triangles;
            t.IndexCount = (i+1<n ? ranges[i+1].firstTriangle*3 : UINT(indexData_.size()))-start;
            t.IndexFormat = DXGI_FORMAT_R32_UINT;
            t.IndexBuffer = indexAddress + size_t(start)*sizeof(unsigned);
            t.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            // Static indices are also global, so their base address remains
            // vertex zero. Only the prefix can use a smaller vertex limit.
            t.VertexCount = i < split ? dynamicVertexCount_ : UINT(vertexData_.size());
            t.VertexBuffer = {vertexAddress,sizeof(PbrMeshVertex)};
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        if (split) {
            // Even a large animated prefix needs ALLOW_UPDATE on its first
            // full build. Keep the CPU's periodic rebuild decision on later
            // frames, without rebuilding the immutable suffix.
            refit = prefixOnly_ && refit && buildPolicy_.updateable;
            buildPolicy_.updateable = true;
            buildPolicy_.buildSlot = unsigned(nextSlot_);
        } else {
            buildPolicy_.begin_build(blas.Get()!=nullptr,indexData_.size(),unsigned(nextSlot_),refit);
        }
        in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        if (buildPolicy_.updateable)
            in.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        in.NumDescs = split ? split : n;
        in.pGeometryDescs = geometries_.data();
        if (blas || tlas || staticBlas_) {
            // AS resources retain their dedicated state across submissions.
            // Order prior ray traversal and scratch UAV access before refit.
            D3D12_RESOURCE_BARRIER prior{};
            prior.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            prior.UAV.pResource = nullptr;
            list->ResourceBarrier(1, &prior);
        }
        refit = build_into(in, lowerScratch_, blas, refit);
        if (split && !prefixOnly_) {
            in.NumDescs = n - split;
            in.pGeometryDescs = geometries_.data() + split;
            in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            build_into(in, staticScratch, staticBlas_);
        }
        // Each BLAS starts its local GeometryIndex at zero. Both identity
        // instances index the same global draw ranges through InstanceID.
        D3D12_RAYTRACING_INSTANCE_DESC inst[2]{};
        const UINT instances = split ? 2u : 1u;
        for (UINT i = 0; i < instances; ++i) {
            for (unsigned axis = 0; axis < 3; ++axis)
                inst[i].Transform[axis][axis] = 1;
            inst[i].InstanceID = i ? split : 0;
            inst[i].InstanceMask = 255;
            inst[i].AccelerationStructure =
                (i ? staticBlas_.Get() : blas.Get())->GetGPUVirtualAddress();
        }
        update(instance, inst, instances * sizeof(inst[0]));
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        in.NumDescs = instances;
        in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        in.InstanceDescs = instance->GetGPUVirtualAddress();
        build_into(in, upperScratch_, tlas);
    }

  public:
    NativeLighting(ID3D12Device *native, ID3D12CommandQueue *queue) : queue_(queue), native_(true) {
        initialize(native);
    }
    explicit NativeLighting(std::uint64_t adapter) : adapter_(adapter) {
        Ptr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())));
        const LUID luid{DWORD(adapter), LONG(adapter >> 32)};
        Ptr<IDXGIAdapter1> gpu;
        check(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(gpu.GetAddressOf())));
        Ptr<ID3D12Device> native;
        check(D3D12CreateDevice(gpu.Get(), D3D_FEATURE_LEVEL_12_0,
                                IID_PPV_ARGS(native.GetAddressOf())));
        initialize(native.Get());
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue_.GetAddressOf())));
    }
    void initialize(ID3D12Device *native) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 opt{};
        D3D12_FEATURE_DATA_SHADER_MODEL sm{static_cast<D3D_SHADER_MODEL>(0x65)};
        check(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opt, sizeof(opt)));
        check(native->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)));
        if (unsigned(opt.RaytracingTier) < 11 || unsigned(sm.HighestShaderModel) < 0x65)
            throw std::runtime_error("DXR 1.1 and Shader Model 6.5 are required");
        D3D12_ROOT_PARAMETER params[10]{};
        for (unsigned i = 0; i < 7; i++) {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[i].Descriptor.ShaderRegister = i;
        }
        params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[9].Constants = {1,0,1};
        create_pipeline(native, params, 10,
                        {shinkouLightingDxil, sizeof(shinkouLightingDxil)});
        slots_[0].allocator = allocator;
        slots_[0].commands = list;
        auto &second = slots_[1];
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(second.allocator.GetAddressOf())));
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, second.allocator.Get(),
                                        nullptr, IID_PPV_ARGS(second.commands.GetAddressOf())));
        check(second.commands->Close());
    }
    ~NativeLighting() override {
        // A failed signal after Execute must not allow immediate slot reuse.
        if (signalFailed_ && SUCCEEDED(queue_->Signal(fence.Get(),serial+1)))
            ++serial;
        if (fence->GetCompletedValue()<serial)
            fence->SetEventOnCompletion(serial,nullptr);
    }
    bool render(Renderer &r, const RenderScene &scene, const RayMaterials &library,
                const RenderView &view, const RayLightingSettings &s, unsigned width,
                unsigned height, TextureDesc &output, RayLightingStats &stats,
                std::string &error, bool allowTransfer) override {
        bool recording = false;
        latest_ = nullptr;
        try {
            if (!prepare(r,scene,library,view,s,width,height)) return true;
            const auto layout = prepare_layout();
            const auto w=params.w, h=params.h;
            const auto gx=(w+7)/8, gy=(h+7)/8;
            auto &frame = acquire_slot();
            if (frame.stagedSplit) {
                // The full prefix+suffix upload is no longer in flight. Avoid
                // keeping scene-sized upload buffers for a small moving pose.
                if ((!newVertices || prefixOnly_) && !newIndices)
                    retirement_.release(frame.vertices, frame.indices, frame.ranges);
                else {
                    if (!newVertices || prefixOnly_) frame.vertices.Reset();
                    if (!newIndices) {
                        frame.indices.Reset();
                        frame.ranges.Reset();
                    }
                }
                frame.stagedSplit = false;
            }
            // This slot's build fence has completed. Keep only traversal
            // data for static scenes, with no extra queue or host wait.
            if (buildPolicy_.release_static_build(unsigned(nextSlot_),rebuild)) {
                retirement_.release(frame.vertices, frame.indices, frame.ranges, lowerScratch_, upperScratch_);
                decltype(geometries_){}.swap(geometries_);
            }
            update(frame.camera, &params, sizeof(params));
            update(frame.lights, lights);
            if (frame.surfaceVersion != surfaceVersion_) {
                update(frame.materials, surfaces_);
                frame.surfaceVersion = surfaceVersion_;
            }
            width_ = w;
            height_ = h;
            pitch_ = ((w+31u)&~31u)*8;
            blocks_ = gx*gy;
            pixelBytes_ = size_t(pitch_)*h;
            const size_t total = pixelBytes_ + size_t(blocks_)*16;
            if (allowTransfer && !native_ && exchangeAvailable_)
                exchangeAvailable_ = frame.exchange.prepare(device.Get(),w,h);
            shared_ = allowTransfer && (native_ || exchangeAvailable_);
            counterOffset_ = shared_ ? 0 : pixelBytes_;
            const size_t probes = params.indirect>0 ? size_t(probeCount)*24 : 0;
            const bool reuseProbes = irradiance_.reuse(params,lights,surfaces_,surfaceVersion_,
                rebuild || dirtyAtlas_ || !result_ || result_->GetDesc().Width < total+probes);
            reserve(result_, total+probes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            reserve(frame.readback, counterOffset_+size_t(blocks_)*16, D3D12_HEAP_TYPE_READBACK,
                    D3D12_RESOURCE_STATE_COPY_DEST);
            check(allocator->Reset());
            check(list->Reset(allocator.Get(), lighting_pipeline()));
            recording = true;
            // Static construction scratch lives only until this slot's fence.
            // It is never needed to update the other BLAS.
            Buffer staticScratch;
            frame.stagedSplit = splitGeometryCount_ && rebuild && !prefixOnly_;
            if (newIndices)
                stage(indices_,frame.indices,indexData_);
            if (prefixOnly_)
                stage_prefix(frame.vertices);
            else if (newVertices)
                stage(vertices_,frame.vertices,vertexData_);
            if (newIndices)
                stage(materialIds_,frame.ranges,geometry_data());
            if (dirtyAtlas_)
                stage(textures_,frame.atlas,atlas_);
            if (rebuild)
                build_scene(frame.instance, staticScratch);
            list->SetComputeRootSignature(root.Get());
            unsigned slot = 0;
            for (auto *resource : {tlas.Get(), vertices_.Get(), indices_.Get(), materialIds_.Get(),
                                   frame.materials.Get(), textures_.Get(), frame.lights.Get()})
                list->SetComputeRootShaderResourceView(slot++, resource->GetGPUVirtualAddress());
            list->SetComputeRootUnorderedAccessView(7, result_->GetGPUVirtualAddress());
            list->SetComputeRootConstantBufferView(8, frame.camera->GetGPUVirtualAddress());
            if (probes && !reuseProbes) {
                list->SetComputeRoot32BitConstant(9,1,0);
                list->Dispatch(gridX,gridY,gridZ);
                D3D12_RESOURCE_BARRIER ready{};
                ready.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
                ready.UAV.pResource=result_.Get();
                list->ResourceBarrier(1,&ready);
            }
            list->SetComputeRoot32BitConstant(9,0,0);
            list->Dispatch(gx, gy, 1);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {result_.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1, &barrier);
            if (shared_) {
                if (!native_) frame.exchange.record(list.Get(),result_.Get(),pitch_);
                list->CopyBufferRegion(frame.readback.Get(),0,result_.Get(),pixelBytes_,size_t(blocks_)*16);
            } else {
                list->CopyBufferRegion(frame.readback.Get(),0,result_.Get(),0,total);
            }
            recording = false;
            check(list->Close());
            if (shared_ && !native_) check(frame.exchange.acquire(queue_.Get()));
            frame.retained = {vertices_,indices_,materialIds_,textures_,
                              rebuild ? lowerScratch_ : Buffer{}, rebuild ? upperScratch_ : Buffer{},
                              blas,tlas,result_,staticBlas_,std::move(staticScratch)};
            submit(frame);
            nextSlot_ = (nextSlot_ + 1) % slots_.size();
            if (shared_ && !native_) check(frame.exchange.publish(queue_.Get()));
            latest_ = &frame;
            commit(output,stats,RayExecution::DXR11);
            committedLayout_ = layout;
            stats.reusedIrradiance = reuseProbes;
            if (reuseProbes) stats.indirect = 0;
            if (shared_) {
                stats.gpuTransfer = true;
            } else {
                read_pixels(output.initialData);
                resolve_counters(stats);
            }
            return true;
        } catch (const std::exception &e) {
            if (recording)
                list->Close();
            // The CPU snapshot may already have changed even if submission
            // failed. Rebuild instead of refitting from an uncommitted pose.
            built_ = false;
            committedLayout_ = {};
            buildPolicy_ = {};
            dirtyAtlas_ = true;
            irradiance_.invalidate();
            latest_ = nullptr;
            error = e.what();
            return false;
        }
    }
};
} // namespace

std::shared_ptr<DxrLighting> create_dx12_lighting(ID3D12Device *device, ID3D12CommandQueue *queue) {
    return std::make_shared<NativeLighting>(device,queue);
}

std::shared_ptr<DxrLighting> create_dxr_lighting(Renderer &r, std::string &error) {
    const auto caps = r.capabilities();
    if (!caps.deviceReady || !caps.hardware.adapter.luid ||
        caps.api != BackendApi::DirectX11) {
        error = "DXR lighting needs a native DXGI presentation adapter";
        return {};
    }
    try {
        return std::make_shared<NativeLighting>(caps.hardware.adapter.luid);
    } catch (const std::exception &e) {
        error = e.what();
        return {};
    }
}
} // namespace shinkou::render
#else
namespace shinkou::render {
std::shared_ptr<DxrLighting> create_dxr_lighting(Renderer &, std::string &error) {
    error = "Real-time DXR kernels are unavailable on this build";
    return {};
}
} // namespace shinkou::render
#endif
