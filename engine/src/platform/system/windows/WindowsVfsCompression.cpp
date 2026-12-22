#include "WindowsVfsCompression.h"

#include <miniz.h>
#include <lz4.h>
#define XXH_INLINE_ALL
#include <xxhash.h>

static_assert(MZ_VERNUM >= 0xB302, "VFS requires miniz 3.1.2 or newer. Refresh the cached miniz dependency.");

namespace shinkou::platform::detail::vfs {
using core::Error;

void store_u32(std::uint8_t *output, std::uint32_t value) noexcept {
    for (unsigned index = 0; index < 4; ++index)
        output[index] = static_cast<std::uint8_t>(value >> (8 * index));
}

std::uint32_t load_u32(const std::uint8_t *input) noexcept {
    std::uint32_t value = 0;
    for (unsigned index = 0; index < 4; ++index)
        value |= std::uint32_t{input[index]} << (8 * index);
    return value;
}

std::uint32_t checksum(BlockCodec codec, const std::uint8_t *data, std::size_t size) noexcept {
    constexpr std::uint8_t empty = 0;
    if (!size) data = &empty;
    if (codec == BlockCodec::Lz4) return XXH32(data, size, 0);
    return static_cast<std::uint32_t>(mz_crc32(MZ_CRC32_INIT, data, size));
}

struct BlockEncoder::Impl {
    std::unique_ptr<tdefl_compressor> deflate;
    std::unique_ptr<LZ4_stream_t> lz4;
    mz_uint flags{0};
    ~Impl() {
        if (deflate) SecureZeroMemory(deflate.get(), sizeof(*deflate));
        if (lz4) SecureZeroMemory(lz4.get(), sizeof(*lz4));
    }
};

BlockEncoder::BlockEncoder() = default;
BlockEncoder::~BlockEncoder() = default;

core::Status BlockEncoder::initialize(VfsCompression compression) {
    if (compression != VfsCompression::Fast && compression != VfsCompression::Balanced)
        return Error{ErrorCode::InvalidArgument, 0, "invalid VFS compression profile"};
    impl_ = std::make_unique<Impl>();
    if (compression == VfsCompression::Fast) {
        impl_->lz4 = std::make_unique<LZ4_stream_t>();
    } else {
        impl_->deflate = std::make_unique<tdefl_compressor>();
        impl_->flags = tdefl_create_comp_flags_from_zip_params(6, MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY);
    }
    return {};
}

core::Result<std::size_t> BlockEncoder::encode(const std::uint8_t *plain, std::size_t size,
                                              std::uint8_t *output) {
    if (impl_->lz4) {
        const auto bytes = LZ4_compress_fast_extState(impl_->lz4.get(), reinterpret_cast<const char *>(plain),
                                                    reinterpret_cast<char *>(output), static_cast<int>(size),
                                                    static_cast<int>(size) - 1, 1);
        return static_cast<std::size_t>(bytes);
    }
    auto inputSize = size;
    auto outputSize = size;
    if (tdefl_init(impl_->deflate.get(), nullptr, nullptr, impl_->flags) != TDEFL_STATUS_OKAY)
        return Error{ErrorCode::SystemFailure, 0, "initializing VFS block encoder failed"};
    const auto status = tdefl_compress(impl_->deflate.get(), plain, &inputSize, output, &outputSize, TDEFL_FINISH);
    if (status == TDEFL_STATUS_DONE && inputSize == size && outputSize < size) return outputSize;
    if (status == TDEFL_STATUS_OKAY || status == TDEFL_STATUS_DONE) return std::size_t{0};
    return Error{ErrorCode::SystemFailure, 0, "encoding VFS block failed"};
}

core::Status decode_block(BlockCodec codec, const std::uint8_t *encoded, std::size_t stored,
                          std::uint8_t *output, std::size_t expected) {
    if (codec == BlockCodec::Lz4) {
        const auto decoded = LZ4_decompress_safe(reinterpret_cast<const char *>(encoded),
                                                 reinterpret_cast<char *>(output), static_cast<int>(stored),
                                                 static_cast<int>(expected));
        if (decoded != static_cast<int>(expected))
            return Error{ErrorCode::InvalidData, 0, "invalid LZ4 VFS block"};
        return {};
    }
    // Use explicit input/output lengths, including checks for trailing bytes.
    tinfl_decompressor decoder{};
    tinfl_init(&decoder);
    auto inputSize = stored;
    auto outputSize = expected;
    const auto status = tinfl_decompress(&decoder, encoded, &inputSize, output, output, &outputSize,
        TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (status != TINFL_STATUS_DONE || inputSize != stored || outputSize != expected)
        return Error{ErrorCode::InvalidData, 0, "invalid compressed VFS block"};
    return {};
}
} // namespace shinkou::platform::detail::vfs
