#pragma once
#if defined(SHINKOU_PLATFORM_WINDOWS)
#include <d3d12.h>
#include <cstring>
#include "shinkou/render/GpuFeatures.h"
#include <stdexcept>
#ifdef SHINKOU_RAY_SHADERS
#include "RayDxil.h"
#endif
#include <wrl/client.h>

namespace shinkou::render {
class DxrCommands {
  protected:
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    using Buffer = Ptr<ID3D12Resource>;
    Ptr<ID3D12Device5> device;
    Ptr<ID3D12RootSignature> root;
    Ptr<ID3D12PipelineState> pipeline;
    Ptr<ID3D12CommandAllocator> allocator;
    Ptr<ID3D12GraphicsCommandList4> list;
    Ptr<ID3D12Fence> fence;
    UINT64 serial{}, revision{};
    Buffer blas, tlas;
    static void check(HRESULT hr) {
        if (FAILED(hr))
            throw std::runtime_error("DXR HRESULT " + std::to_string(hr));
    }
    Buffer allocate(UINT64 bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = heap;
        props.CreationNodeMask = props.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (heap == D3D12_HEAP_TYPE_DEFAULT)
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Buffer b;
        check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                              IID_PPV_ARGS(b.GetAddressOf())));
        return b;
    }
    void update(Buffer &gpu, const void *source, size_t bytes) {
        reserve(gpu, std::max<size_t>(256, bytes), D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ);
        void *mapping{};
        D3D12_RANGE read{};
        check(gpu->Map(0, &read, &mapping));
        std::memcpy(mapping, source, bytes);
        D3D12_RANGE written{0, bytes};
        gpu->Unmap(0, &written);
    }
    void reserve(Buffer &buffer, UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state) {
        if (!buffer || buffer->GetDesc().Width < size)
            buffer = allocate(size, heap, state);
    }
    bool build_into(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &in,
                    Buffer &scratch, Buffer &out, bool refit = false) {
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes{};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &sizes);
        if (!sizes.ResultDataMaxSizeInBytes)
            throw std::runtime_error("unsupported DXR geometry");
        refit = refit && out && out->GetDesc().Width >= sizes.ResultDataMaxSizeInBytes &&
                sizes.UpdateScratchDataSizeInBytes &&
                (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE);
        reserve(out, sizes.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
        // Scratch and output buffers implicitly promote on first UAV access.
        // Acceleration structures alone stay in their dedicated state.
        reserve(scratch, refit ? sizes.UpdateScratchDataSizeInBytes : sizes.ScratchDataSizeInBytes,
                D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{};
        desc.Inputs = in;
        desc.DestAccelerationStructureData = out->GetGPUVirtualAddress();
        if (refit) {
            desc.SourceAccelerationStructureData = desc.DestAccelerationStructureData;
            desc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        }
        desc.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        list->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = out.Get();
        list->ResourceBarrier(1, &barrier);
        return refit;
    }
    void create_pipeline(ID3D12Device *native, const D3D12_ROOT_PARAMETER *params, UINT count,
                         D3D12_SHADER_BYTECODE kernel) {
        check(native->QueryInterface(IID_PPV_ARGS(device.GetAddressOf())));
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = count;
        desc.pParameters = params;
        Ptr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.GetAddressOf(),
                                          nullptr));
        check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(root.GetAddressOf())));

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = root.Get();
        pso.CS = kernel;
        check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(pipeline.GetAddressOf())));
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(allocator.GetAddressOf())));
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(list.GetAddressOf())));
        check(list->Close());
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
    }
    void submit_and_wait(ID3D12CommandQueue *queue) {
        check(list->Close());
        ID3D12CommandList *lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(fence.Get(), ++serial));
        check(fence->SetEventOnCompletion(serial, nullptr));
        check(device->GetDeviceRemovedReason());
    }
};

class DxrQueries : private DxrCommands {
    // The synchronous query API waits for this submission before returning.
    // Reuse the same storage for shorter or equal queries and across revisions.
    Buffer geometry, instance, lowerScratch, upperScratch, input, output, read;
  public:
    void initialize(ID3D12Device *native) {
#ifdef SHINKOU_RAY_SHADERS
        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 1;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[3].Constants.Num32BitValues = 1;
        create_pipeline(native, params, 4, {shinkouRayDxil, sizeof(shinkouRayDxil)});
#else
        (void)native;
        throw std::runtime_error("DXR kernel unavailable");
#endif
    }
    void trace(ID3D12CommandQueue *queue, const RayScene &scene, const std::vector<TraceRay> &rays,
               std::vector<RayHit> &hits) {
        check(allocator->Reset());
        check(list->Reset(allocator.Get(), pipeline.Get()));
        if (scene.revision() != revision) {
            revision = 0;
            const auto &tri = scene.triangles();
            update(geometry,tri.data(),tri.size()*sizeof(RayTriangle));
            D3D12_RAYTRACING_GEOMETRY_DESC mesh{};
            mesh.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            mesh.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            mesh.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            mesh.Triangles.VertexCount = UINT(tri.size() * 3);
            mesh.Triangles.VertexBuffer = {geometry->GetGPUVirtualAddress(), 12};
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            inputs.NumDescs = 1;
            inputs.pGeometryDescs = &mesh;
            build_into(inputs, lowerScratch, blas);
            D3D12_RAYTRACING_INSTANCE_DESC model{};
            for (int i = 0; i < 3; ++i)
                model.Transform[i][i] = 1;
            model.InstanceMask = 255;
            model.AccelerationStructure = blas->GetGPUVirtualAddress();
            update(instance,&model,sizeof(model));
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            inputs.InstanceDescs = instance->GetGPUVirtualAddress();
            build_into(inputs, upperScratch, tlas);
        }
        const auto bytes = sizeof(RayHit) * rays.size();
        update(input,rays.data(),sizeof(TraceRay)*rays.size());
        reserve(output,bytes,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COMMON);
        reserve(read,bytes,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootShaderResourceView(0, tlas->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(1, input->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, output->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstant(3, UINT(rays.size()), 0);
        list->Dispatch(UINT((rays.size() + 63) / 64), 1, 1);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
        list->CopyBufferRegion(read.Get(), 0, output.Get(), 0, bytes);
        submit_and_wait(queue);
        revision = scene.revision();
        hits.resize(rays.size());
        void *mapped{};
        D3D12_RANGE range{0,bytes};
        check(read->Map(0,&range,&mapped));
        std::memcpy(hits.data(), mapped, bytes);
        D3D12_RANGE empty{};
        read->Unmap(0, &empty);
    }
};
} // namespace shinkou::render
#endif
