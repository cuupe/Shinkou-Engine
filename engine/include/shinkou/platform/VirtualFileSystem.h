#pragma once

#include "shinkou/core/Result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
namespace shinkou::platform {

using VfsKey = std::array<std::uint8_t, 32>;
enum class VfsFormatPolicy { Compatible, CurrentOnly };
enum class VfsCompression { None, Fast, Balanced, Store };
struct VfsEntry {
    std::string name;
    bool directory{false};
};

class VfsReadFile final {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit VfsReadFile(std::unique_ptr<Impl> impl);
    friend class VirtualFileSystem;

  public:
    ~VfsReadFile();
    VfsReadFile(VfsReadFile &&) noexcept;
    VfsReadFile &operator=(VfsReadFile &&) noexcept;

    std::uint64_t size() const noexcept;
    std::uint64_t stored_size() const noexcept;
    bool block_encoded() const noexcept;
    // Concurrent offset reads are supported. At EOF this returns zero. On an
    // I/O or authentication failure the requested output region is cleared.
    core::Result<std::size_t> read_at(std::uint64_t offset, void *output,
                                      std::size_t bytes) const;
};

struct VfsReadOptions {
    // Maximum decoded block bytes retained by this handle. Zero disables it.
    std::size_t decodedCacheBytes{0};
    // Verify the stored bytes of this exact file snapshot before decoding.
    std::function<core::Status(const VfsReadFile &)> verifyStored{};
};

// An in-process URI namespace using Windows directory mounts and optional
// per-file encryption. An open reader owns its file and survives unmount.
class VirtualFileSystem final {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    // Called in offset order with the exact number of bytes to fill. A failed
    // source aborts the replacement. The buffer is only valid during the call.
    using WriteSource = std::function<core::Status(std::uint64_t, void *, std::size_t)>;

    VirtualFileSystem();
    ~VirtualFileSystem();

    static core::Result<VfsKey> generate_key();
    static core::Status validate_relative_path(std::string_view path);
    // DPAPI binds the opaque blob to the current Windows user profile.
    static core::Result<std::vector<std::uint8_t>> protect_key_for_current_user(const VfsKey &key);
    static core::Result<VfsKey> unprotect_key_for_current_user(const std::vector<std::uint8_t> &blob);
    core::Status mount_directory(std::string_view name, const std::filesystem::path &root,
                                 bool readOnly = false);
    core::Status mount_encrypted(std::string_view name, const std::filesystem::path &root,
                                 const VfsKey &key, bool readOnly = false,
                                 VfsFormatPolicy policy = VfsFormatPolicy::Compatible);
    core::Status unmount(std::string_view name);

    core::Result<VfsReadFile> open_read(std::string_view uri, VfsReadOptions options = {}) const;
    core::Status write_atomic(std::string_view uri, const void *data, std::size_t bytes,
                              VfsCompression compression = VfsCompression::None) const;
    core::Status write_atomic(std::string_view uri, std::uint64_t bytes,
                              const WriteSource &source,
                              VfsCompression compression = VfsCompression::None) const;
    core::Status create_directories(std::string_view uri) const;
    core::Result<std::vector<VfsEntry>> list(std::string_view uri,
                                           std::size_t maxEntries = 16384) const;
    // Remove a file or empty directory. Rename stays within one mount and
    // fails if the destination already exists.
    core::Status remove(std::string_view uri) const;
    core::Status rename(std::string_view from, std::string_view to) const;
};

} // namespace shinkou::platform
#endif
