#include "EditorSurface.h"
#include "shinkou/ui/Performance.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#ifdef SHINKOU_PLATFORM_WINDOWS
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>
#endif
namespace shinkou::editor {
using namespace render;
#ifdef SHINKOU_PLATFORM_WINDOWS
using Microsoft::WRL::ComPtr;
namespace {
std::wstring wide(std::string_view text) {
    const auto n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring result(n, 0);
    if (n)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), n);
    return result;
}
D2D1_RECT_F box(ui::Rect r) {
    return {r.x, r.y, r.x + r.width, r.y + r.height};
}
} // namespace
struct EditorSurface::Raster {
    bool ownsCom{SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))};
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> pixels;
    ComPtr<ID2D1Factory> factory;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteFactory> fonts;
    std::map<std::pair<float, ui::TextAlign>, ComPtr<IDWriteTextFormat>> formats;
    // DirectWrite layout is in DIPs. Cache bounded labels independently of
    // position and DPI so scrolling rows reuse the same shaping results.
    struct Label {
        std::string text;
        float width{}, height{}, size{};
        ui::TextAlign alignment{};
        ComPtr<IDWriteTextLayout> layout;
    };
    std::array<Label, 256> labels{};
    unsigned width = 0, height = 0;
    ~Raster() {
        for (auto &label : labels)
            label.layout.Reset();
        formats.clear();
        brush.Reset();
        target.Reset();
        pixels.Reset();
        fonts.Reset();
        factory.Reset();
        wic.Reset();
        if (ownsCom)
            CoUninitialize();
    }
    bool resize(unsigned w, unsigned h) {
        if (target && brush && w == width && h == height)
            return true;
        target.Reset();
        brush.Reset();
        pixels.Reset();
        if (!wic && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_PPV_ARGS(wic.GetAddressOf()))))
            return false;
        if (!factory &&
            FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())))
            return false;
        if (!fonts &&
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown **>(fonts.GetAddressOf()))))
            return false;
        if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
                                     &pixels)))
            return false;
        auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(factory->CreateWicBitmapRenderTarget(pixels.Get(), props, &target)))
            return false;
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        if (FAILED(target->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &brush)))
            return false;
        width = w;
        height = h;
        return true;
    }
    IDWriteTextFormat *format(const ui::UiDrawCommand &c) {
        auto &f = formats[{c.fontSize, c.textAlign}];
        if (!f) {
            if (FAILED(fonts->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                               DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                               c.fontSize, L"zh-CN", &f)))
                return nullptr;
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetTextAlignment(c.textAlign == ui::TextAlign::Center ? DWRITE_TEXT_ALIGNMENT_CENTER
                                : c.textAlign == ui::TextAlign::End
                                    ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                    : DWRITE_TEXT_ALIGNMENT_LEADING);
            ComPtr<IDWriteInlineObject> ellipsis;
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            if (SUCCEEDED(fonts->CreateEllipsisTrimmingSign(f.Get(), &ellipsis)))
                f->SetTrimming(&trimming, ellipsis.Get());
        }
        return f.Get();
    }
    void draw_label(const ui::UiDrawCommand &c, D2D1_RECT_F bounds) {
        if (c.rect.width <= 0 || c.rect.height <= 0 || c.text.empty())
            return;
        auto &slot = labels[core::hash_string(c.text) % labels.size()];
        if (c.text.size() <= 192) {
            if (!slot.layout || slot.text != c.text || slot.width != c.rect.width ||
                slot.height != c.rect.height || slot.size != c.fontSize ||
                slot.alignment != c.textAlign) {
                auto *f = format(c);
                if (!f)
                    return;
                const auto str = wide(c.text);
                slot.layout.Reset();
                if (FAILED(fonts->CreateTextLayout(str.data(), UINT32(str.size()), f, c.rect.width,
                                                   c.rect.height, &slot.layout)))
                    return;
                slot.text = c.text;
                slot.width = c.rect.width;
                slot.height = c.rect.height;
                slot.size = c.fontSize;
                slot.alignment = c.textAlign;
            }
            target->DrawTextLayout({bounds.left, bounds.top}, slot.layout.Get(), brush.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else if (auto *f = format(c)) {
            const auto str = wide(c.text);
            target->DrawText(str.data(), UINT32(str.size()), f, bounds, brush.Get(),
                             D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }
    bool paint(const ui::UiRenderList &list, const std::vector<PixelBox> &bounds, PixelBox patch,
               unsigned w, unsigned h, TextureUpdate *result) {
        if (!resize(w, h))
            return false;
        target->SetDpi(96 * list.dpi_scale(), 96 * list.dpi_scale());
        target->BeginDraw();
        const auto dpi = list.dpi_scale();
        // Keep Direct2D's geometry clipping away from the pixels we copy.
        // Stroke caps and rounded corners can otherwise change coverage at a tile edge.
        constexpr int guard = 16;
        const auto paintBox = PixelBox{patch.left - guard, patch.top - guard, patch.right + guard,
                                       patch.bottom + guard}
                                  .intersect({0, 0, int(w), int(h)});
        target->PushAxisAlignedClip(
            {paintBox.left / dpi, paintBox.top / dpi, paintBox.right / dpi, paintBox.bottom / dpi},
            D2D1_ANTIALIAS_MODE_ALIASED);
        target->Clear(D2D1::ColorF(0, 0, 0, 0));
        size_t index = 0;
        for (const auto &c : list.commands()) {
            using Type = ui::DrawCommandType;
            const auto footprint = bounds[index++];
            if (c.type != Type::BeginClip && c.type != Type::EndClip &&
                footprint.intersect(paintBox).empty())
                continue;
            const auto r = box(c.rect);
            brush->SetColor({c.color.r, c.color.g, c.color.b, c.color.a});
            switch (c.type) {
            case Type::BeginClip:
                target->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
                break;
            case Type::EndClip:
                target->PopAxisAlignedClip();
                break;
            case Type::Rect:
                if (c.rounding > 0)
                    target->FillRoundedRectangle({r, c.rounding, c.rounding}, brush.Get());
                else
                    target->FillRectangle(r, brush.Get());
                break;
            case Type::Border:
                target->DrawRectangle(r, brush.Get(), c.thickness);
                break;
            case Type::Line:
                target->DrawLine({c.from.x, c.from.y}, {c.to.x, c.to.y}, brush.Get(), c.thickness);
                break;
            case Type::Text:
                draw_label(c, r);
                break;
            case Type::Image:
                if (c.texture) {
                    target->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
                    target->Clear(D2D1::ColorF(0, 0, 0, 0));
                    target->PopAxisAlignedClip();
                } else if (c.imageSnapshot && c.imageSnapshot->valid()) {
                    const auto &img = *c.imageSnapshot;
                    ComPtr<ID2D1Bitmap> bitmap;
                    if (SUCCEEDED(target->CreateBitmap(
                            {img.width, img.height}, img.bgraPremultiplied.data(), img.width * 4,
                            D2D1::BitmapProperties(target->GetPixelFormat()), &bitmap)))
                        target->DrawBitmap(bitmap.Get(), r);
                }
                break;
            default:
                break;
            }
        }
        target->PopAxisAlignedClip();
        if (FAILED(target->EndDraw())) {
            target.Reset();
            return false;
        }
        if (!result)
            return true;
        auto &output = *result;
        output.x = patch.left;
        output.y = patch.top;
        output.width = patch.width();
        output.height = patch.height();
        output.rowPitch = output.width * 4u;
        const auto size = output.rowPitch * output.height;
        if (output.data.capacity() > 1024 * 1024 && output.data.capacity() > size * 4)
            std::vector<std::uint8_t>().swap(output.data);
        output.data.resize(size);
        const WICRect rect{patch.left, patch.top, patch.width(), patch.height()};
        return SUCCEEDED(pixels->CopyPixels(&rect, UINT(output.rowPitch), UINT(output.data.size()),
                                            output.data.data()));
    }
};
#else
struct EditorSurface::Raster {
    bool paint(const ui::UiRenderList &, const std::vector<PixelBox> &, PixelBox, unsigned,
               unsigned, TextureUpdate *) {
        return false;
    }
};
#endif

bool EditorSurface::present_window(void *window, const ui::UiRenderList &list, unsigned width,
                                   unsigned height) {
#ifdef SHINKOU_PLATFORM_WINDOWS
    if (!raster_)
        raster_ = std::make_unique<Raster>();
    for (const auto &box : damage_.update(list, int(width), int(height), 1)) {
        if (!raster_->paint(list, damage_.footprints(), box, width, height, nullptr)) {
            damage_.invalidate();
            return false;
        }
        const RECT dirty{box.left, box.top, box.right, box.bottom};
        InvalidateRect(static_cast<HWND>(window), &dirty, FALSE);
    }
    return true;
#else
    return false;
#endif
}

bool EditorSurface::blit(void *dc) {
#ifdef SHINKOU_PLATFORM_WINDOWS
    if (!raster_ || !raster_->pixels)
        return false;
    const int width = int(raster_->width), height = int(raster_->height);
    const WICRect bounds{0, 0, width, height};
    ComPtr<IWICBitmapLock> lock;
    if (FAILED(raster_->pixels->Lock(&bounds, WICBitmapLockRead, &lock)))
        return false;
    UINT bytes{}, pitch{};
    BYTE *data{};
    if (FAILED(lock->GetStride(&pitch)) || pitch < UINT(width) * 4 || pitch % 4 ||
        FAILED(lock->GetDataPointer(&bytes, &data)) ||
        bytes < pitch * (height - 1) + UINT(width) * 4)
        return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = LONG(pitch / 4);
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    return StretchDIBits(static_cast<HDC>(dc), 0, 0, width, height, 0, 0, width, height, data,
                         &info, DIB_RGB_COLORS, SRCCOPY) > 0;
#else
    return false;
#endif
}

EditorSurface::EditorSurface() = default;
EditorSurface::~EditorSurface() = default;
void EditorSurface::release(Renderer &r) {
    for (auto resource : {texture_, pipeline_, vertex_, fragment_, sampler_})
        if (resource)
            r.destroy_resource(resource);
    vertex_ = fragment_ = texture_ = pipeline_ = sampler_ = {};
    raster_.reset();
    damage_ = {};
    pixels_ = {};
    idleFrames_ = width_ = height_ = 0;
    generation_ = 0;
}
bool EditorSurface::submit(Renderer &r, const ui::UiRenderList &list, unsigned width,
                           unsigned height) {
    uploaded_ = patches_ = 0;
    if (r.capabilities().api == BackendApi::Null || !width || !height)
        return true;
    if (!pipeline_) {
        ShaderDesc vs;
        vs.name = "editor_composite_vs";
        vs.profile = "vs_5_0";
        vs.source = R"(
float4 main(uint id:SV_VertexID):SV_Position {
    float2 p[6]={float2(-1,-1),float2(-1,1),float2(1,1),float2(-1,-1),float2(1,1),float2(1,-1)};
    return float4(p[id],0,1);
})";
        ShaderDesc ps;
        ps.stage = ShaderStage::Fragment;
        ps.name = "editor_composite_ps";
        ps.profile = "ps_5_0";
        ps.source = R"(
Texture2D Canvas:register(t0);
SamplerState Linear:register(s1);
Texture2D A:register(t3);
Texture2D B:register(t5);
Texture2D C:register(t7);
cbuffer Surfaces:register(b4){float4 bounds[3];};
float4 main(float4 pixel:SV_Position):SV_Target {
    float4 ui=Canvas.Load(int3(pixel.xy,0));
    if(ui.a>0.999)return ui;
    float3 scene=0;
    float2 a=(pixel.xy-bounds[0].xy)/bounds[0].zw;
    float2 b=(pixel.xy-bounds[1].xy)/bounds[1].zw;
    float2 c=(pixel.xy-bounds[2].xy)/bounds[2].zw;
    if(all(a>=0)&&all(a<1))scene=A.SampleLevel(Linear,a,0).rgb;
    if(all(b>=0)&&all(b<1))scene=B.SampleLevel(Linear,b,0).rgb;
    if(all(c>=0)&&all(c<1))scene=C.SampleLevel(Linear,c,0).rgb;
    return float4(ui.rgb+scene*(1-ui.a),1);
})";
        vertex_ = r.create_shader(vs);
        fragment_ = r.create_shader(ps);
        sampler_ = r.create_sampler({});
        PipelineDesc p;
        p.name = "editor_composite";
        p.vertexShader = vertex_.id;
        p.fragmentShader = fragment_.id;
        p.depthTest = p.depthWrite = p.vertexInput = false;
        p.cullMode = "none";
        p.colorFormat = "bgra8";
        p.depthFormat = "none";
        if (vertex_ && fragment_ && sampler_)
            pipeline_ = r.create_pipeline(p);
        if (!pipeline_) {
            release(r);
            return false;
        }
        raster_ = std::make_unique<Raster>();
    }
    if (!texture_ || width != width_ || height != height_) {
        // The WIC bitmap is already the backing store. A second persistent CPU
        // copy would be duplicated by resource imports and every small update.
        TextureDesc desc;
        desc.width = width;
        desc.height = height;
        desc.format = "bgra8";
        desc.retainCpuCopy = false;
        auto next = r.create_texture(desc);
        if (!next)
            return false;
        if (texture_)
            r.destroy_resource(texture_);
        texture_ = next;
        width_ = width;
        height_ = height;
        damage_.invalidate();
    }
    if (generation_ != r.device_generation()) {
        generation_ = r.device_generation();
        damage_.invalidate();
    }
    const auto limit = r.capabilities().api == BackendApi::DirectX11 ? 4u : 1u;
    // Reference mode for pixel comparisons in the capture harness.
    static const bool reference = [] {
        const auto *value = std::getenv("SHINKOU_UI_FULL_REPAINT");
        return value && std::string_view(value) == "1";
    }();
    if (reference)
        damage_.invalidate();
    const auto &patches = damage_.update(list, int(width), int(height), limit);
    if (patches.empty()) {
        ui::ui_performance().add(ui::UiStage::CacheHit, 1);
        // A full 4K upload needs ~32 MiB. Keep it for consecutive resizes
        // but don't pin a full-frame staging buffer while the UI is idle.
        if (pixels_.data.capacity() > 1024 * 1024 && ++idleFrames_ >= 30)
            std::vector<std::uint8_t>().swap(pixels_.data);
    } else {
        idleFrames_ = 0;
    }
    for (const auto &patch : patches) {
        {
            ui::UiTimer timer(ui::UiStage::Raster);
            if (!raster_->paint(list, damage_.footprints(), patch, width, height, &pixels_)) {
                damage_.invalidate();
                return false;
            }
        }
        ui::UiTimer upload(ui::UiStage::Upload);
        pixels_.texture = texture_;
        if (!r.update_texture(pixels_)) {
            damage_.invalidate();
            return false;
        }
        uploaded_ += pixels_.data.size();
        ++patches_;
        const auto stage = pixels_.width == width && pixels_.height == height
                               ? ui::UiStage::FullBytes
                               : ui::UiStage::DirtyBytes;
        ui::ui_performance().add(stage, double(pixels_.data.size()));
    }
    ui::UiTimer composite(ui::UiStage::Composite);
    auto &g = r.graph();
    std::vector<ResourceAccess> access;
    auto use = [&](ResourceHandle h) {
        auto desc = r.resource_description(h);
        if (!desc)
            return false;
        g.import_resource(h, *desc);
        access.push_back({h, ResourceUsage::ShaderRead});
        return true;
    };
    if (!use(texture_) || !use(pipeline_) || !use(sampler_))
        return false;
    ResourceHandle sources[3] = {texture_, texture_, texture_};
    math::Vec4 bounds[3] = {{-2, -2, 1, 1}, {-2, -2, 1, 1}, {-2, -2, 1, 1}};
    unsigned n = 0;
    const float scale = list.dpi_scale();
    for (const auto &c : list.commands())
        if (c.type == ui::DrawCommandType::Image && c.texture && n < 3) {
            ResourceHandle h{static_cast<std::uint32_t>(c.texture), ResourceKind::Texture2D};
            if (!use(h))
                return false;
            sources[n] = h;
            bounds[n++] = {c.rect.x * scale, c.rect.y * scale, c.rect.width * scale,
                           c.rect.height * scale};
        }
    BufferDesc data;
    data.size = sizeof(bounds);
    data.stride = 16;
    data.uniformBuffer = true;
    data.initialData.resize(sizeof(bounds));
    std::memcpy(data.initialData.data(), bounds, sizeof(bounds));
    const auto uniforms = g.create_buffer(data);
    auto material = g.create_material({"editor_shell",
                                       pipeline_,
                                       {{"Canvas", texture_, DescriptorType::Texture, 0},
                                        {"Linear", sampler_, DescriptorType::Sampler, 1},
                                        {"A", sources[0], DescriptorType::Texture, 3},
                                        {"B", sources[1], DescriptorType::Texture, 5},
                                        {"C", sources[2], DescriptorType::Texture, 7},
                                        {"Surfaces", uniforms, DescriptorType::UniformBuffer, 4}},
                                       false});
    access.push_back({uniforms, ResourceUsage::UniformBuffer});
    access.push_back({material, ResourceUsage::ShaderRead});
    g.add_pass(
        "editor_composite", std::move(access),
        [material](auto &backend, const auto &) {
            backend.set_render_targets(ResourceHandle{}, ResourceHandle{}, false);
            backend.bind_material(material);
            backend.draw_sprite({});
        },
        RenderQueue::Graphics, true, false);
    return true;
}
} // namespace shinkou::editor
