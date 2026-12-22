#pragma once

#include "shinkou/assets/AssetSystem.h"
#include "shinkou/platform/VirtualFileSystem.h"

#if defined(_WIN32)
namespace shinkou::assets {

struct AssetPackEntry {
    std::string path;
    std::uint64_t size;
};

// An immutable asset namespace backed by a single block-encoded VFS file.
// Keep the same instance mounted while asset workers access the pack.
class AssetPack final : public IAssetSource {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit AssetPack(std::unique_ptr<Impl> impl);

public:
    ~AssetPack() override;

    static core::Status build(const platform::VirtualFileSystem &files, std::string_view sourceDirectory,
                              std::string_view output,
                              platform::VfsCompression compression = platform::VfsCompression::Fast);
    static core::Result<std::shared_ptr<const AssetPack>> open(const platform::VirtualFileSystem &files,
                                                              std::string_view uri,
                                                              std::size_t decodedCacheBytes = 8u << 20);
    static core::Result<std::shared_ptr<const AssetPack>> open(platform::VfsReadFile file);

    const std::vector<AssetPackEntry> &entries() const noexcept;
    std::uint64_t stored_size() const noexcept;
    bool contains(std::string_view relative) const override;
    core::Result<std::vector<std::uint8_t>> read(std::string_view relative,
                                                std::uint64_t maxBytes) const override;
    core::Result<std::size_t> read_at(std::string_view relative, std::uint64_t offset,
                                      void *output, std::size_t bytes) const;
    core::Status verify() const;
    core::Status extract(const platform::VirtualFileSystem &files, std::string_view directory) const;
};

} // namespace shinkou::assets
#endif
