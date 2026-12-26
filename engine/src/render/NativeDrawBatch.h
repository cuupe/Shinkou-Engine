#pragma once
#include "shinkou/render/RenderBackend.h"
#include <cstddef>
#include <cstdint>

namespace shinkou::render::render_detail {
// Optional backend path. Bind the material and camera on the submission
// thread first. The input is borrowed only for this call.
struct UniformDraw {
    const MeshDraw *mesh;
    ResourceHandle page;
    std::uint32_t offset;
};
struct NativeDrawBatch {
    static constexpr std::size_t threshold=512;
    virtual ~NativeDrawBatch()=default;
    virtual bool draw_batch(const UniformDraw *,std::size_t)=0;
    virtual std::uint64_t native_lists() const noexcept=0;
};
} // namespace shinkou::render::render_detail
