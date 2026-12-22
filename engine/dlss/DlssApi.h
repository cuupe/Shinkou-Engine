#pragma once
#include <cstdint>

// Private C ABI between MinGW / MSVC hosts and the optional NGX module.
// No C++ library objects or ownership cross the module boundary.
namespace shinkou::ngx {
enum class Api : std::uint32_t { D3D11, D3D12, Vulkan };
struct Image {
    void *resource;
    void *view;
    std::uint32_t format;
};
struct Frame {
    Image color, depth, motion, output;
    void *commands;
    std::uint32_t width, height, outputWidth, outputHeight, quality, reset;
    float jitterX, jitterY, milliseconds;
};
struct Interface {
    int (*extensions)(void *instance, void *gpu, const char **names, unsigned capacity);
    void *(*create)(Api api, void *device, void *instance, void *gpu, bool *available);
    void (*destroy)(void *context);
    bool (*resolution)(void *context, unsigned quality, unsigned width, unsigned height,
                       unsigned *w, unsigned *h);
    bool (*evaluate)(void *context, const Frame *frame);
};
using GetInterface = const Interface *(*)();
} // namespace shinkou::ngx
