#pragma once

#include "shinkou/render/RenderGraph.h"
#include <algorithm>
#include <cstring>
#include <type_traits>
#include <utility>

namespace shinkou::render::detail {
// One upload per page, binding a single b3 record at a time. Both the offset
// and the exposed range are multiples of 16 four-float constants on D3D11.1.
class ObjectUniformPage {
    BufferDesc page_;

  public:
    static constexpr std::uint32_t stride = 256;
    static constexpr std::size_t capacity = 65536 / stride;
    static constexpr std::size_t minObjects = 8;

    bool full() const noexcept {
        return page_.initialData.size() == capacity * stride;
    }

    // The caller commits a full page before appending the next distinct object.
    template <typename T> std::uint32_t append(const T &value, std::size_t remaining) {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= stride);
        auto &bytes = page_.initialData;
        if (bytes.empty())
            bytes.reserve(std::min(remaining, capacity) * stride);
        const auto offset = static_cast<std::uint32_t>(bytes.size());
        bytes.resize(offset + stride);
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
        return offset;
    }

    ResourceHandle commit(RenderGraph &graph) {
        page_.uniformBuffer = true;
        page_.stride = 16;
        page_.size = page_.initialData.size();
        return graph.create_buffer(std::exchange(page_, BufferDesc{}));
    }
};
} // namespace shinkou::render::detail
