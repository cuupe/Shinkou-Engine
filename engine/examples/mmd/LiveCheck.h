#pragma once

#include "shinkou/render/Renderer.h"
#include <windows.h>
#include <wincodec.h>
#include <cstring>
#include <filesystem>
#include <stdexcept>

namespace shinkou::mmd {
// Inspect only this sample's own presented client area. The ordinary hidden
// probe uses an explicit texture and cannot detect a missing swapchain RTV.
inline render::TextureReadback inspect_live_window(HWND hwnd) {
    RECT rect{};
    if (!GetClientRect(hwnd,&rect) || rect.right <= 0 || rect.bottom <= 0 ||
        !IsWindowVisible(hwnd) || IsIconic(hwnd))
        throw std::runtime_error("The presentation probe requires a visible client area");
    render::TextureReadback image;
    image.width = static_cast<unsigned>(rect.right);
    image.height = static_cast<unsigned>(rect.bottom);
    image.rowPitch = image.width*4u;
    image.data.resize(image.rowPitch*image.height);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = rect.right;
    info.bmiHeader.biHeight = -rect.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    const auto dc = CreateCompatibleDC(nullptr);
    if (!dc) throw std::runtime_error("Window probe DC creation failed");
    void *pixels{};
    const auto bitmap = CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
    const auto old = bitmap ? SelectObject(dc,bitmap) : nullptr;
    constexpr UINT fullContent = 2; // PW_RENDERFULLCONTENT on Windows 8.1+
    const bool ok = old && pixels && PrintWindow(hwnd,dc,PW_CLIENTONLY | fullContent);
    if (ok) {
        GdiFlush();
        std::memcpy(image.data.data(),pixels,image.data.size());
    }
    if (old) SelectObject(dc,old);
    if (bitmap) DeleteObject(bitmap);
    DeleteDC(dc);
    if (!ok) throw std::runtime_error("Cannot read the presented window");
    return image;
}

// Smoke test only. The normal swapchain loop never reads a frame back.
template<typename T> struct WicHandle {
    T *value{};
    WicHandle() = default;
    WicHandle(const WicHandle &) = delete;
    WicHandle &operator=(const WicHandle &) = delete;
    ~WicHandle() { if (value) value->Release(); }
    T *operator->() { return value; }
};

inline void save_live_check(const std::filesystem::path &path, render::TextureReadback &image) {
    WicHandle<IWICImagingFactory> factory;
    WicHandle<IWICBitmapEncoder> encoder;
    WicHandle<IWICBitmapFrameEncode> frame;
    WicHandle<IWICStream> stream;
    const auto check = [](HRESULT result) {
        if (FAILED(result))
            throw std::runtime_error("Cannot save live preview PNG");
    };
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(&factory.value)));
    check(factory->CreateStream(&stream.value));
    check(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE));
    check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder.value));
    check(encoder->Initialize(stream.value,WICBitmapEncoderNoCache));
    check(encoder->CreateNewFrame(&frame.value,nullptr));
    check(frame->Initialize(nullptr));
    check(frame->SetSize(image.width,image.height));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    check(frame->SetPixelFormat(&format));
    if (!IsEqualGUID(format,GUID_WICPixelFormat32bppBGRA))
        throw std::runtime_error("PNG encoder cannot accept BGRA");
    for (std::size_t i = 3; i < image.data.size(); i += 4)
        image.data[i] = 255;
    check(frame->WritePixels(image.height,static_cast<UINT>(image.rowPitch),
                             static_cast<UINT>(image.data.size()),image.data.data()));
    check(frame->Commit());
    check(encoder->Commit());
}
} // namespace shinkou::mmd
