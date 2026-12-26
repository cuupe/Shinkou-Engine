#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "DlssApiV2.h"
#include <type_traits>

int main() {
    using namespace shinkou::ngx;
    static_assert(sizeof(Interface) == 5 * sizeof(void *));
    static_assert(std::is_standard_layout_v<GenerationFrame> &&
                  std::is_standard_layout_v<ReconstructionFrame>);
    HMODULE module = LoadLibraryW(L"ShinkouDlss.dll");
    if (!module)
        return 1;
    auto v1 = reinterpret_cast<GetInterface>(GetProcAddress(module, "shinkou_dlss_v1"));
    auto v2 = reinterpret_cast<GetInterfaceV2>(GetProcAddress(module, "shinkou_dlss_v2"));
    if (!v1 || !v2)
        return 2;
    auto api = v2();
    if (!api || api->size != sizeof(InterfaceV2) || api->version != 2 || api->base != v1() ||
        api->capabilities(nullptr) ||
        api->reconstructionResolution(nullptr, 1, 64, 64, nullptr, nullptr))
        return 3;
    GenerationFrame fg{};
    ReconstructionFrame rr{};
    if (api->generate(nullptr, &fg) == Result::Recorded ||
        api->reconstruct(nullptr, &rr) == Result::Recorded ||
        api->complete(nullptr, Feature::Generation, nullptr, 0) ||
        api->release(nullptr, Feature::Reconstruction))
        return 4;
    FreeLibrary(module);
    return 0;
}
