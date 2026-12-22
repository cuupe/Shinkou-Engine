#include "shinkou/render/WindowsGpu.h"
#if defined(SHINKOU_PLATFORM_WINDOWS)
#include "DxgiAdapter.h"
#endif

namespace shinkou::render {
std::vector<GpuAdapter> enumerate_windows_adapters() {
    std::vector<GpuAdapter> adapters;
#if defined(SHINKOU_PLATFORM_WINDOWS)
    IDXGIFactory1 *factory{};
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        IDXGIAdapter1 *adapter{};
        for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)))
                adapters.push_back(describe_adapter(desc));
            adapter->Release();
        }
        factory->Release();
    }
#endif
    return adapters;
}
RenderDiagnosticsHooks windows_gpu_diagnostics(const GpuAdapter &adapter) {
    RenderDiagnosticsHooks hooks;
#if defined(SHINKOU_PLATFORM_WINDOWS)
    if (!adapter.luid)
        return hooks;
    IDXGIFactory4 *factory{};
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return hooks;
    LUID id{};
    static_assert(sizeof(id) == sizeof(adapter.luid));
    std::memcpy(&id, &adapter.luid, sizeof(id));
    IDXGIAdapter3 *native{};
    auto result = factory->EnumAdapterByLuid(id, IID_PPV_ARGS(&native));
    factory->Release();
    if (FAILED(result))
        return hooks;
    std::shared_ptr<IDXGIAdapter3> gpu(native, [](auto *p) { p->Release(); });
    hooks.queryMemoryBudget = [gpu](GpuMemoryBudgetSnapshot &out) {
        out.source = "DXGI QueryVideoMemoryInfo";
        out.heaps.clear();
        for (auto segment :
             {DXGI_MEMORY_SEGMENT_GROUP_LOCAL, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL}) {
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (FAILED(gpu->QueryVideoMemoryInfo(0, segment, &info)))
                continue;
            GpuMemoryHeapSnapshot heap;
            heap.index = static_cast<unsigned>(segment);
            heap.name = segment == DXGI_MEMORY_SEGMENT_GROUP_LOCAL ? "local" : "non-local";
            heap.budgetBytes = info.Budget;
            heap.usageBytes = info.CurrentUsage;
            heap.availableBytes =
                info.Budget > info.CurrentUsage ? info.Budget - info.CurrentUsage : 0;
            heap.reservedBytes = info.CurrentReservation;
            heap.budgetKnown = true;
            out.heaps.push_back(std::move(heap));
        }
        return !out.heaps.empty();
    };
#else
    (void)adapter;
#endif
    return hooks;
}
} // namespace shinkou::render
