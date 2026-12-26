#pragma once

#include "shinkou/render/RenderTypes.h"
#include <filesystem>
#include <memory>

namespace shinkou::jobs { class JobSystem; }

namespace shinkou::render {
class Renderer;

// Immutable DDS or KTX2 file index. Construction reads metadata only.
// Supports native BC 2D images and 2D arrays. Malformed files and failed
// reads throw std::runtime_error. Each read uses an independent stream.
class TextureMipSource final {
    struct Level {
        std::uint64_t offset{}, stride{};
        std::size_t rowBytes{}, layerBytes{};
    };
    std::filesystem::path path_;
    TextureDesc desc_;
    std::vector<Level> levels_;
    std::uint64_t fileBytes_{};

  public:
    explicit TextureMipSource(const std::filesystem::path &path);
    const TextureDesc &metadata() const noexcept { return desc_; }
    std::size_t bytes(unsigned firstMip = 0, unsigned endMip = 0) const;
    // Half-open level range, renumbered from zero. Zero endMip means the end.
    TextureDesc read(unsigned firstMip = 0, unsigned endMip = 0,
                     std::size_t maxBytes = 512u << 20) const;
};

struct TextureStreamBudget {
    std::size_t residentBytes{256u << 20};
    std::size_t uploadBytesPerFrame{32u << 20};
    unsigned maxInFlight{4}, maxPublishes{2}, holdFrames{12}, retryFrames{60};
};

struct TextureStreamStats {
    std::size_t residentBytes{}, pendingBytes{}, inFlight{}, uploadedThisFrame{};
    std::uint64_t bytesRead{}, published{}, discarded{}, failures{};
};

// The renderer and pool must outlive this object. The caller owns the
// returned texture handles, including after the streamer is destroyed.
class TextureStreamer final {
    struct Impl;
    std::unique_ptr<Impl> impl_;
  public:
    TextureStreamer(Renderer &, jobs::JobSystem &, TextureStreamBudget = {});
    ~TextureStreamer();
    TextureStreamer(const TextureStreamer &) = delete;
    TextureStreamer &operator=(const TextureStreamer &) = delete;

    // Read a portable mip tail immediately so the image is always usable.
    ResourceHandle add(const std::filesystem::path &path, float fullResolutionDistance);
    // Collect the nearest instance per texture each frame. Missing requests
    // fade to the coarse tail after holdFrames. Call update before graph construction.
    bool request(ResourceHandle texture, float distance) noexcept;
    void update();
    void wait(); // Drain reads only. Publication happens in a subsequent update.
    bool untrack(ResourceHandle texture);
    const TextureStreamStats &stats() const noexcept;
    const std::string &last_error() const noexcept;
};
} // namespace shinkou::render
