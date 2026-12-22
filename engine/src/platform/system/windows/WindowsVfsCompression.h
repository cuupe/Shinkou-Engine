#pragma once

#include "WindowsVfsCrypto.h"

namespace shinkou::platform::detail::vfs {

constexpr std::size_t ChecksumSize = 4;
void store_u32(std::uint8_t *output, std::uint32_t value) noexcept;
std::uint32_t load_u32(const std::uint8_t *input) noexcept;
std::uint32_t checksum(BlockCodec codec, const std::uint8_t *data, std::size_t size) noexcept;

// Reuses the codec state across independent blocks in one writer and wipes
// its work memory before releasing it.
class BlockEncoder {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    BlockEncoder();
    ~BlockEncoder();
    core::Status initialize(VfsCompression compression);
    // A zero result means the original bytes are smaller than the encoded form.
    core::Result<std::size_t> encode(const std::uint8_t *plain, std::size_t size,
                                     std::uint8_t *output);
};

core::Status decode_block(BlockCodec codec, const std::uint8_t *encoded, std::size_t stored,
                           std::uint8_t *output, std::size_t expected);

} // namespace shinkou::platform::detail::vfs
