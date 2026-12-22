#pragma once
#include "BackendCommon.h"
#if defined(SHINKOU_PLATFORM_WINDOWS)
#include <dxgi1_6.h>
#include <windows.h>
namespace shinkou::render {
// Only opt into linear scRGB when Windows Advanced Color is active on
// the window's monitor. Keep the original SDR buffers on unsupported outputs.
inline bool try_scrgb(IDXGISwapChain *chain, UINT width, UINT height) {
    IDXGIOutput *output = nullptr;
    if (FAILED(chain->GetContainingOutput(&output)))
        return false;
    IDXGIOutput6 *advanced = nullptr;
    output->QueryInterface(IID_PPV_ARGS(&advanced));
    output->Release();
    if (!advanced)
        return false;
    DXGI_OUTPUT_DESC1 description{};
    const bool hdr = SUCCEEDED(advanced->GetDesc1(&description)) &&
                     description.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    advanced->Release();
    if (!hdr)
        return false;
    IDXGISwapChain3 *modern = nullptr;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&modern))))
        return false;
    // The DXGI default color space of FP16 chains is linear scRGB.
    const bool enabled =
        SUCCEEDED(modern->ResizeBuffers(0, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, 0));
    modern->Release();
    return enabled;
}

inline std::wstring wide_name(std::string_view name) {
    if (name.empty())
        return {};
    const int length =
        MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), result.data(),
                        length);
    return result;
}

inline const std::wstring &platform_default_ui_font() {
    static const std::wstring value = [] {
        NONCLIENTMETRICSW metrics{};
        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0) != FALSE &&
            metrics.lfMessageFont.lfFaceName[0] != L'\0') {
            return std::wstring(metrics.lfMessageFont.lfFaceName);
        }
        // This is only a last-resort Windows adapter fallback. The portable
        // UI never depends on this family name.
        return std::wstring(L"Segoe UI");
    }();
    return value;
}

inline const std::wstring &platform_default_ui_locale() {
    static const std::wstring value = [] {
        wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
        if (GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH) > 0)
            return std::wstring(locale);
        return std::wstring(L"en-US");
    }();
    return value;
}

inline GpuAdapter describe_adapter(const DXGI_ADAPTER_DESC1 &desc) {
    char name[512]{};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
    return {name,
            desc.VendorId,
            desc.DeviceId,
            (std::uint64_t(std::uint32_t(desc.AdapterLuid.HighPart)) << 32) |
                desc.AdapterLuid.LowPart,
            desc.DedicatedVideoMemory,
            desc.SharedSystemMemory,
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0};
}
inline IDXGIAdapter1 *select_high_performance_adapter(AdapterFilter filter = {}) {
    IDXGIFactory4 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory)
        return nullptr;
    const char *requestedAdapter = std::getenv("SHINKOU_GPU_ADAPTER");
    const bool preferIntegrated =
        requestedAdapter &&
        (_stricmp(requestedAdapter, "integrated") == 0 || _stricmp(requestedAdapter, "igpu") == 0);
    IDXGIAdapter1 *best = nullptr;
    std::uint64_t bestScore = 0;
    for (UINT index = 0;; ++index) {
        IDXGIAdapter1 *adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(index, &adapter)))
            break;
        if (!adapter)
            continue;
        DXGI_ADAPTER_DESC1 description{};
        if (FAILED(adapter->GetDesc1(&description)) ||
            (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
            !filter.matches(description.VendorId, description.DeviceId,
                            describe_adapter(description).luid)) {
            adapter->Release();
            continue;
        }
        // Vendor IDs cannot distinguish desktop GPUs from integrated graphics.
        // This heuristic is only used for the legacy environment preference.
        const bool integrated = description.DedicatedVideoMemory <= (1ull << 30);
        const auto score =
            preferIntegrated
                ? (integrated ? (1ull << 63) : 0ull) +
                      static_cast<std::uint64_t>(description.SharedSystemMemory) / 16ull
                : static_cast<std::uint64_t>(description.DedicatedVideoMemory) +
                      static_cast<std::uint64_t>(description.SharedSystemMemory) / 16ull;
        if (!best || score > bestScore) {
            if (best)
                best->Release();
            best = adapter;
            bestScore = score;
        } else {
            adapter->Release();
        }
    }
    factory->Release();
    return best;
}

} // namespace shinkou::render
#endif
