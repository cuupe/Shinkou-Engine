#pragma once
#include "DxrLighting.h"
#include <d3d12.h>
namespace shinkou::render {
struct Dx12RayTarget : NativeRayProvider {
    virtual ID3D12CommandQueue *ray_queue() const noexcept = 0;
    virtual void copy_ray_buffer(ID3D12Resource *, ResourceHandle, unsigned, unsigned, unsigned) = 0;
};
std::shared_ptr<DxrLighting> create_dx12_lighting(ID3D12Device *, ID3D12CommandQueue *);
} // namespace shinkou::render
