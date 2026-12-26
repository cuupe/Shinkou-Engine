#pragma once

#include "shinkou/Math.h"
#include "shinkou/render/PipelineState.h"
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace shinkou::render {
enum class BackendApi { Null, DirectX11, DirectX12, Vulkan };
// Auto is only valid for a TextureViewDesc. Legacy TextureDesc values use
// Texture2D by default.
enum class TextureDimension { Auto, Texture2D, Texture3D, Cube, Texture2DArray, CubeArray };
enum class TextureFormat {
    Unknown,
    RGBA8Unorm,
    BGRA8Unorm,
    RGBA16Float,
    R32Float,
    D24UnormS8Uint,
    D32Float,
    BC1RGBAUnorm,
    BC3RGBAUnorm,
    BC5RGUnorm,
    BC6HUFloat,
    BC7RGBAUnorm,
    RG16Float,
    BC2RGBAUnorm,
    BC4RUnorm,
    BC4RSnorm,
    BC5RGSnorm,
    BC6HSFloat,
    BC1RGBASrgb,
    BC2RGBASrgb,
    BC3RGBASrgb,
    BC7RGBASrgb
};
enum class TextureResolveMode { None, Source, Destination };
enum class RenderQueue { Graphics, Compute, Copy };
enum class ResourceKind { Texture2D, Buffer, DepthStencil, Shader, Pipeline, Material, Sampler };
enum class ShaderStage { Vertex, Fragment, Compute };
enum class ShaderSourceKind { Source, Dxbc, Dxil, SpirV };
enum class ResourceUsage {
    Unknown,
    ShaderRead,
    ShaderWrite,
    ColorAttachment,
    ColorAttachment0 = ColorAttachment,
    ColorAttachment1,
    ColorAttachment2,
    ColorAttachment3,
    ColorAttachment4,
    ColorAttachment5,
    ColorAttachment6,
    ColorAttachment7,
    DepthStencil,
    VertexBuffer,
    IndexBuffer,
    CopySource,
    CopyDestination,
    UniformBuffer,
    StorageRead,
    StorageWrite,
    IndirectArguments,
    Present
};

struct TextureDesc {
    std::uint32_t width{1};
    std::uint32_t height{1};
    std::uint32_t layers{1};
    std::uint32_t mipLevels{1};
    std::string format{"rgba8"};
    bool renderTarget{false};
    bool generateMips{false};
    std::vector<std::uint8_t> initialData;
    bool hdr{false};
    std::string colorSpace{"linear"};
    bool storage{false};
    struct SubresourceData {
        std::uint32_t mipLevel{0};
        std::uint32_t layer{0};
        std::uint32_t width{0};
        std::uint32_t height{0};
        std::size_t rowPitch{0};
        std::vector<std::uint8_t> data;
    };
    std::vector<SubresourceData> initialSubresources;
    bool retainCpuCopy{true};
    // Appended to preserve existing aggregate initialization.
    TextureDimension dimension{TextureDimension::Texture2D};
    std::uint32_t depth{1};
    TextureFormat formatKind{TextureFormat::Unknown};
    std::uint32_t sampleCount{1};
    bool resolve{false};
    TextureResolveMode resolveMode{TextureResolveMode::None};
    bool depthStencil{false};
};

struct SamplerDesc {
    std::string filter{"linear"};
    std::string addressU{"repeat"};
    std::string addressV{"repeat"};
    std::string addressW{"repeat"};
    float maxAnisotropy{1.0f};
    bool compareEnable{false};
};

struct BufferDesc {
    std::size_t size{0};
    std::size_t stride{0};
    bool vertexBuffer{false};
    bool indexBuffer{false};
    std::vector<std::uint8_t> initialData;
    bool indirectBuffer{false};
    bool structuredBuffer{false};
    bool storageBuffer{false};
    bool retainCpuCopy{true};
    // Requests a native uniform/constant-buffer binding.  This is kept
    // explicit because an untyped buffer is still a valid upload buffer.
    bool uniformBuffer{false};
};

struct ShaderDesc {
    ShaderStage stage{ShaderStage::Vertex};
    std::string name;
    std::string source;
    std::string entryPoint{"main"};
    std::string profile;
    ShaderSourceKind sourceKind{ShaderSourceKind::Source};
    std::vector<std::uint8_t> bytecode;
    std::vector<std::string> defines;
    std::uint64_t revision{0};
};

struct ResourceHandle {
    std::uint32_t id{0};
    ResourceKind kind{ResourceKind::Buffer};
    explicit operator bool() const noexcept {
        return id != 0;
    }
};

struct ResourceAccess {
    ResourceHandle resource{};
    ResourceUsage usage{ResourceUsage::Unknown};
};

enum class DescriptorType {
    Texture,
    UniformBuffer,
    StorageBuffer,
    Sampler,
    StorageTexture,
    StructuredBuffer
};

struct BindlessTableDesc {
    std::uint32_t capacity{1024};
    bool updateAfterBind{true};
    DescriptorType type{DescriptorType::Texture};
};

struct BindlessTableHandle {
    std::uint32_t id{0};
    std::uint32_t baseIndex{0};
    std::uint32_t capacity{0};
    explicit operator bool() const noexcept {
        return id != 0 && capacity != 0;
    }
};

struct DescriptorBinding {
    std::string name;
    ResourceHandle resource{};
    DescriptorType type{DescriptorType::Texture};
    std::uint32_t slot{0};
    std::uint32_t space{0};
    std::uint32_t count{1};
    bool unbounded{false};
    // Legacy bindings use resource. Array bindings provide one resource per
    // descriptor; the first entry is also accepted as the legacy resource.
    std::vector<ResourceHandle> resources{};
};

enum class SurfaceBlend { Opaque, Alpha, Additive, WeightedOIT };

struct MaterialDesc {
    std::string name;
    ResourceHandle pipeline{};
    std::vector<DescriptorBinding> bindings;
    bool bindless{false};
    SurfaceBlend blend{SurfaceBlend::Opaque};
};

struct PipelineDesc {
    std::string name;
    std::uint32_t vertexShader{0};
    std::uint32_t fragmentShader{0};
    std::uint32_t computeShader{0};
    bool depthTest{true};
    bool depthWrite{true};
    bool alphaBlend{false};
    bool vertexInput{false};
    std::string cullMode{"back"};
    std::string fillMode{"solid"};
    std::string topology{"triangle"};
    std::string colorFormat{"rgba8"};
    std::string depthFormat{"d24s8"};
    std::uint32_t sampleCount{1};
    std::vector<std::string> colorFormats;
    // Appended to preserve existing aggregate initialization. DirectX 11
    // uses this to opt into the TEXCOORD0 vertex input element.
    bool vertexTextureCoordinates{false};
    // Appended to preserve existing aggregate initialization. DirectX 11
    // uses this to opt into the NORMAL vertex input element.
    bool vertexNormals{false};
    VertexLayout vertexLayout{};
    std::optional<DepthStencilState> depthStencilState;
    std::vector<BlendAttachmentState> blendAttachments;
    RasterizerState rasterizerState{};
    math::Vec4 blendConstants{};
};

using ResourceDesc =
    std::variant<TextureDesc, BufferDesc, ShaderDesc, PipelineDesc, MaterialDesc, SamplerDesc>;

// External resources already exist in the backend. Keep upload payloads in
// Renderer for recovery, picking and ray queries, not in per-frame snapshots.
inline TextureDesc texture_metadata(const TextureDesc &t) {
    return {t.width, t.height, t.layers, t.mipLevels, t.format, t.renderTarget,
            t.generateMips, {}, t.hdr, t.colorSpace, t.storage, {}, t.retainCpuCopy,
            t.dimension, t.depth, t.formatKind, t.sampleCount, t.resolve, t.resolveMode,
            t.depthStencil};
}
inline ResourceDesc resource_metadata(const ResourceDesc &source) {
    if (const auto *texture = std::get_if<TextureDesc>(&source))
        return texture_metadata(*texture);
    if (const auto *b = std::get_if<BufferDesc>(&source))
        return BufferDesc{b->size,
                          b->stride,
                          b->vertexBuffer,
                          b->indexBuffer,
                          {},
                          b->indirectBuffer,
                          b->structuredBuffer,
                          b->storageBuffer,
                          b->retainCpuCopy,
                          b->uniformBuffer};
    return source;
}

struct SpriteDraw {
    ResourceHandle texture{};
    math::Vec2 position{};
    math::Vec2 size{1, 1};
    float rotation{0};
};

struct VertexBufferBinding {
    ResourceHandle buffer{};
    std::uint32_t binding{0};
    std::size_t offset{0};
};

struct MeshDraw {
    ResourceHandle vertexBuffer{};
    ResourceHandle indexBuffer{};
    std::uint32_t indexCount{0};
    math::Mat4 transform{math::Mat4::Identity()};
    // The index range is relative to the shared index/vertex buffers. Keep
    // these fields appended so existing aggregate initialization remains
    // source-compatible.
    std::uint32_t firstIndex{0};
    std::int32_t vertexOffset{0};
    std::vector<VertexBufferBinding> vertexBindings{};
    std::uint32_t instanceCount{1};
    std::uint32_t firstInstance{0};
};

struct IndirectMeshDraw {
    ResourceHandle vertexBuffer{};
    ResourceHandle indexBuffer{};
    ResourceHandle argumentBuffer{};
    std::uint32_t maxDrawCount{1};
    std::uint32_t stride{sizeof(std::uint32_t) * 5};
    std::size_t argumentOffset{0};
    std::vector<VertexBufferBinding> vertexBindings{};
};

struct DispatchDesc {
    std::uint32_t groupCountX{1};
    std::uint32_t groupCountY{1};
    std::uint32_t groupCountZ{1};
};

struct CameraData {
    math::Mat4 view{math::Mat4::Identity()};
    math::Mat4 projection{math::Mat4::Identity()};
};
} // namespace shinkou::render
