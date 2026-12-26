#pragma once
#include "shinkou/render/RenderTypes.h"
#include <cstddef>
#include <algorithm>
#include <array>
#include <vector>

namespace shinkou::render::render_detail {
// Only for internal shaders indexing by SV_InstanceID and a draw with
// an explicit instance count. The padded tail is zero-initialized and
// never submitted. Ordinary user SRVs keep their exact GetDimensions.
inline std::size_t instance_upload_bytes(BackendApi api, std::size_t bytes) noexcept {
    if (api != BackendApi::DirectX11 || bytes < 16384) return bytes;
    const std::size_t block = bytes < 262144 ? 4096 : 65536;
    return ((bytes + block - 1) / block) * block;
}

// CPU scratch only. Recycle at graph reset, after the native backends
// have copied all data. No render-graph copy, alias or queue owns a
// reference into this storage. Only keep uploads from the last reset.
struct InstanceUploads {
    using Bytes = std::vector<std::uint8_t>;
    std::array<Bytes, 64> blocks;
    std::size_t count{}, bytes{};
    void begin() {
        while (count) Bytes{}.swap(blocks[--count]);
        bytes = 0;
    }
    void recycle(Bytes &source) {
        if (source.size() < 16384 || count == blocks.size() ||
            source.capacity() > (24u << 20) - bytes) return;
        bytes += source.capacity();
        blocks[count++].swap(source);
    }
    // Callers always overwrite the full logical range before graph publication.
    void prepare(Bytes &out, BackendApi api, std::size_t logical) {
        auto size = instance_upload_bytes(api, logical);
        if (out.capacity() < size && size >= 16384) {
            std::size_t best = count;
            for (std::size_t i = 0; i < count; ++i) {
                const auto capacity = blocks[i].capacity();
                if (capacity >= size && capacity - size <= std::max<std::size_t>(65536, size/4) &&
                    (best == count || capacity < blocks[best].capacity())) {
                    best = i;
                    if (capacity == size) break;
                }
            }
            if (best < count) {
                bytes -= blocks[best].capacity();
                out = std::move(blocks[best]);
                if (best != --count) blocks[best].swap(blocks[count]);
            } else if (size <= (4u << 20)) {
                out.reserve((size + 65535) & ~std::size_t(65535));
            }
        }
        out.resize(size);
        std::fill(out.begin() + logical, out.end(), 0);
    }
};
inline InstanceUploads &instance_uploads() {
    thread_local InstanceUploads pool;
    return pool;
}
} // namespace shinkou::render::render_detail
