#include "DxrLighting.h"
#include "shinkou/render/Renderer.h"

#if defined(SHINKOU_PLATFORM_WINDOWS) && defined(SHINKOU_RAY_SHADERS)
#include "DxrQueries.h"
#include "RayLightingScene.h"
#include "Dx12RayTarget.h"
#include "DxrExchange.h"
#include "LightingDxil.h"
#include <algorithm>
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
    Buffer vertices_, indices_, materialIds_, materials_, textures_, lights_, camera_;
    Buffer vertexUpload_, indexUpload_, atlasUpload_, surfaceUpload_;
    Buffer instance_, lowerScratch_, upperScratch_, result_, readback_;
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries_;
    bool native_{};
    std::uint64_t adapter_{};
    DxrExchange exchange_;
    bool inFlight_{}, shared_{};
    unsigned width_{}, height_{}, pitch_{}, blocks_{};
    size_t pixelBytes_{}, counterOffset_{};
    void finish() {
        if (!inFlight_) return;
        if (fence->GetCompletedValue()<serial)
            check(fence->SetEventOnCompletion(serial,nullptr));
        check(device->GetDeviceRemovedReason());
        inFlight_ = false;
        atlasUpload_.Reset();
    }
    void read_pixels(std::vector<std::uint8_t> &output) {
        finish();
        const size_t row = size_t(width_)*8;
        output.resize(row*height_);
        void *mapped{};
        D3D12_RANGE read{0,pixelBytes_}, written{};
        check(readback_->Map(0,&read,&mapped));
        for (unsigned y=0; y<height_; ++y)
            std::memcpy(output.data()+row*y,static_cast<const char *>(mapped)+size_t(pitch_)*y,row);
        readback_->Unmap(0,&written);
    }
    bool belongs_to(const IRenderBackend &b) const noexcept override {
        if (native_) {
            auto *sink = dynamic_cast<const Dx12RayTarget *>(&b);
            return sink && sink->ray_queue() == queue_.Get();
        }
        const auto caps = b.capabilities();
        return caps.api==BackendApi::DirectX11 && caps.hardware.adapter.luid==adapter_;
    }
    bool native_transfer() const noexcept override { return native_; }
    void copy_to(IRenderBackend &backend, ResourceHandle handle) override {
        if (native_) {
            if (!shared_ || !belongs_to(backend)) throw std::runtime_error("Invalid DX12 ray transfer");
            dynamic_cast<Dx12RayTarget &>(backend).copy_ray_buffer(result_.Get(),handle,width_,height_,pitch_);
            return;
        }
        if (shared_ && exchange_.copy(backend,handle)) return;
        // Some DX11 runtimes expose the adapter but cannot open NT shared
        // resources. Recover this very frame, then use the portable path.
        finish();
        counterOffset_ = pixelBytes_;
        const size_t total = pixelBytes_+size_t(blocks_)*16;
        reserve(readback_,total,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        check(allocator->Reset());
        check(list->Reset(allocator.Get(),nullptr));
        // A separate submission promotes the completed result from COMMON.
        list->CopyBufferRegion(readback_.Get(),0,result_.Get(),0,total);
        submit_and_wait(queue_.Get());
        shared_ = false;
        std::vector<std::uint8_t> pixels;
        read_pixels(pixels);
        if (!backend.update_texture({handle,0,0,width_,height_,size_t(width_)*8,std::move(pixels)}))
            throw std::runtime_error("DXR texture transfer failed");
    }
    void resolve_counters(RayLightingStats &stats) noexcept override {
        if (stats.primary==0 || !readback_) return;
        // Map diagnostic data only on an explicit statistics request.
        if (inFlight_ && fence->GetCompletedValue()<serial &&
            FAILED(fence->SetEventOnCompletion(serial,nullptr))) return;
        void *mapped{};
        D3D12_RANGE range{counterOffset_,counterOffset_+size_t(blocks_)*16};
        if (FAILED(readback_->Map(0,&range,&mapped))) return;
        auto *c = reinterpret_cast<const unsigned *>(static_cast<const char *>(mapped)+counterOffset_);
        stats.hits = stats.reflections = stats.visibility = 0;
        for (unsigned i=0; i<blocks_; ++i,c+=4) {
            stats.hits += c[0];
            stats.reflections += c[1];
            stats.visibility += c[2];
        }
        D3D12_RANGE empty{};
        readback_->Unmap(0,&empty);
        stats.gpuTransfer = shared_;
    }

    using DxrCommands::update;
    template <class T> void update(Buffer &gpu, const std::vector<T> &v) {
        update(gpu, v.data(), v.size() * sizeof(T));
    }
    // Hit shaders revisit these streams incoherently. Stage once per change
    // instead of servicing random loads from system memory over PCIe.
    template <class T> void stage(Buffer &gpu, Buffer &upload, const std::vector<T> &v) {
        const auto bytes = v.size()*sizeof(T);
        update(upload,v);
        // Buffers decay to COMMON at completion of ExecuteCommandLists.
        // CopyBufferRegion implicitly promotes the destination to COPY_DEST.
        reserve(gpu,bytes,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COMMON);
        list->CopyBufferRegion(gpu.Get(),0,upload.Get(),0,bytes);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {gpu.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        list->ResourceBarrier(1,&barrier);
    }
    void build_scene(bool refit) {
        // One geometry per material range allows fixed-function traversal
        // to handle opaque surfaces. Only cutouts invoke candidate shading.
        geometries_.resize(ranges_.size());
        for (size_t i=0; i<ranges_.size(); ++i) {
            auto &mesh = geometries_[i];
            mesh.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            mesh.Flags = ranges_[i].opaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE :
                                            D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
            const auto start = ranges_[i].firstTriangle*3;
            auto &t = mesh.Triangles;
            t.IndexCount = (i+1<ranges_.size() ? ranges_[i+1].firstTriangle*3 : UINT(indexData_.size()))-start;
            t.IndexFormat = DXGI_FORMAT_R32_UINT;
            t.IndexBuffer = indices_->GetGPUVirtualAddress()+size_t(start)*sizeof(unsigned);
            t.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            t.VertexCount = UINT(vertexData_.size());
            t.VertexBuffer = {vertices_->GetGPUVirtualAddress(),sizeof(PbrMeshVertex)};
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
                   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        in.NumDescs = UINT(geometries_.size());
        in.pGeometryDescs = geometries_.data();
        build_into(in, lowerScratch_, blas, refit);
        D3D12_RAYTRACING_INSTANCE_DESC inst{};
        for (int i = 0; i < 3; i++)
            inst.Transform[i][i] = 1;
        inst.InstanceMask = 255;
        inst.AccelerationStructure = blas->GetGPUVirtualAddress();
        update(instance_, &inst, sizeof(inst));
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        in.NumDescs = 1;
        in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        in.InstanceDescs = instance_->GetGPUVirtualAddress();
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
    }
    ~NativeLighting() override {
        if (inFlight_ && fence->GetCompletedValue()<serial)
            fence->SetEventOnCompletion(serial,nullptr);
    }
    bool render(Renderer &r, const RenderScene &scene, const RayMaterials &library,
                const RenderView &view, const RayLightingSettings &s, unsigned width,
                unsigned height, TextureDesc &output, RayLightingStats &stats,
                std::string &error, bool allowTransfer) override {
        try {
            if (!prepare(r,scene,library,view,s,width,height)) return true;
            const auto w=params.w, h=params.h;
            const auto gx=(w+7)/8, gy=(h+7)/8;
            // Scene collection overlaps the preceding dispatch. Only wait
            // here, before recycling upload memory and the command allocator.
            finish();
            update(camera_, &params, sizeof(params));
            update(lights_, lights);
            update(materials_, surfaces_);
            width_ = w;
            height_ = h;
            pitch_ = ((w+31u)&~31u)*8;
            blocks_ = gx*gy;
            pixelBytes_ = size_t(pitch_)*h;
            const size_t total = pixelBytes_ + size_t(blocks_)*16;
            shared_ = allowTransfer && (native_ || exchange_.prepare(device.Get(),w,h));
            counterOffset_ = shared_ ? 0 : pixelBytes_;
            const size_t probes = params.indirect>0 ? size_t(probeCount)*24 : 0;
            reserve(result_, total+probes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            reserve(readback_, counterOffset_+size_t(blocks_)*16, D3D12_HEAP_TYPE_READBACK,
                    D3D12_RESOURCE_STATE_COPY_DEST);
            check(allocator->Reset());
            check(list->Reset(allocator.Get(), pipeline.Get()));
            if (newIndices)
                stage(indices_,indexUpload_,indexData_);
            if (newVertices)
                stage(vertices_,vertexUpload_,vertexData_);
            if (newIndices)
                stage(materialIds_,surfaceUpload_,ranges_);
            if (dirtyAtlas_)
                stage(textures_,atlasUpload_,atlas_);
            if (rebuild)
                build_scene(refit);
            list->SetComputeRootSignature(root.Get());
            unsigned slot = 0;
            for (auto *resource : {tlas.Get(), vertices_.Get(), indices_.Get(), materialIds_.Get(),
                                   materials_.Get(), textures_.Get(), lights_.Get()})
                list->SetComputeRootShaderResourceView(slot++, resource->GetGPUVirtualAddress());
            list->SetComputeRootUnorderedAccessView(7, result_->GetGPUVirtualAddress());
            list->SetComputeRootConstantBufferView(8, camera_->GetGPUVirtualAddress());
            if (probes) {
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
                if (!native_) exchange_.record(list.Get(),result_.Get(),pitch_);
                list->CopyBufferRegion(readback_.Get(),0,result_.Get(),pixelBytes_,size_t(blocks_)*16);
            } else {
                list->CopyBufferRegion(readback_.Get(),0,result_.Get(),0,total);
            }
            check(list->Close());
            if (shared_ && !native_) check(exchange_.acquire(queue_.Get()));
            ID3D12CommandList *lists[] = {list.Get()};
            queue_->ExecuteCommandLists(1,lists);
            check(queue_->Signal(fence.Get(),++serial));
            inFlight_ = true;
            if (shared_ && !native_) check(exchange_.publish(queue_.Get()));
            commit(output,stats,RayExecution::DXR11);
            if (shared_) {
                stats.gpuTransfer = true;
            } else {
                read_pixels(output.initialData);
                resolve_counters(stats);
            }
            return true;
        } catch (const std::exception &e) {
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
