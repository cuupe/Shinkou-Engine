#pragma once
#include "../../../dlss/DlssApiV2.h"
#include "shinkou/render/RenderBackend.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <utility>
#include <type_traits>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#if defined(_WIN64)
#include <windows.h>
#elif defined(__linux__) && defined(__x86_64__)
#include <dlfcn.h>
#endif

namespace shinkou::render {
// Only load a module installed alongside the executable, never a project asset
// or a DLL found via the current working directory.
class DlssRuntime {
    void *module_{}, *context_{};
    const ngx::Interface *api_{};
    const ngx::InterfaceV2 *advanced_{};
    unsigned pending_{};
    inline static std::atomic<unsigned> retiring_{0};

  public:
    DlssRuntime() = default;
    DlssRuntime(const DlssRuntime &) = delete;
    ~DlssRuntime() {
        shutdown([] {});
#if defined(_WIN64)
        if (module_)
            FreeLibrary(static_cast<HMODULE>(module_));
#elif defined(__linux__) && defined(__x86_64__)
        if (module_)
            dlclose(module_);
#endif
    }
    bool load() {
        if (retiring_.load())
            return false;
        if (module_)
            return api_ != nullptr;
        ngx::GetInterface entry = nullptr;
#if defined(_WIN64)
        wchar_t file[32768];
        const auto length = GetModuleFileNameW(nullptr, file, 32768);
        if (!length || length >= 32768)
            return false;
        const auto path = std::filesystem::path(file).parent_path() / L"ShinkouDlss.dll";
        auto library = LoadLibraryExW(
            path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        module_ = library;
        if (library) {
            auto function = GetProcAddress(library, "shinkou_dlss_v1");
            static_assert(sizeof(entry) == sizeof(function));
            std::memcpy(&entry, &function, sizeof(entry));
            auto optional=GetProcAddress(library,"shinkou_dlss_v2");
            ngx::GetInterfaceV2 v2{};
            std::memcpy(&v2,&optional,sizeof(v2));
            const auto *table=v2 ? v2() : nullptr;
            if (table && table->version==2 && table->size>=sizeof(ngx::InterfaceV2))
                advanced_=table;
        }
#elif defined(__linux__) && defined(__x86_64__)
        std::error_code error;
        auto file = std::filesystem::read_symlink("/proc/self/exe", error);
        if (error || !file.is_absolute())
            return false;
        module_ = dlopen((file.parent_path() / "libShinkouDlss.so").c_str(), RTLD_NOW | RTLD_LOCAL);
        if (module_)
            entry = reinterpret_cast<ngx::GetInterface>(dlsym(module_, "shinkou_dlss_v1"));
#endif
        api_ = entry ? entry() : nullptr;
        return api_ != nullptr;
    }
    template <class Available>
    bool extensions(std::vector<const char *> &enabled, Available available,
                    void *instance = nullptr, void *gpu = nullptr) {
        if (!load())
            return false;
        const char *names[64]{};
        const int count = api_->extensions(instance, gpu, names, 64);
        if (count < 0 || count > 64)
            return false;
        for (int i = 0; i < count; ++i)
            if (!available(names[i]))
                return false;
        for (int i = 0; i < count; ++i)
            if (std::none_of(enabled.begin(), enabled.end(),
                             [&](const char *name) { return std::strcmp(name, names[i]) == 0; }))
                enabled.push_back(names[i]);
        return true;
    }
    bool initialize(ngx::Api api, void *device, void *instance = nullptr, void *gpu = nullptr) {
        bool available = false;
        if (load())
            context_ = api_->create(api, device, instance, gpu, &available);
        return context_ && available;
    }
    unsigned features() const noexcept {
        return context_ && advanced_ && advanced_->base==api_ ? advanced_->capabilities(context_) : 0u;
    }
    bool reconstruction_size(unsigned quality,unsigned w,unsigned h,unsigned &iw,unsigned &ih) {
        return (features() & unsigned(ngx::Feature::Reconstruction)) &&
               advanced_->reconstructionResolution(context_,quality,w,h,&iw,&ih);
    }
    template<class Frame> ngx::Result record(const Frame &frame) {
        constexpr bool generate=std::is_same_v<Frame,ngx::GenerationFrame>;
        constexpr auto feature=generate ? ngx::Feature::Generation : ngx::Feature::Reconstruction;
        if (!(features() & unsigned(feature))) return ngx::Result::Unsupported;
        if (pending_ & unsigned(feature)) return ngx::Result::Busy;
        ngx::Result result;
        if constexpr (generate) result=advanced_->generate(context_,&frame);
        else result=advanced_->reconstruct(context_,&frame);
        if (result==ngx::Result::Recorded) pending_|=unsigned(feature);
        return result;
    }
    bool release_effect(ngx::Feature feature) noexcept {
        if (!(features() & unsigned(feature))) return true;
        return !(pending_ & unsigned(feature)) && advanced_->release(context_,feature);
    }
    bool complete_effects(void *fence,std::uint64_t value) noexcept {
        if (!pending_) return true;
        for (auto feature : {ngx::Feature::Generation,ngx::Feature::Reconstruction})
            if (pending_ & unsigned(feature)) {
                if (!advanced_->complete(context_,feature,fence,value)) return false;
                pending_&=~unsigned(feature);
            }
        return true;
    }
    template <class ReleaseDevice> void shutdown(ReleaseDevice releaseDevice) noexcept {
        if (!context_) {
            releaseDevice();
            return;
        }
        auto *context = std::exchange(context_, nullptr);
#if defined(_WIN64)
        // Some driver builds wait indefinitely for NvTelemetry during Shutdown1.
        // Keep the module and the device alive until the driver actually returns.
        // Never terminate a driver thread or re-enter NGX during that interval.
        struct Retirement {
            const ngx::Interface *api;
            void *context;
            HMODULE module;
            ReleaseDevice release;
            static DWORD WINAPI run(void *opaque) {
                std::unique_ptr<Retirement> item(static_cast<Retirement *>(opaque));
                item->api->destroy(item->context);
                item->release();
                FreeLibrary(item->module);
                --retiring_;
                return 0;
            }
        };
        auto *item = new (std::nothrow)
            Retirement{api_, context, static_cast<HMODULE>(module_), releaseDevice};
        if (item) {
            ++retiring_;
            HANDLE thread = CreateThread(nullptr, 0, &Retirement::run, item, 0, nullptr);
            if (thread) {
                module_ = nullptr;
                if (WaitForSingleObject(thread, 2000) != WAIT_OBJECT_0)
                    std::fprintf(stderr, "NGX shutdown still pending in NVIDIA driver; "
                                         "DLSS disabled until cleanup completes.\n");
                CloseHandle(thread);
                return;
            }
            --retiring_;
            delete item;
        }
#endif
        api_->destroy(context);
        releaseDevice();
    }
    bool resolution(DlssMode mode, unsigned width, unsigned height, unsigned &w, unsigned &h) {
        return context_ && mode >= DlssMode::Quality && mode <= DlssMode::DLAA &&
               api_->resolution(context_, static_cast<unsigned>(mode), width, height, &w, &h);
    }
    template <class Lookup> bool evaluate(const DlssFrame &f, void *commands, Lookup lookup) {
        if (!context_ || !commands)
            return false;
        const ngx::Frame frame{lookup(f.color),  lookup(f.depth),
                               lookup(f.motion), lookup(f.output),
                               commands,         f.width,
                               f.height,         f.outputWidth,
                               f.outputHeight,   static_cast<unsigned>(f.mode),
                               f.reset,          f.jitterX,
                               f.jitterY,        f.deltaSeconds * 1000.0f};
        return frame.color.resource && frame.depth.resource && frame.motion.resource &&
               frame.output.resource && api_->evaluate(context_, &frame);
    }
};
} // namespace shinkou::render
