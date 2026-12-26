#pragma once
#include "Dx11TransferTarget.h"
#include <d3d12.h>
#include <wrl/client.h>
#if __has_include(<d3d11_4.h>)
#include <d3d11_4.h>
#endif

namespace shinkou::render {

// Single-producer, single-consumer exchange on the same DXGI adapter.
// Each API uses a local resource for shading. Only the intermediate texture
// and timeline fence are shared. The graph may discard a frame before copy().
class DxrExchange {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D12Resource> texture_;
    Ptr<ID3D12Fence> timeline_;
    UINT64 ready_{}, consumed_{};
    unsigned width_{}, height_{};
    bool unsupported_{};
    // The producer's private fence covers the DX12 write only. A graph
    // discarded before copy() never advances consumed_, so there is no
    // hypothetical consumer to wait for when resizing or shutting down.
    bool finish_consumer() noexcept {
        if (!consumed_ || !timeline_)
            return true;
        if (timeline_->GetCompletedValue() < consumed_ &&
            FAILED(timeline_->SetEventOnCompletion(consumed_, nullptr)))
            return false;
        return timeline_->GetCompletedValue() != UINT64_MAX;
    }
#if defined(__ID3D11Device5_INTERFACE_DEFINED__) && defined(__ID3D11DeviceContext4_INTERFACE_DEFINED__)
    Ptr<ID3D11Device> owner_;
    Ptr<ID3D11DeviceContext4> context_;
    Ptr<ID3D11Texture2D> opened_;
    Ptr<ID3D11Fence> fence_;
    struct SharedHandle {
        HANDLE handle{};
        ~SharedHandle() { if (handle) CloseHandle(handle); }
    };
    bool open(ID3D11Device *target) {
        if (owner_.Get()==target && opened_ && fence_) return true;
        Ptr<ID3D11Device5> device;
        Ptr<ID3D11DeviceContext> immediate;
        Ptr<ID3D12Device> producer;
        target->GetImmediateContext(immediate.GetAddressOf());
        SharedHandle image, sync;
        if (FAILED(target->QueryInterface(IID_PPV_ARGS(device.GetAddressOf()))) ||
            FAILED(immediate.As(&context_)) ||
            FAILED(texture_->GetDevice(IID_PPV_ARGS(producer.GetAddressOf()))) ||
            FAILED(producer->CreateSharedHandle(texture_.Get(),nullptr,GENERIC_ALL,nullptr,&image.handle)) ||
            FAILED(producer->CreateSharedHandle(timeline_.Get(),nullptr,GENERIC_ALL,nullptr,&sync.handle)) ||
            FAILED(device->OpenSharedResource1(image.handle,IID_PPV_ARGS(opened_.ReleaseAndGetAddressOf()))) ||
            FAILED(device->OpenSharedFence(sync.handle,IID_PPV_ARGS(fence_.ReleaseAndGetAddressOf()))))
            return false;
        owner_ = target;
        return true;
    }
#endif

  public:
    ~DxrExchange() { finish_consumer(); }
    bool prepare(ID3D12Device *device, unsigned w, unsigned h) {
#if defined(__ID3D11Device5_INTERFACE_DEFINED__) && defined(__ID3D11DeviceContext4_INTERFACE_DEFINED__)
        if (unsupported_) return false;
        if (texture_ && width_==w && height_==h) return true;
        if (!finish_consumer()) {
            unsupported_ = true;
            return false;
        }
        opened_.Reset();
        texture_.Reset();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if ((!timeline_ && FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_SHARED,
                                                      IID_PPV_ARGS(timeline_.GetAddressOf())))) ||
            FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_SHARED,&d,
                        D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(texture_.GetAddressOf())))) {
            unsupported_ = true;
            return false;
        }
        width_ = w;
        height_ = h;
        return true;
#else
        (void)device; (void)w; (void)h;
        return false;
#endif
    }

    // The simultaneous-access resource promotes to COPY_DEST and decays
    // to COMMON on ExecuteCommandLists completion, before the ready signal.
    void record(ID3D12GraphicsCommandList *list, ID3D12Resource *buffer, UINT rowPitch) {
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = buffer;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT,width_,height_,1,rowPitch};
        dst.pResource = texture_.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    }
    HRESULT acquire(ID3D12CommandQueue *queue) {
        return consumed_ ? queue->Wait(timeline_.Get(),consumed_) : S_OK;
    }
    HRESULT publish(ID3D12CommandQueue *queue) {
        ready_ += 2;
        return queue->Signal(timeline_.Get(),ready_);
    }
    bool copy(IRenderBackend &backend, ResourceHandle handle) {
#if defined(__ID3D11Device5_INTERFACE_DEFINED__) && defined(__ID3D11DeviceContext4_INTERFACE_DEFINED__)
        auto *sink = dynamic_cast<Dx11TransferTarget *>(&backend);
        auto *dst = sink ? sink->transfer_target(handle) : nullptr;
        if (!dst) return false;
        D3D11_TEXTURE2D_DESC desc{};
        dst->GetDesc(&desc);
        if (desc.Width!=width_ || desc.Height!=height_ || desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT ||
            desc.SampleDesc.Count!=1 || desc.ArraySize!=1 || desc.MipLevels!=1) return false;
        Ptr<ID3D11Device> target;
        dst->GetDevice(target.GetAddressOf());
        if (!open(target.Get())) {
            unsupported_ = true;
            return false;
        }
        // The producer often finishes while raster passes are recorded.
        // Device removal also completes the fence, with a reserved sentinel.
        const UINT64 completed = fence_->GetCompletedValue();
        if (completed == UINT64_MAX ||
            (completed < ready_ && FAILED(context_->Wait(fence_.Get(),ready_)))) {
            unsupported_ = true;
            return false;
        }
        context_->CopyResource(dst,opened_.Get());
        if (FAILED(context_->Signal(fence_.Get(),ready_+1))) {
            unsupported_ = true;
            return false;
        }
        consumed_ = ready_+1;
        context_->Flush();
        return true;
#else
        (void)backend; (void)handle;
        return false;
#endif
    }
};
} // namespace shinkou::render
