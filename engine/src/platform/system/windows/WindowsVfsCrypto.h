#pragma once

#include "WindowsCommon.h"
#include "shinkou/platform/VirtualFileSystem.h"

#include <bcrypt.h>
#include <mutex>

namespace shinkou::platform::detail::vfs {

constexpr std::size_t TagSize = 16;
constexpr std::size_t BlockSize = 64 * 1024;
constexpr std::uint64_t MaxEncryptedSize = std::uint64_t{64} << 30;
constexpr std::size_t HeaderDataSize = 48;
constexpr std::size_t HeaderSize = HeaderDataSize + TagSize;
constexpr std::size_t SaltOffset = 16;
constexpr std::size_t SaltSize = 32;
using Header = std::array<std::uint8_t, HeaderSize>;

enum class HeaderType { File, Vault, DeflateFile, PlainDeflateFile, Lz4File, PlainLz4File };
enum class BlockCodec { None, Deflate, Lz4 };
struct HeaderInfo {
    std::uint64_t size;
    bool legacy;
    BlockCodec codec;
};

core::Status random_bytes(void *buffer, ULONG length);
Header make_header(HeaderType type, std::uint64_t size);
core::Result<HeaderInfo> parse_header(const Header &header, HeaderType type);
HeaderType plain_compression_type(const Header &header) noexcept;
core::Status derive_vault_key(const VfsKey &master, const Header &header, VfsKey &output);
std::uint64_t blocks_for(std::uint64_t size) noexcept;

struct SecretKey {
    VfsKey bytes{};
    ~SecretKey() { SecureZeroMemory(bytes.data(), bytes.size()); }
};

struct CngProviders;
class Cipher final {
    std::shared_ptr<const CngProviders> providers_;
    BCRYPT_KEY_HANDLE key_{nullptr};
    mutable std::mutex mutex_;

  public:
    ~Cipher();
    core::Status initialize(const VfsKey &master, const Header &header);
    core::Status transform(bool encrypt, const Header &header, std::uint64_t record,
                           std::uint8_t *input, ULONG length, std::uint8_t *output,
                           std::uint8_t *tag) const;
};

struct SecureBuffer {
    std::vector<std::uint8_t> bytes;
    explicit SecureBuffer(std::size_t capacity) : bytes(capacity) {}
    ~SecureBuffer() {
        if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size());
    }
};

} // namespace shinkou::platform::detail::vfs
