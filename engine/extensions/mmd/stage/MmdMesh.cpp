#include "MmdMesh.h"
#include "MmdIndices.h"
#include "shinkou/render/Renderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#endif

namespace shinkou::mmd {
namespace {
namespace fs = std::filesystem;
using namespace render;
using anime::SurfaceShading;

bool texture_path(const fs::path &root, std::string name, fs::path &out) {
    if (name.empty() || name.find('\0') != std::string::npos || name.find(':') != std::string::npos)
        return false;
    std::replace(name.begin(), name.end(), '\\', '/');
    const auto relative = fs::u8path(name);
    if (relative.has_root_path())
        return false;
    for (const auto &part : relative) {
        if (part == ".")
            continue;
        if (part == ".." || part.empty() || part.native().back() == ' ' ||
            part.native().back() == '.')
            return false;
    }
    // Resolve symlinks before testing components, not a textual path prefix.
    std::error_code ec;
    out = fs::canonical(root / relative, ec);
    if (ec)
        return false;
    const auto local = out.lexically_relative(root);
    return !local.empty() && !local.has_root_path() && *local.begin() != ".." &&
           fs::is_regular_file(out, ec) && !ec;
}

void dimensions(TextureDesc &image, unsigned width, unsigned height, unsigned limit) {
    const double scale = std::min(1.0, double(limit) / std::max(width, height));
    image.width = std::max(1u, static_cast<unsigned>(width * scale + .5));
    image.height = std::max(1u, static_cast<unsigned>(height * scale + .5));
    image.initialData.resize(std::size_t(image.width) * image.height * 4);
}

// WIC does not provide a built-in TGA decoder. Accept true-color and RLE
// true-color without color maps. Convert both axis origins to top-left RGBA.
bool decode_tga(const fs::path &path, unsigned limit, TextureDesc &image) {
    std::ifstream in(path, std::ios::binary);
    std::array<unsigned char, 18> h{};
    if (!in.read(reinterpret_cast<char *>(h.data()), h.size()) || h[1] ||
        (h[2] != 2 && h[2] != 10) || (h[16] != 24 && h[16] != 32) || (h[17] & 0xc0))
        return false;
    const unsigned width = h[12] + 256u * h[13], height = h[14] + 256u * h[15];
    if (!width || !height || std::uint64_t(width) * height > 16u * 1024 * 1024)
        return false;
    in.ignore(h[0]);
    dimensions(image, width, height, limit);
    const auto total = width * height;
    std::array<unsigned char, 4> pixel{0, 0, 0, 255};
    unsigned cursor = 0;
    while (cursor < total) {
        const int packet = h[2] == 10 ? in.get() : 0;
        const unsigned count = (packet & 127) + 1;
        if (packet < 0 || count > total - cursor)
            return false;
        for (unsigned i = 0; i < count; ++i, ++cursor) {
            if ((!i || !(packet & 128)) &&
                !in.read(reinterpret_cast<char *>(pixel.data()), h[16] / 8))
                return false;
            const auto x = (h[17] & 16) ? width - 1 - cursor % width : cursor % width;
            const auto y = (h[17] & 32) ? cursor / width : height - 1 - cursor / width;
            auto *out = image.initialData.data() +
                        4 * ((y * image.height / height) * image.width + x * image.width / width);
            out[0] = pixel[2];
            out[1] = pixel[1];
            out[2] = pixel[0];
            out[3] = pixel[3];
        }
    }
    return true;
}

#if defined(_WIN32)
template <class T> struct ComObject {
    T *ptr{};
    ComObject() = default;
    ComObject(const ComObject &) = delete;
    ComObject &operator=(const ComObject &) = delete;
    ~ComObject() { if (ptr) ptr->Release(); }
    T *operator->() const noexcept { return ptr; }
};

struct Apartment {
    HRESULT result{CoInitializeEx(nullptr, COINIT_MULTITHREADED)};
    ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};
#endif

class TextureDecoder {
#if defined(_WIN32)
    Apartment com_;
    ComObject<IWICImagingFactory> factory_;
#endif
  public:
    bool load(const fs::path &path, unsigned limit, TextureDesc &image) {
        auto extension = path.extension().u8string();
        for (auto &ch : extension)
            if (ch >= 'A' && ch <= 'Z')
                ch += 'a' - 'A';
        if (extension == ".tga")
            return decode_tga(path, limit, image);
#if defined(_WIN32)
        if (FAILED(com_.result) && com_.result != RPC_E_CHANGED_MODE)
            return false;
        if (!factory_.ptr &&
            FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_IWICImagingFactory, reinterpret_cast<void **>(&factory_.ptr))))
            return false;
        ComObject<IWICBitmapDecoder> decoder;
        ComObject<IWICBitmapFrameDecode> frame;
        UINT width{}, height{};
        if (FAILED(factory_->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                       WICDecodeMetadataCacheOnDemand, &decoder.ptr)) ||
            FAILED(decoder->GetFrame(0, &frame.ptr)) || FAILED(frame->GetSize(&width, &height)) ||
            !width || !height || width > 16384 || height > 16384 ||
            std::uint64_t(width) * height > 64u * 1024 * 1024)
            return false;
        dimensions(image, width, height, limit);
        IWICBitmapSource *source = frame.ptr;
        ComObject<IWICBitmapScaler> scaled;
        if (width != image.width || height != image.height) {
            if (FAILED(factory_->CreateBitmapScaler(&scaled.ptr)) ||
                FAILED(scaled->Initialize(source, image.width, image.height,
                                          WICBitmapInterpolationModeFant)))
                return false;
            source = scaled.ptr;
        }
        ComObject<IWICFormatConverter> converter;
        return SUCCEEDED(factory_->CreateFormatConverter(&converter.ptr)) &&
               SUCCEEDED(converter->Initialize(source, GUID_WICPixelFormat32bppRGBA,
                                               WICBitmapDitherTypeNone, nullptr, 0,
                                               WICBitmapPaletteTypeCustom)) &&
               SUCCEEDED(converter->CopyPixels(nullptr, 4 * image.width,
                                               static_cast<UINT>(image.initialData.size()),
                                               image.initialData.data()));
#else
        return false;
#endif
    }
};

struct SurfaceTexture {
    ResourceHandle handle;
    bool masked{};
};

constexpr float alphaThreshold = .4f;

SurfaceShading shading(std::string_view name) {
    using S = SurfaceShading;
    name = name.substr(0, name.find('+'));
    const auto contains = [&](std::string_view token) {
        return name.find(token) != std::string_view::npos;
    };
    if (name == u8"颜" || name == u8"顏" || name == u8"面" || name == u8"面1" ||
        name == u8"脸" || name == u8"臉" || name == u8"顔")
        return S::Face;
    if (contains(u8"肌") || contains(u8"皮肤") || contains(u8"皮膚") ||
        name == u8"腿" || name == u8"上半身")
        return S::Skin;
    if (contains(u8"金属") || contains(u8"金屬") || contains(u8"胸針") ||
        contains(u8"胸针") || contains(u8"戒指") || contains(u8"神之眼") || contains(u8"饰品"))
        return S::Metal;
    if (name == u8"发" || name == u8"髪" || name == u8"髪2" || name == u8"髮" ||
        name == u8"後腦勺" || name == u8"后脑勺" || name == u8"长发" ||
        name == u8"麻花辫" || contains(u8"前发"))
        return S::Hair;
    if (contains(u8"五官") || contains(u8"目") || contains(u8"眉") || contains(u8"睫") ||
        contains(u8"齿") || contains(u8"齒") || contains(u8"口") || contains(u8"舌") ||
        contains(u8"眼") || contains(u8"二重") || name == "biaoq")
        return S::Feature;
    return S::Cloth;
}

bool casts_outline(const PmxMaterial &part) {
    return (part.flags & 16) && part.indexCount && part.diffuse.w >= alphaThreshold &&
           part.name.find('+') == std::string::npos && part.edgeSize > 0 &&
           std::isfinite(part.edgeSize) && shading(part.name) != SurfaceShading::Feature;
}

PbrMaterialDesc pbr_material(const PmxMaterial &src, SurfaceTexture albedo, SurfaceShading mode) {
    PbrMaterialDesc pbr;
    pbr.name = src.name.empty() ? "pmx_surface" : src.name;
    const auto saturate = [](float x) { return std::clamp(x, 0.f, 1.f); };
    const auto &c = src.diffuse;
    pbr.baseColorFactor = {saturate(c.x), saturate(c.y), saturate(c.z), saturate(c.w)};
    pbr.baseColorTexture = albedo.handle;
    pbr.alphaTest = albedo.masked;
    pbr.alphaCutoff = alphaThreshold;
    pbr.doubleSided = src.doubleSided;
    // The cel pass owns the painted ramp. Give the shared ray integrator
    // a separate physical lobe suited to each surface.
    switch (mode) {
    case SurfaceShading::Metal:
        pbr.metallic = .65f;
        pbr.roughness = .29f;
        break;
    case SurfaceShading::Hair: pbr.roughness = .51f; break;
    case SurfaceShading::Cloth: pbr.roughness = .71f; break;
    case SurfaceShading::Skin: pbr.roughness = .75f; break;
    default: pbr.roughness = .8f; break;
    }
    return pbr;
}
} // namespace

MmdMesh::MmdMesh(MmdMesh &&other) noexcept
    : world_(std::exchange(other.world_, nullptr)), upload_(std::move(other.upload_)),
      indices_(other.indices_), alternate_(std::exchange(other.alternate_, {})), draws_(std::move(other.draws_)), textures_(std::move(other.textures_)),
      materials_(std::move(other.materials_)), ink_(std::move(other.ink_)),
      faces_(std::move(other.faces_)) {
    other.upload_.buffer = {};
    other.indices_ = {};
}

bool MmdMesh::create(Renderer &renderer, StandardRenderPipeline &pipeline, World &world,
                     const fs::path &pmxPath, const PmxModel &model,
                     const std::vector<PbrMeshVertex> &initialVertices, std::string &error,
                     bool outline) {
    error.clear();
    if (world_) {
        error = "release the previous MMD mesh before creating another";
        return false;
    }
    const auto fail = [&](std::string message) {
        error = std::move(message);
        release(renderer);
        return false;
    };
    if (initialVertices.empty() || initialVertices.size() != model.vertices.size() ||
        model.indices.empty() || model.indices.size() % 3 ||
        initialVertices.size() > UINT32_MAX / sizeof(PbrMeshVertex) ||
        model.indices.size() > UINT32_MAX / sizeof(std::uint32_t) ||
        std::any_of(model.indices.begin(), model.indices.end(),
                    [&](std::uint32_t index) { return index >= initialVertices.size(); }))
        return fail("invalid MMD vertex or triangle data");

    std::set<int> used;
    std::size_t cursor = 0;
    for (const auto &part : model.materials) {
        if (part.firstIndex != cursor || part.indexCount % 3 ||
            part.indexCount > model.indices.size() - cursor || part.texture < -1 ||
            (part.texture >= 0 && std::size_t(part.texture) >= model.textures.size()))
            return fail("invalid MMD material range or texture index: " + part.name);
        cursor += part.indexCount;
        const auto &c = part.diffuse;
        const auto &a = part.ambient;
        for (float value : {c.x, c.y, c.z, c.w, a.x, a.y, a.z})
            if (!std::isfinite(value))
                return fail("non-finite MMD material: " + part.name);
        if (part.indexCount && c.w >= alphaThreshold && part.texture >= 0)
            used.insert(part.texture);
    }
    if (cursor != model.indices.size())
        return fail("MMD materials do not cover the index stream");

    world_ = &world;
    try {
        // Bound retained base levels to 64 MiB per character. Mip levels add
        // roughly a third. Decode only textures used by visible material groups.
        const auto root = fs::canonical(pmxPath).parent_path();
        const unsigned limit = std::min(2048u, static_cast<unsigned>(
            std::sqrt((64.0 * 1024 * 1024 / 4) / std::max<std::size_t>(1, used.size()))));
        if (!limit)
            return fail("too many MMD textures");
        std::map<int, SurfaceTexture> textures;
        TextureDecoder decoder;
        textures_.reserve(used.size());
        for (const int index : used) {
            const auto &name = model.textures[index];
            fs::path path;
            if (!texture_path(root, name, path))
                return fail("MMD texture missing or outside the model directory: " + name);
            TextureDesc image;
            if (!decoder.load(path, limit, image))
                return fail("could not decode MMD texture: " + name);
            image.colorSpace = "srgb";
            image.mipLevels = 0;
            image.generateMips = true;
            bool masked = false;
            for (std::size_t alpha = 3; alpha < image.initialData.size(); alpha += 4)
                if (image.initialData[alpha] < 255) {
                    masked = true;
                    break;
                }
            const auto handle = renderer.create_texture(image);
            if (!handle)
                return fail("could not upload " + name + ": " + renderer.last_error());
            textures_.push_back(handle);
            textures.emplace(index, SurfaceTexture{handle, masked});
        }

        std::vector<std::uint32_t> shell;
        ResourceHandle inkMask;
        if (outline) {
            // One alpha atlas keeps the entire reversed hull in one draw. Tile
            // zero is white for opaque parts. No extra texture on opaque models.
            std::map<int, unsigned> tiles;
            for (const auto &part : model.materials) {
                if (casts_outline(part) && part.texture >= 0 && textures.at(part.texture).masked)
                    tiles.emplace(part.texture, static_cast<unsigned>(tiles.size() + 1));
            }
            const auto grid = static_cast<unsigned>(std::ceil(std::sqrt(tiles.size() + 1.)));
            const auto tile = std::min(512u, 2048u / grid);
            if (tile < 4)
                return fail("too many MMD outline masks");
            const auto side = grid * tile;
            const unsigned border = std::min(4u, tile/4);
            const unsigned interior = tile-2*border;
            if (!tiles.empty()) {
                TextureDesc mask;
                mask.width = mask.height = side;
                mask.initialData.assign(side * side * 4, 255);
                for (const auto &[index, slot] : tiles) {
                    const auto *desc = renderer.resource_description(textures.at(index).handle);
                    const auto *src = desc ? std::get_if<TextureDesc>(desc) : nullptr;
                    if (!src || src->initialData.size() != src->width * src->height * 4)
                        return fail("missing MMD outline mask data");
                    // Average source alpha over each texel footprint. Point sampling a
                    // reduced atlas can drop thin lines before rasterization even starts.
                    // Extrude each tile into its gutter for filtered and mipmapped reads.
                    const auto bounds = [&](unsigned p, unsigned size) {
                        const unsigned i = std::clamp(p, border, border+interior-1)-border;
                        const unsigned start = i*size/interior;
                        return std::pair{start, std::max(start+1,(i+1)*size/interior)};
                    };
                    for (unsigned y = 0; y < tile; ++y) {
                        const auto row = (slot / grid * tile + y) * side + slot % grid * tile;
                        const auto [y0,y1] = bounds(y,src->height);
                        for (unsigned x = 0; x < tile; ++x) {
                            const auto [x0,x1] = bounds(x,src->width);
                            unsigned sum = 0;
                            for (unsigned sy = y0; sy < y1; ++sy)
                                for (unsigned sx = x0; sx < x1; ++sx)
                                    sum += src->initialData[4*(sy*src->width+sx)+3];
                            const unsigned count = (y1-y0)*(x1-x0);
                            mask.initialData[4*(row+x)+3] = std::uint8_t((sum+count/2)/count);
                        }
                    }
                }
                mask.generateMips = true;
                mask.mipLevels = 0;
                inkMask = renderer.create_texture(mask);
                if (!inkMask)
                    return fail("MMD outline mask: " + renderer.last_error());
                textures_.push_back(inkMask);
            }
            std::vector<std::uint32_t> remap(initialVertices.size()), sources;
            for (const auto &part : model.materials) {
                if (!casts_outline(part))
                    continue;
                const auto found = tiles.find(part.texture);
                const auto slot = found == tiles.end() ? 0u : found->second;
                const auto first = model.indices.begin() + part.firstIndex;
                const auto last = first + part.indexCount;
                // Pack the animated hull in source order so every frame reads
                // the base vertices sequentially. Material seams need separate
                // entries because both the mask coordinates and widths can vary.
                const auto base = static_cast<std::uint32_t>(initialVertices.size() + ink_.size());
                sources.clear();
                for (auto it = first; it != last; ++it) {
                    if (remap[*it] == base)
                        continue;
                    remap[*it] = base;
                    sources.push_back(*it);
                }
                std::sort(sources.begin(), sources.end());
                const auto coord = [&](unsigned offset, float uv) {
                    return (offset * tile + border + .5f + std::clamp(uv, 0.f, 1.f) * (interior - 1)) / side;
                };
                for (const auto source : sources) {
                    remap[source] = static_cast<std::uint32_t>(initialVertices.size() + ink_.size());
                    const auto &v = model.vertices[source];
                    const float scale = std::isfinite(v.edgeScale) ? v.edgeScale : 0.f;
                    const float width = .019f * std::clamp(part.edgeSize / .6f, .9f, 1.08f) *
                                        std::clamp(scale, 0.f, 1.06f);
                    ink_.push_back({source, width,
                                    {coord(slot % grid, v.uv.x), coord(slot / grid, v.uv.y)}});
                }
                for (auto it = first; it != last; it += 3) {
                    shell.push_back(remap[it[0]]);
                    shell.push_back(remap[it[2]]);
                    shell.push_back(remap[it[1]]);
                }
            }
        }
        if (initialVertices.size() + ink_.size() > UINT32_MAX / sizeof(PbrMeshVertex) ||
            model.indices.size() + shell.size() > UINT32_MAX / sizeof(std::uint32_t))
            return fail("MMD outline exceeds buffer size limits");
        BufferDesc vb{(initialVertices.size() + ink_.size()) * sizeof(PbrMeshVertex),
                      sizeof(PbrMeshVertex), true};
        vb.initialData.resize(vb.size);
        pack_vertices(initialVertices, vb.initialData);
        upload_.buffer = renderer.create_buffer(vb);
        if (!upload_.buffer)
            return fail("MMD vertex buffer: " + renderer.last_error());
        const auto mode = pipeline.anti_aliasing().active;
        if (mode == AntiAliasing::DLSS || mode == AntiAliasing::DLAA ||
            mode == AntiAliasing::TAA || mode == AntiAliasing::TAAU) {
            alternate_ = renderer.create_buffer(vb);
            if (!alternate_) return fail("MMD previous pose: " + renderer.last_error());
        }
        upload_.data.swap(vb.initialData);
        const auto packed = pack_mmd_indices(model.indices, shell,
                                             static_cast<std::uint32_t>(initialVertices.size()));
        indices_ = renderer.create_buffer(packed.buffer);
        if (!indices_)
            return fail("MMD index buffer: " + renderer.last_error());

        // Many PMX files split identical adjacent surfaces into named subparts.
        // Only collapse contiguous index ranges with identical render state.
        using Key = std::tuple<int, bool, SurfaceShading, float, float, float, float>;
        std::map<Key, ResourceHandle> surfaces;
        std::vector<MeshRendererComponent> groups;
        materials_.reserve(model.materials.size());
        for (const auto &part : model.materials) {
            const auto &c = part.diffuse;
            if (!part.indexCount || c.w < alphaThreshold)
                continue;
            const auto mode = shading(part.name);
            auto &surface = surfaces[{part.texture, part.doubleSided, mode,
                                      c.x, c.y, c.z, c.w}];
            if (!surface) {
                const auto texture = part.texture < 0 ? SurfaceTexture{} : textures.at(part.texture);
                // The stage and locomotion rigs both stay below the tiling threshold.
                surface = anime::create_material(renderer, pipeline, pbr_material(part, texture, mode),
                                                 mode, anime::LightSelection::Linear);
                if (!surface)
                    return fail("MMD material " + part.name + ": " + pipeline.last_error());
                materials_.push_back(surface);
                if (mode == SurfaceShading::Face &&
                    !faces_.emplace_back().bind(renderer,surface))
                    return fail("Cannot bind the PMX face material");
            }
            if (!groups.empty() && groups.back().material.id == surface.id &&
                groups.back().firstIndex + groups.back().indexCount == part.firstIndex) {
                groups.back().indexCount += part.indexCount;
                continue;
            }
            MeshRendererComponent mesh{upload_.buffer, indices_, surface, part.indexCount};
            mesh.firstIndex = part.firstIndex;
            // The sample bakes animation and placement into vertex positions.
            // A static sphere at world zero cannot conservatively bound these draws.
            mesh.boundsRadius = 0;
            groups.push_back(mesh);
        }
        if (groups.empty())
            return fail("MMD model has no visible surfaces");
        if (!shell.empty()) {
            PbrMaterialDesc ink;
            ink.name = "pmx_ink";
            ink.baseColorFactor = {.022f, .010f, .030f, 1};
            ink.baseColorTexture = inkMask;
            ink.alphaTest = static_cast<bool>(inkMask);
            ink.alphaCutoff = .65f;
            const auto surface = anime::create_material(renderer, pipeline, ink, SurfaceShading::Ink,
                                                        anime::LightSelection::Linear);
            if (!surface)
                return fail("MMD ink material: " + pipeline.last_error());
            materials_.push_back(surface);
            MeshRendererComponent mesh{upload_.buffer, indices_, surface,
                                       static_cast<std::uint32_t>(shell.size())};
            mesh.firstIndex = static_cast<std::uint32_t>(model.indices.size());
            mesh.vertexOffset = packed.outlineVertexOffset;
            mesh.boundsRadius = 0;
            groups.push_back(mesh);
        }
        draws_.reserve(groups.size());
        for (const auto &mesh : groups) {
            const auto entity = world.ecs().create();
            draws_.push_back(entity);
            world.ecs().emplace<TransformComponent>(entity, TransformComponent{});
            world.ecs().emplace<MeshRendererComponent>(entity, mesh);
            if (alternate_)
                world.ecs().emplace<DeformedMeshHistory>(entity, DeformedMeshHistory{upload_.buffer});
        }
    } catch (const std::exception &e) {
        return fail(std::string("MMD mesh creation: ") + e.what());
    }
    return true;
}

void MmdMesh::pack_vertices(const std::vector<PbrMeshVertex> &vertices,
                            std::vector<std::uint8_t> &bytes) const {
    const auto baseBytes = vertices.size() * sizeof(PbrMeshVertex);
    std::memcpy(bytes.data(), vertices.data(), baseBytes);
    auto *out = bytes.data() + baseBytes;
    for (const auto &ref : ink_) {
        auto vertex = vertices[ref.source];
        vertex.position = vertex.position + vertex.normal * ref.width;
        vertex.uv = ref.uv;
        std::memcpy(out, &vertex, sizeof(vertex));
        out += sizeof(vertex);
    }
}

bool MmdMesh::update(Renderer &renderer, const std::vector<PbrMeshVertex> &vertices,
                     const anime::AnimeFacePose &face) {
    return submit_update(renderer, face, prepare_update(current_pose(renderer), vertices));
}

const BufferDesc *MmdMesh::current_pose(const Renderer &renderer) const {
    const auto *desc = renderer.resource_description(upload_.buffer);
    return desc ? std::get_if<BufferDesc>(desc) : nullptr;
}

MmdMesh::PoseUpdate MmdMesh::prepare_update(const BufferDesc *current,
                                            const std::vector<PbrMeshVertex> &vertices) {
    if (!world_ || !current ||
        vertices.size() + ink_.size() != upload_.data.size() / sizeof(PbrMeshVertex))
        return PoseUpdate::Invalid;
    if (current->initialData.size() == upload_.data.size() &&
        !std::memcmp(current->initialData.data(), vertices.data(), vertices.size() * sizeof(PbrMeshVertex)))
        return PoseUpdate::Stationary;
    pack_vertices(vertices, upload_.data);
    return PoseUpdate::Packed;
}

bool MmdMesh::submit_update(Renderer &renderer, const anime::AnimeFacePose &face, PoseUpdate update) {
    if (update == PoseUpdate::Invalid)
        return false;
    for (auto &binding : faces_)
        if (!binding.update(renderer,face))
            return false;
    const auto previous = upload_.buffer;
    if (update == PoseUpdate::Packed) {
        if (alternate_) std::swap(upload_.buffer, alternate_);
        if (!renderer.update_buffer_and_swap(upload_)) {
            if (alternate_) std::swap(upload_.buffer, alternate_);
            return false;
        }
    }
    // Stationary and paused frames reference the same buffer twice. This
    // also covers the inverted outline hull sharing the deformed stream.
    if (alternate_) {
        for (auto e : draws_) {
            world_->ecs().get<MeshRendererComponent>(e).vertexBuffer = upload_.buffer;
            world_->ecs().get<DeformedMeshHistory>(e).previousVertices = previous;
        }
    }
    return true;
}

void MmdMesh::set_pose(const math::Transform &pose, bool visible) {
    for (auto id : draws_) {
        auto &item = world_->ecs().get<render::TransformComponent>(id);
        item.local = pose;
        item.visible = visible;
    }
}

void MmdMesh::release(Renderer &renderer) {
    if (!world_)
        return;
    for (auto entity : draws_)
        if (world_->ecs().valid(entity))
            world_->ecs().destroy(entity);
    draws_.clear();
    ink_.clear();
    faces_.clear();
    world_ = nullptr;
    // On rollback or mesh swap the pipeline may still own these materials.
    // Only BaseColor is mesh-owned. Reuse a library texture from the active
    // layout as a placeholder until the material library is released.
    for (auto handle : materials_) {
        const auto *desc = renderer.resource_description(handle);
        const auto *material = desc ? std::get_if<MaterialDesc>(desc) : nullptr;
        if (!material)
            continue;
        const auto fallback = std::find_if(material->bindings.begin(), material->bindings.end(),
            [](const DescriptorBinding &slot) {
                return slot.type == DescriptorType::Texture && slot.name != "BaseColor";
            });
        if (fallback != material->bindings.end())
            renderer.update_material_binding(handle, {"BaseColor", fallback->resource,
                                                       DescriptorType::Texture, 0});
    }
    materials_.clear();
    renderer.destroy_resource(indices_);
    renderer.destroy_resource(upload_.buffer);
    if (alternate_) renderer.destroy_resource(alternate_);
    alternate_ = {};
    indices_ = {};
    upload_ = {};
    for (auto texture : textures_)
        renderer.destroy_resource(texture);
    textures_.clear();
}
} // namespace shinkou::mmd
