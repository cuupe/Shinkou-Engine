#pragma once

#include "shinkou/render/RenderBackend.h"
#include <algorithm>
#include <limits>

namespace shinkou::render::render_detail {
// Creation already owns the upload bytes in TextureDesc. Borrow them until
// the native staging copy is finished, including multi-megabyte base levels.
struct TextureUpload {
    ResourceHandle texture;
    std::uint32_t mipLevel, layer, width, height;
    std::size_t rowPitch;
    const std::vector<std::uint8_t> &data;
    std::uint32_t x{}, y{};
    bool beginTransfer{true}, endTransfer{true};
};

// A strictly increasing (array layer, mip) run cannot write a subresource
// twice. Keep that run in the transfer layout, with a barrier at each end.
// Unordered/repeated writes start another run and ordinary updates stand alone.
inline TextureUpload initial_upload(ResourceHandle texture,
                                    const std::vector<TextureDesc::SubresourceData> &levels,
                                    std::size_t index) noexcept {
    const auto &s = levels[index];
    const auto precedes = [](const auto &a, const auto &b) {
        return a.layer < b.layer || (a.layer == b.layer && a.mipLevel < b.mipLevel);
    };
    return {texture, s.mipLevel, s.layer, s.width, s.height, s.rowPitch, s.data, 0, 0,
            index == 0 || !precedes(levels[index - 1], s),
            index + 1 == levels.size() || !precedes(s, levels[index + 1])};
}

struct TextureTransfer {
    std::size_t rowBytes{}, pitch{};
    std::uint32_t rows{};
    explicit operator bool() const noexcept { return rows != 0; }
};

// Offsets and extents are in texels. A partial BC block is only legal at
// the edge of a mip. Pitches count bytes between consecutive block rows.
inline TextureTransfer transfer_layout(TextureFormat format, std::uint32_t mipWidth,
                                        std::uint32_t mipHeight, std::uint32_t x, std::uint32_t y,
                                        std::uint32_t width, std::uint32_t height,
                                        std::size_t pitch, std::size_t dataSize) noexcept {
    if (!width || !height || x > mipWidth || y > mipHeight ||
        width > mipWidth - x || height > mipHeight - y)
        return {};
    const auto block = texture_format_block_bytes(format);
    const auto unit = block ? block : texture_format_bytes_per_pixel(format);
    if (block && ((x | y) % 4 || (width % 4 && width != mipWidth - x) ||
                  (height % 4 && height != mipHeight - y) || pitch % block))
        return {};
    const auto columns = block ? 1 + (width - 1) / 4 : width;
    const auto rows = block ? 1 + (height - 1) / 4 : height;
    if (!unit || columns > std::numeric_limits<std::size_t>::max() / unit)
        return {};
    const auto rowBytes = std::size_t(columns) * unit;
    if (!pitch) pitch = rowBytes;
    if (pitch < rowBytes || pitch > UINT32_MAX || pitch > dataSize / rows)
        return {};
    return {rowBytes, pitch, rows};
}

template<class Region>
inline TextureTransfer transfer_layout(TextureFormat format, std::uint32_t width,
                                       std::uint32_t height, const Region &u) noexcept {
    if (u.mipLevel >= 32) return {};
    return transfer_layout(format, std::max(1u, width >> u.mipLevel),
                            std::max(1u, height >> u.mipLevel), u.x, u.y, u.width, u.height,
                            u.rowPitch, u.data.size());
}

inline bool valid_bc_payload(const TextureDesc &t) noexcept {
    const auto format = texture_format_of(t);
    if (!t.initialData.empty() &&
        !transfer_layout(format, t.width, t.height, 0, 0, t.width, t.height, 0, t.initialData.size()))
        return false;
    const auto levels = t.mipLevels ? t.mipLevels : texture_full_mip_count(t);
    for (const auto &s : t.initialSubresources) {
        if (s.layer >= t.layers || s.mipLevel >= levels || s.mipLevel >= 32)
            return false;
        const auto width = std::max(1u, t.width >> s.mipLevel);
        const auto height = std::max(1u, t.height >> s.mipLevel);
        if (s.width != width || s.height != height ||
            !transfer_layout(format, width, height, 0, 0, width, height, s.rowPitch, s.data.size()))
            return false;
    }
    return true;
}
} // namespace shinkou::render::render_detail
