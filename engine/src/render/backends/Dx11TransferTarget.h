#pragma once
#include "shinkou/render/RenderTypes.h"
struct ID3D11Texture2D;
namespace shinkou::render {
// Private to native passes. The pointer is borrowed only during pass recording.
struct Dx11TransferTarget {
    virtual ID3D11Texture2D *transfer_target(ResourceHandle) noexcept = 0;
  protected:
    ~Dx11TransferTarget() = default;
};
} // namespace shinkou::render
