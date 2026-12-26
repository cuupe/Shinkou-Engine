#pragma once
#include "DlssApi.h"

// Optional D3D12 extension. v1's Interface, Frame and symbols remain unchanged.
// No native headers, C++ containers or owning objects cross the module boundary.
namespace shinkou::ngx {
enum class Feature : std::uint32_t { Generation = 1, Reconstruction = 2 };
enum class Result : std::uint32_t { Recorded, Unsupported, BadInput, Busy, DriverError };
enum FrameFlags : std::uint32_t {
    Hdr = 1u,
    InvertedDepth = 2u,
    JitteredMotion = 4u,
    ResetHistory = 8u,
    CameraMotion = 16u,
    Orthographic = 32u,
    DilatedMotion = 64u
};

struct D3D12Inputs {
    void *commands{}; // ID3D12GraphicsCommandList on the originating device
    void *color{}, *depth{}, *motion{}, *output{}; // ID3D12Resource
    std::uint32_t width{}, height{}, outputWidth{}, outputHeight{};
    std::uint32_t flags{};
    float jitter[2]{}, motionScale[2]{1, 1};
};

struct GenerationFrame {
    D3D12Inputs inputs;
    void *hudless{}, *ui{}; // optional, full output size
    // Unjittered matrices in native NGX order. Only conventional lenses here.
    float viewToClip[16]{}, clipToView[16]{}, clipToPreviousClip[16]{}, previousClipToClip[16]{};
    float position[3]{}, right[3]{}, up[3]{}, forward[3]{};
    float nearPlane{}, farPlane{}, verticalFov{}, aspect{};
    float invalidMotion{};
};

struct ReconstructionFrame {
    D3D12Inputs inputs;
    void *diffuseAlbedo{}, *specularAlbedo{}, *normals{};
    void *roughness{}; // null selects packed roughness in normals.w
    void *specularHitDistance{}, *diffuseHitDistance{};
    float worldToView[16]{}, viewToClip[16]{};
    float milliseconds{}, preExposure{1}, exposureScale{1};
    std::uint32_t quality{1}; // same choices as Interface::resolution
};

struct InterfaceV2 {
    std::uint32_t version, size;
    const Interface *base;
    // Use the D3D12 context returned by base->create, including for probes.
    std::uint32_t (*capabilities)(void *context); // OR of supported Feature values
    bool (*reconstructionResolution)(void *context, unsigned quality, unsigned width,
                                     unsigned height, unsigned *w, unsigned *h);
    Result (*generate)(void *context, const GenerationFrame *);
    Result (*reconstruct)(void *context, const ReconstructionFrame *);
    // Pair each Recorded call with its queue fence and signaled value. For a
    // discarded unsubmitted command list, supply nullptr and zero instead.
    bool (*complete)(void *context, Feature, void *fence, std::uint64_t value);
    // Nonblocking release for resize/disable. False while in flight.
    bool (*release)(void *context, Feature);
};
using GetInterfaceV2 = const InterfaceV2 *(*)();
} // namespace shinkou::ngx
