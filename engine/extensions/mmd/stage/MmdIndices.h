#pragma once

#include "shinkou/render/RenderTypes.h"
#include <algorithm>
#include <cstring>

namespace shinkou::mmd {
struct MmdIndexBuffer {
    render::BufferDesc buffer;
    std::int32_t outlineVertexOffset{};
};

// The PMX and outline streams are already validated by MmdMesh::create.
// Keep one buffer and preserve firstIndex in elements for every material.
inline MmdIndexBuffer pack_mmd_indices(const std::vector<std::uint32_t> &body,
                                       const std::vector<std::uint32_t> &outline,
                                       std::uint32_t firstOutlineVertex) {
    const auto fits = [](const auto &indices, std::uint32_t base) {
        return std::all_of(indices.begin(), indices.end(), [base](std::uint32_t i) {
            return i >= base && i - base <= UINT16_MAX;
        });
    };
    MmdIndexBuffer result;
    bool compact = fits(body, 0);
    if (compact && !fits(outline, 0)) {
        // The inverted hull has its own draw, so its indices can be relative
        // to the first hull vertex even when the combined mesh exceeds 64K.
        compact = firstOutlineVertex <= INT32_MAX && fits(outline, firstOutlineVertex);
        if (compact)
            result.outlineVertexOffset = static_cast<std::int32_t>(firstOutlineVertex);
    }
    auto &buffer = result.buffer;
    buffer.indexBuffer = true;
    buffer.stride = compact ? sizeof(std::uint16_t) : sizeof(std::uint32_t);
    buffer.size = (body.size() + outline.size()) * buffer.stride;
    buffer.initialData.resize(buffer.size);
    auto *dst = buffer.initialData.data();
    const auto append = [&](const auto &indices, std::uint32_t base) {
        if (!compact) {
            const auto bytes = indices.size() * sizeof(std::uint32_t);
            std::memcpy(dst, indices.data(), bytes);
            dst += bytes;
            return;
        }
        for (const auto index : indices) {
            const auto value = static_cast<std::uint16_t>(index - base);
            std::memcpy(dst, &value, sizeof(value));
            dst += sizeof(value);
        }
    };
    append(body, 0);
    if (!outline.empty())
        append(outline, result.outlineVertexOffset);
    return result;
}
} // namespace shinkou::mmd
