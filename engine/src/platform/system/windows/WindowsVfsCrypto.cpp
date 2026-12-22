#include "WindowsVfsCrypto.h"

#include <algorithm>
#include <dpapi.h>

namespace shinkou::platform::detail::vfs {
namespace {
using core::Error;
using core::ErrorCode;
constexpr std::array<std::uint8_t, 8> LegacyMagic{'S', 'H', 'K', 'V', 'F', 'S', '0', '1'};
constexpr std::array<std::uint8_t, 8> FileMagic{'S', 'H', 'K', 'V', 'F', 'S', '0', '2'};
constexpr std::array<std::uint8_t, 8> VaultMagic{'S', 'H', 'K', 'V', 'L', 'T', '0', '2'};
constexpr std::array<std::uint8_t, 8> CompressedMagic{'S', 'H', 'K', 'V', 'C', 'Z', '0', '3'};
constexpr std::array<std::uint8_t, 8> PlainCompressedMagic{'S', 'H', 'K', 'P', 'C', 'Z', '0', '3'};
constexpr std::array<std::uint8_t, 8> Lz4Magic{'S', 'H', 'K', 'V', 'C', 'Z', '0', '4'};
constexpr std::array<std::uint8_t, 8> PlainLz4Magic{'S', 'H', 'K', 'P', 'C', 'Z', '0', '4'};
constexpr auto AuthTagMismatch = static_cast<NTSTATUS>(0xc000a002u);

void encode_u64(std::uint8_t *output, std::uint64_t value) noexcept {
    for (unsigned index = 0; index < 8; ++index)
        output[index] = static_cast<std::uint8_t>(value >> (index * 8));
}

Error cng_error(NTSTATUS status, const char *message) {
    return {status == AuthTagMismatch ? ErrorCode::InvalidData : ErrorCode::SystemFailure,
            static_cast<std::int32_t>(status), message};
}

struct HashHandle {
    BCRYPT_HASH_HANDLE value{nullptr};
    ~HashHandle() { if (value) BCryptDestroyHash(value); }
};
} // namespace

struct CngProviders {
    BCRYPT_ALG_HANDLE aes{nullptr};
    BCRYPT_ALG_HANDLE hmac{nullptr};
    NTSTATUS status;

    CngProviders() {
        status = BCryptOpenAlgorithmProvider(&aes, BCRYPT_AES_ALGORITHM, nullptr, 0);
        if (status < 0) return;
        constexpr wchar_t mode[] = BCRYPT_CHAIN_MODE_GCM;
        status = BCryptSetProperty(aes, BCRYPT_CHAINING_MODE,
                                   reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(mode)),
                                   sizeof(mode), 0);
        if (status < 0) return;
        status = BCryptOpenAlgorithmProvider(&hmac, BCRYPT_SHA256_ALGORITHM, nullptr,
                                             BCRYPT_ALG_HANDLE_HMAC_FLAG);
    }

    ~CngProviders() {
        if (hmac) BCryptCloseAlgorithmProvider(hmac, 0);
        if (aes) BCryptCloseAlgorithmProvider(aes, 0);
    }
};

namespace {
std::shared_ptr<const CngProviders> cng_providers() {
    static const auto providers = std::make_shared<const CngProviders>();
    return providers;
}

core::Status hmac_sha256(const CngProviders &providers, const VfsKey &key, std::uint8_t *input,
                         ULONG size, VfsKey &output) {
    if (providers.status < 0) return cng_error(providers.status, "CNG provider initialization failed");
    HashHandle hash;
    auto status = BCryptCreateHash(providers.hmac, &hash.value, nullptr, 0,
                                   const_cast<PUCHAR>(key.data()), key.size(), 0);
    if (status >= 0) status = BCryptHashData(hash.value, input, size, 0);
    if (status >= 0) status = BCryptFinishHash(hash.value, output.data(), output.size(), 0);
    if (status < 0) return cng_error(status, "VFS HMAC-SHA-256 failed");
    return {};
}

template<std::size_t LabelSize>
core::Status derive_counter_key(const CngProviders &providers, const VfsKey &key,
                                const char (&label)[LabelSize], const Header &header, VfsKey &output) {
    // SP 800-108 counter mode, one HMAC-SHA-256 block. Both integer fields are
    // 32-bit big endian. The label array includes the zero byte before context.
    std::array<std::uint8_t, 4 + LabelSize + SaltSize + 4> input{};
    input[3] = 1;
    std::copy_n(label, LabelSize, input.begin() + 4);
    std::copy_n(header.begin() + SaltOffset, SaltSize, input.begin() + 4 + LabelSize);
    input[input.size() - 2] = 1; // 256 output bits
    return hmac_sha256(providers, key, input.data(), input.size(), output);
}
} // namespace

core::Status random_bytes(void *buffer, ULONG length) {
    const auto status = BCryptGenRandom(nullptr, static_cast<PUCHAR>(buffer), length,
                                        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) return cng_error(status, "CNG random number generation failed");
    return {};
}

Header make_header(HeaderType type, std::uint64_t size) {
    Header header{};
    const auto *magic = &FileMagic;
    switch (type) {
    case HeaderType::File: break;
    case HeaderType::Vault: magic = &VaultMagic; break;
    case HeaderType::DeflateFile: magic = &CompressedMagic; break;
    case HeaderType::PlainDeflateFile: magic = &PlainCompressedMagic; break;
    case HeaderType::Lz4File: magic = &Lz4Magic; break;
    case HeaderType::PlainLz4File: magic = &PlainLz4Magic; break;
    }
    std::copy(magic->begin(), magic->end(), header.begin());
    encode_u64(header.data() + magic->size(), size);
    return header;
}

HeaderType plain_compression_type(const Header &header) noexcept {
    if (std::equal(PlainLz4Magic.begin(), PlainLz4Magic.end(), header.begin())) return HeaderType::PlainLz4File;
    if (std::equal(PlainCompressedMagic.begin(), PlainCompressedMagic.end(), header.begin())) return HeaderType::PlainDeflateFile;
    return HeaderType::File;
}

core::Result<HeaderInfo> parse_header(const Header &header, HeaderType type) {
    const auto &magic = type == HeaderType::Vault ? VaultMagic : FileMagic;
    const bool plain = type == HeaderType::PlainDeflateFile || type == HeaderType::PlainLz4File;
    const bool legacy = !plain && std::equal(LegacyMagic.begin(), LegacyMagic.end(), header.begin());
    auto codec = BlockCodec::None;
    if (plain && plain_compression_type(header) == type) {
        codec = type == HeaderType::PlainLz4File ? BlockCodec::Lz4 : BlockCodec::Deflate;
    } else if (type == HeaderType::File) {
        if (std::equal(Lz4Magic.begin(), Lz4Magic.end(), header.begin())) codec = BlockCodec::Lz4;
        else if (std::equal(CompressedMagic.begin(), CompressedMagic.end(), header.begin())) codec = BlockCodec::Deflate;
    }
    if (codec == BlockCodec::None && (plain || (!legacy && !std::equal(magic.begin(), magic.end(), header.begin()))))
        return Error{ErrorCode::InvalidData, 0, "unexpected encrypted VFS header type"};
    std::uint64_t length = 0;
    for (unsigned index = 0; index < 8; ++index)
        length |= std::uint64_t{header[magic.size() + index]} << (index * 8);
    if (length > MaxEncryptedSize || (type == HeaderType::Vault && length != 0))
        return Error{ErrorCode::InvalidData, 0, "invalid encrypted VFS file length"};
    return HeaderInfo{length, legacy, codec};
}

core::Status derive_vault_key(const VfsKey &master, const Header &header, VfsKey &output) {
    return derive_counter_key(*cng_providers(), master, "shinkou-vfs-v2/vault-key", header, output);
}

std::uint64_t blocks_for(std::uint64_t size) noexcept {
    return (size + BlockSize - 1) / BlockSize;
}

Cipher::~Cipher() {
    if (key_) BCryptDestroyKey(key_);
}

core::Status Cipher::initialize(const VfsKey &master, const Header &header) {
    providers_ = cng_providers();
    SecretKey subkey;
    core::Status derived;
    if (std::equal(LegacyMagic.begin(), LegacyMagic.end(), header.begin())) {
        std::array<std::uint8_t, LegacyMagic.size() + SaltSize> input{};
        std::copy(LegacyMagic.begin(), LegacyMagic.end(), input.begin());
        std::copy_n(header.begin() + SaltOffset, SaltSize, input.begin() + LegacyMagic.size());
        derived = hmac_sha256(*providers_, master, input.data(), input.size(), subkey.bytes);
    } else if (std::equal(VaultMagic.begin(), VaultMagic.end(), header.begin())) {
        derived = derive_counter_key(*providers_, master, "shinkou-vfs-v2/marker-key", header, subkey.bytes);
    } else if (std::equal(CompressedMagic.begin(), CompressedMagic.end(), header.begin())) {
        derived = derive_counter_key(*providers_, master, "shinkou-vfs-v3/compressed-file-key", header, subkey.bytes);
    } else if (std::equal(Lz4Magic.begin(), Lz4Magic.end(), header.begin())) {
        derived = derive_counter_key(*providers_, master, "shinkou-vfs-v4/lz4-file-key", header, subkey.bytes);
    } else {
        derived = derive_counter_key(*providers_, master, "shinkou-vfs-v2/file-key", header, subkey.bytes);
    }
    if (!derived) return derived;
    const auto status = BCryptGenerateSymmetricKey(providers_->aes, &key_, nullptr, 0,
                                                   subkey.bytes.data(), subkey.bytes.size(), 0);
    if (status < 0) return cng_error(status, "creating VFS AES key failed");
    return {};
}

core::Status Cipher::transform(bool encrypt, const Header &header, std::uint64_t record,
                              std::uint8_t *input, ULONG length, std::uint8_t *output,
                              std::uint8_t *tag) const {
    std::array<std::uint8_t, 12> nonce{};
    encode_u64(nonce.data() + 4, record);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth;
    BCRYPT_INIT_AUTH_MODE_INFO(auth);
    auth.pbNonce = nonce.data();
    auth.cbNonce = nonce.size();
    auth.pbAuthData = const_cast<PUCHAR>(header.data());
    auth.cbAuthData = HeaderDataSize;
    auth.pbTag = tag;
    auth.cbTag = TagSize;
    ULONG produced = 0;
    std::lock_guard lock(mutex_);
    const auto crypt = encrypt ? BCryptEncrypt : BCryptDecrypt;
    const auto status = crypt(key_, input, length, &auth, nullptr, 0, output, length,
                              &produced, 0);
    if (status < 0)
        return cng_error(status, encrypt ? "VFS record encryption failed" : "VFS record authentication failed");
    if (produced != length) return Error{ErrorCode::InvalidData, 0, "unexpected VFS record length"};
    return {};
}
} // namespace shinkou::platform::detail::vfs

namespace shinkou::platform {
namespace {
constexpr DWORD MaxProtectedKeySize = 64 * 1024;

struct DpapiOutput {
    DATA_BLOB blob{};
    ~DpapiOutput() {
        if (blob.pbData) {
            SecureZeroMemory(blob.pbData, blob.cbData);
            LocalFree(blob.pbData);
        }
    }
};

DATA_BLOB vfs_key_purpose() {
    // A fixed purpose label, not an additional secret or password.
    static const char purpose[] = "shinkou-vfs/master-key/v1";
    return {sizeof(purpose) - 1, reinterpret_cast<BYTE *>(const_cast<char *>(purpose))};
}
} // namespace

core::Result<std::vector<std::uint8_t>> VirtualFileSystem::protect_key_for_current_user(const VfsKey &key) {
    DATA_BLOB input{static_cast<DWORD>(key.size()), const_cast<BYTE *>(key.data())};
    auto purpose = vfs_key_purpose();
    DpapiOutput output;
    if (!CryptProtectData(&input, L"Shinkou VFS master key", &purpose, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &output.blob))
        return detail::win32_error(ErrorCode::SystemFailure, "protecting VFS key with user DPAPI");
    if (!output.blob.cbData || output.blob.cbData > MaxProtectedKeySize)
        return SystemError{ErrorCode::InvalidData, 0, "invalid DPAPI protected VFS key size"};
    return std::vector<std::uint8_t>(output.blob.pbData, output.blob.pbData + output.blob.cbData);
}

core::Result<VfsKey> VirtualFileSystem::unprotect_key_for_current_user(const std::vector<std::uint8_t> &blob) {
    if (blob.empty() || blob.size() > MaxProtectedKeySize)
        return SystemError{ErrorCode::InvalidArgument, 0, "invalid DPAPI protected VFS key size"};
    DATA_BLOB input{static_cast<DWORD>(blob.size()), const_cast<BYTE *>(blob.data())};
    auto purpose = vfs_key_purpose();
    DpapiOutput output;
    if (!CryptUnprotectData(&input, nullptr, &purpose, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &output.blob))
        return detail::win32_error(ErrorCode::InvalidData, "unprotecting VFS key with user DPAPI");
    if (output.blob.cbData != VfsKey{}.size())
        return SystemError{ErrorCode::InvalidData, 0, "invalid DPAPI VFS key length"};
    core::Result<VfsKey> result(VfsKey{});
    std::copy_n(output.blob.pbData, result->size(), result->data());
    return result;
}
} // namespace shinkou::platform
