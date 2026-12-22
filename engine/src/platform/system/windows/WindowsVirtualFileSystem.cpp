#include "WindowsVfsCompression.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

namespace shinkou::platform {
namespace {
using core::Error;
using detail::win32_error;
using namespace detail::vfs;

constexpr std::wstring_view TemporaryPrefix = L".shinkou-vfs-";
constexpr wchar_t VaultMarker[] = L".shinkou-vfs-key";
constexpr DWORD DirectoryShare = FILE_SHARE_READ | FILE_SHARE_WRITE;

class Handle {
    HANDLE value_{INVALID_HANDLE_VALUE};

  public:
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) noexcept : value_(value) {}
    Handle(Handle &&other) noexcept : value_(std::exchange(other.value_, INVALID_HANDLE_VALUE)) {}
    Handle &operator=(Handle &&other) noexcept {
        std::swap(value_, other.value_);
        return *this;
    }
    ~Handle() { if (*this) CloseHandle(value_); }
    explicit operator bool() const noexcept { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const noexcept { return value_; }
};

struct Mount {
    Handle directory;
    std::wstring root;
    SecretKey vaultKey;
    std::unique_ptr<SecretKey> legacyKey;
    bool encrypted{false};
    bool readOnly{false};
};

struct ResolvedUri {
    std::shared_ptr<const Mount> mount;
    std::vector<std::wstring> components;
};

struct Directory {
    std::wstring path;
    // Deny removal and renames of traversed directories during path-based I/O.
    std::vector<Handle> handles;
};

Result<std::string> mount_name(std::string_view text) {
    if (text.empty() || text.size() > 63)
        return Error{ErrorCode::InvalidArgument, 0, "invalid VFS mount name length"};
    std::string result;
    result.reserve(text.size());
    for (const char character : text) {
        if (character >= 'A' && character <= 'Z') result += static_cast<char>(character + ('a' - 'A'));
        else if ((character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') ||
                 character == '-' || character == '_') result += character;
        else return Error{ErrorCode::InvalidArgument, 0, "invalid VFS mount name"};
    }
    return result;
}

bool equal_name(std::wstring_view left, std::wstring_view right) {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool valid_component(std::wstring_view name) {
    if (name.empty() || name.size() > 255 || name.back() == L'.' || name.back() == L' ' ||
        name.find_first_of(L"<>:\"/\\|?*") != std::wstring_view::npos ||
        std::any_of(name.begin(), name.end(), [](wchar_t character) { return character < 32; }) ||
        equal_name(name.substr(0, TemporaryPrefix.size()), TemporaryPrefix)) return false;
    auto base = name.substr(0, name.find(L'.'));
    while (!base.empty() && base.back() == L' ') base.remove_suffix(1);
    for (const auto reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"}) {
        if (equal_name(base, reserved)) return false;
    }
    return !(base.size() == 4 && (equal_name(base.substr(0, 3), L"COM") ||
                                  equal_name(base.substr(0, 3), L"LPT")) &&
             std::wstring_view(L"0123456789\u00b9\u00b2\u00b3").find(base.back()) != std::wstring_view::npos);
}

Result<std::vector<std::wstring>> path_components(std::string_view relative) {
    if (relative.empty() || relative.size() > 32767)
        return Error{ErrorCode::InvalidArgument, 0, "invalid VFS relative path"};
    std::vector<std::wstring> parts;
    while (!relative.empty()) {
        const auto slash = relative.find('/');
        auto part = detail::wide_from_utf8(relative.substr(0, slash));
        if (!valid_component(part) || (slash != std::string_view::npos && slash + 1 == relative.size()))
            return Error{ErrorCode::InvalidArgument, 0, "invalid VFS path component"};
        parts.push_back(std::move(part));
        if (slash == std::string_view::npos) break;
        relative.remove_prefix(slash + 1);
    }
    return parts;
}

std::wstring join(const std::wstring &path, std::wstring_view name) {
    std::wstring result = path;
    if (result.back() != L'\\') result += L'\\';
    result.append(name);
    return result;
}

Result<Handle> checked_handle(const std::wstring &path, DWORD access, DWORD share,
                              DWORD flags, bool directory, bool allowEither = false) {
    Handle handle(CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING,
                              flags | FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr));
    if (!handle) return win32_error(ErrorCode::IoError, "opening VFS entry");
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    if (!GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &attributes, sizeof(attributes)))
        return win32_error(ErrorCode::IoError, "reading VFS entry attributes");
    if (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return Error{ErrorCode::AccessDenied, 0, "VFS mount entries cannot be reparse points"};
    if (!allowEither && directory != ((attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0))
        return Error{ErrorCode::TypeMismatch, 0, "VFS entry has the wrong file type"};
    return handle;
}

Result<std::wstring> final_path(HANDLE handle) {
    const DWORD length = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
    if (!length) return win32_error(ErrorCode::IoError, "resolving VFS root");
    std::wstring path(length, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(handle, path.data(), length, FILE_NAME_NORMALIZED);
    if (!written || written >= length) return win32_error(ErrorCode::IoError, "resolving VFS root");
    path.resize(written);
    return path;
}

Result<Directory> walk_directories(const ResolvedUri &uri, std::size_t count, bool create = false) {
    Directory directory{uri.mount->root, {}};
    directory.handles.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        directory.path = join(directory.path, uri.components[index]);
        if (create && !CreateDirectoryW(directory.path.c_str(), nullptr)) {
            const auto error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS)
                return win32_error(error, ErrorCode::IoError, "creating VFS directory");
        }
        auto handle = checked_handle(directory.path, FILE_READ_ATTRIBUTES, DirectoryShare, 0, true);
        if (!handle) return handle.error();
        directory.handles.push_back(std::move(handle).value());
    }
    return directory;
}

class OffsetRead {
    Handle event_;

  public:
    Status read(HANDLE handle, std::uint64_t offset, void *buffer, std::size_t bytes) {
        auto *output = static_cast<std::uint8_t *>(buffer);
        if (!event_) {
            event_ = Handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!event_) return win32_error(ErrorCode::IoError, "creating VFS read event");
        }
        while (bytes) {
            OVERLAPPED operation{};
            operation.hEvent = event_.get();
            operation.Offset = static_cast<DWORD>(offset);
            operation.OffsetHigh = static_cast<DWORD>(offset >> 32);
            const DWORD requested = static_cast<DWORD>((std::min)(bytes, std::size_t{16} << 20));
            DWORD received = 0;
            if (!ReadFile(handle, output, requested, &received, &operation)) {
                auto error = GetLastError();
                if (error == ERROR_IO_PENDING && GetOverlappedResult(handle, &operation, &received, TRUE))
                    error = ERROR_SUCCESS;
                else if (error == ERROR_IO_PENDING)
                    error = GetLastError();
                if (error != ERROR_SUCCESS)
                    return win32_error(error, ErrorCode::IoError, "reading VFS file");
            }
            if (!received) return Error{ErrorCode::IoError, 0, "unexpected end of VFS file"};
            output += received;
            offset += received;
            bytes -= received;
        }
        return {};
    }
};

Status write_bytes(HANDLE handle, const void *buffer, DWORD bytes) {
    auto *source = static_cast<const std::uint8_t *>(buffer);
    while (bytes) {
        DWORD written = 0;
        if (!WriteFile(handle, source, bytes, &written, nullptr))
            return win32_error(ErrorCode::IoError, "writing VFS file");
        if (!written) return Error{ErrorCode::IoError, 0, "VFS write made no progress"};
        bytes -= written;
        source += written;
    }
    return {};
}

Status move_entry(HANDLE handle, const std::wstring &destination, bool replace) {
    const auto nameBytes = destination.size() * sizeof(wchar_t);
    if (destination.size() >= 32767)
        return Error{ErrorCode::LimitExceeded, 0, "VFS destination exceeds the Windows path limit"};
    const auto bytes = sizeof(FILE_RENAME_INFO) + nameBytes;
    std::vector<std::max_align_t> storage((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
    auto *info = new (storage.data()) FILE_RENAME_INFO{};
    info->ReplaceIfExists = replace;
    info->FileNameLength = static_cast<DWORD>(nameBytes);
    std::memcpy(reinterpret_cast<std::uint8_t *>(info) + offsetof(FILE_RENAME_INFO, FileName),
                destination.c_str(), nameBytes + sizeof(wchar_t));
#if defined(FILE_RENAME_FLAG_POSIX_SEMANTICS) && NTDDI_VERSION >= 0x0A000002
    if (replace) {
        info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
        if (SetFileInformationByHandle(handle, FileRenameInfoEx, info, static_cast<DWORD>(bytes))) return {};
        const DWORD error = GetLastError();
        if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED && error != ERROR_INVALID_FUNCTION)
            return win32_error(error, ErrorCode::IoError, "replacing VFS entry");
        info->Flags = 0;
        info->ReplaceIfExists = TRUE;
    }
#endif
    if (!SetFileInformationByHandle(handle, FileRenameInfo, info, static_cast<DWORD>(bytes)))
        return win32_error(ErrorCode::IoError, "renaming VFS entry");
    return {};
}

Status delete_entry(HANDLE handle) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)))
        return win32_error(ErrorCode::IoError, "removing VFS entry");
    return {};
}

struct TemporaryFile {
    Handle handle;
    bool committed{false};
    ~TemporaryFile() {
        if (handle && !committed) {
            FILE_DISPOSITION_INFO disposition{TRUE};
            SetFileInformationByHandle(handle.get(), FileDispositionInfo, &disposition, sizeof(disposition));
        }
    }
};

Result<Handle> open_temporary(const Directory &directory) {
    constexpr wchar_t digits[] = L"0123456789abcdef";
    for (int attempt = 0; attempt < 8; ++attempt) {
        std::array<std::uint8_t, 16> random{};
        if (auto status = random_bytes(random.data(), random.size()); !status) return status.error();
        std::wstring name(TemporaryPrefix);
        for (const auto byte : random) {
            name += digits[byte >> 4];
            name += digits[byte & 15];
        }
        Handle handle(CreateFileW(join(directory.path, name).c_str(), GENERIC_WRITE | DELETE,
                                  0, nullptr, CREATE_NEW,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (handle) return handle;
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS)
            return win32_error(error, ErrorCode::IoError, "creating VFS temporary file");
    }
    return Error{ErrorCode::Busy, 0, "could not reserve a unique VFS temporary file"};
}

Status write_encrypted_header(HANDLE handle, HeaderType type, std::uint64_t size,
                              const VfsKey &key, Header &header, Cipher &cipher) {
    header = make_header(type, size);
    if (auto status = random_bytes(header.data() + SaltOffset, SaltSize); !status) return status;
    if (auto status = cipher.initialize(key, header); !status) return status;
    if (auto status = cipher.transform(true, header, 0, nullptr, 0, nullptr,
                                       header.data() + HeaderDataSize); !status) return status;
    return write_bytes(handle, header.data(), header.size());
}

Status write_record(HANDLE handle, const Header &header, Cipher *cipher, std::uint64_t index,
                    BlockCodec codec, std::uint8_t *input, DWORD size, std::vector<std::uint8_t> &encoded) {
    if (cipher) {
        auto *payload = size ? encoded.data() : nullptr;
        if (auto status = cipher->transform(true, header, index, size ? input : nullptr, size, payload,
                                             encoded.data() + size); !status) return status;
        return write_bytes(handle, encoded.data(), size + TagSize);
    }
    std::array<std::uint8_t, ChecksumSize> crc{};
    store_u32(crc.data(), checksum(codec, input, size));
    if (auto status = write_bytes(handle, input, size); !status) return status;
    return write_bytes(handle, crc.data(), crc.size());
}

Status transfer(const Mount &mount, HANDLE handle, std::uint64_t size,
                const VirtualFileSystem::WriteSource &source, VfsCompression compression) {
    const bool compressed = compression != VfsCompression::None;
    const auto codec = compression == VfsCompression::Fast ? BlockCodec::Lz4 : BlockCodec::Deflate;
    Header header{};
    Cipher cipher;
    BlockEncoder compressor;
    const bool deflate = compressed && compression != VfsCompression::Store;
    if (deflate) {
        if (auto status = compressor.initialize(compression); !status) return status;
    }
    if (mount.encrypted) {
        const auto type = !compressed ? HeaderType::File :
            codec == BlockCodec::Lz4 ? HeaderType::Lz4File : HeaderType::DeflateFile;
        if (auto status = write_encrypted_header(handle, type, size, mount.vaultKey.bytes,
                                                  header, cipher); !status) return status;
    } else if (compressed) {
        header = make_header(codec == BlockCodec::Lz4 ? HeaderType::PlainLz4File : HeaderType::PlainDeflateFile, size);
        store_u32(header.data() + HeaderDataSize, checksum(codec, header.data(), HeaderDataSize));
        if (auto status = write_bytes(handle, header.data(), header.size()); !status) return status;
    }
    const auto capacity = static_cast<DWORD>((std::min)(size, std::uint64_t{mount.encrypted || compressed ? BlockSize : 1u << 20}));
    SecureBuffer input(capacity);
    SecureBuffer packed(deflate ? capacity : 0);
    const auto indexSize = compressed ? static_cast<std::size_t>(blocks_for(size)) * sizeof(std::uint32_t) : 0;
    std::vector<std::uint8_t> index(indexSize);
    std::vector<std::uint8_t> ciphertext(mount.encrypted ? (std::max)(std::size_t{capacity}, indexSize) + TagSize : 0);
    for (std::uint64_t offset = 0; offset < size;) {
        const auto bytes = static_cast<DWORD>((std::min)(size - offset, std::uint64_t{capacity}));
        if (auto status = source(offset, input.bytes.data(), bytes); !status) return status;
        const auto block = offset / BlockSize;
        auto *payload = input.bytes.data();
        auto stored = bytes;
        if (deflate) {
            const auto packedSize = compressor.encode(payload, bytes, packed.bytes.data());
            if (!packedSize) return packedSize.error();
            if (*packedSize) {
                payload = packed.bytes.data();
                stored = static_cast<DWORD>(*packedSize);
            }
        }
        if (compressed) store_u32(index.data() + block * sizeof(std::uint32_t), stored);
        if (mount.encrypted || compressed) {
            if (auto status = write_record(handle, header, mount.encrypted ? &cipher : nullptr,
                                           block + 1, codec, payload, stored, ciphertext); !status) return status;
        } else if (auto status = write_bytes(handle, payload, stored); !status) {
            return status;
        }
        offset += bytes;
    }
    if (compressed)
        return write_record(handle, header, mount.encrypted ? &cipher : nullptr, blocks_for(size) + 1,
                            codec, index.data(), static_cast<DWORD>(index.size()), ciphertext);
    return {};
}

Result<HeaderInfo> verified_header(HANDLE handle, std::uint64_t diskSize, HeaderType type,
                                   const VfsKey &currentKey, const VfsKey *legacyKey,
                                   Header &header, Cipher &cipher) {
    if (diskSize < HeaderSize) return Error{ErrorCode::InvalidData, 0, "truncated encrypted VFS header"};
    OffsetRead reader;
    if (auto status = reader.read(handle, 0, header.data(), HeaderSize); !status) return status.error();
    auto format = parse_header(header, type);
    if (!format) return format.error();
    if (format->legacy && !legacyKey)
        return Error{ErrorCode::NotSupported, 0, "legacy encrypted VFS format is disabled for this mount"};
    if (format->codec == BlockCodec::None && diskSize != HeaderSize + format->size + blocks_for(format->size) * TagSize)
        return Error{ErrorCode::InvalidData, 0, "encrypted VFS file length mismatch"};
    if (auto status = cipher.initialize(format->legacy ? *legacyKey : currentKey, header); !status)
        return status.error();
    if (auto status = cipher.transform(false, header, 0, nullptr, 0, nullptr,
                                       header.data() + HeaderDataSize); !status) return status.error();
    return *format;
}

Status initialize_vault(Mount &mount, const VfsKey &master, VfsFormatPolicy policy) {
    const auto markerPath = join(mount.root, VaultMarker);
    auto open_marker = [&] {
        return checked_handle(markerPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              FILE_FLAG_OVERLAPPED, false);
    };
    auto marker = open_marker();
    if (!marker && marker.error().code == ErrorCode::NotFound && !mount.readOnly) {
        // Reserve the marker in an empty directory. A competing initializer
        // may publish it while enumeration or temporary file creation runs.
        WIN32_FIND_DATAW entry{};
        const auto search = FindFirstFileW(join(mount.root, L"*").c_str(), &entry);
        if (search != INVALID_HANDLE_VALUE) {
            bool occupied = false;
            do {
                const std::wstring_view name(entry.cFileName);
                if (name != L"." && name != L".." &&
                    !equal_name(name.substr(0, TemporaryPrefix.size()), TemporaryPrefix)) occupied = true;
            } while (!occupied && FindNextFileW(search, &entry));
            const auto error = GetLastError();
            FindClose(search);
            if (occupied) return Error{ErrorCode::Conflict, 0, "new encrypted VFS root must be empty"};
            if (error != ERROR_NO_MORE_FILES) return win32_error(error, ErrorCode::IoError, "checking VFS root");
        } else {
            const auto error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND) return win32_error(error, ErrorCode::IoError, "checking VFS root");
        }
        auto handle = open_temporary(Directory{mount.root, {}});
        if (!handle) return handle.error();
        {
            TemporaryFile temporary{std::move(handle).value()};
            Header header{};
            Cipher cipher;
            if (auto status = write_encrypted_header(temporary.handle.get(), HeaderType::Vault, 0,
                                                      master, header, cipher); !status) return status;
            if (!FlushFileBuffers(temporary.handle.get())) return win32_error(ErrorCode::IoError, "flushing VFS marker");
            const auto status = move_entry(temporary.handle.get(), markerPath, false);
            if (!status && status.error().code != ErrorCode::AlreadyExists) return status;
            temporary.committed = status.ok();
        }
        marker = open_marker();
    }
    if (!marker) return marker.error();
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(marker->get(), &size)) return win32_error(ErrorCode::IoError, "reading VFS marker size");
    if (size.QuadPart != HeaderSize) return Error{ErrorCode::InvalidData, 0, "invalid VFS vault marker size"};
    Header header{};
    Cipher cipher;
    const auto *legacyKey = policy == VfsFormatPolicy::Compatible ? &master : nullptr;
    auto format = verified_header(marker->get(), HeaderSize, HeaderType::Vault, master, legacyKey,
                                  header, cipher);
    if (!format) return format.error();
    if (format->legacy) {
        mount.legacyKey = std::make_unique<SecretKey>();
        mount.legacyKey->bytes = master;
    }
    return derive_vault_key(master, header, mount.vaultKey.bytes);
}
} // namespace

struct VirtualFileSystem::Impl {
    mutable std::shared_mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<const Mount>> mounts;

    Status add_mount(std::string_view name, const std::filesystem::path &root,
                     const VfsKey *key, bool readOnly, VfsFormatPolicy policy) {
        auto normalized = mount_name(name);
        if (!normalized) return normalized.error();
        if (root.empty()) return Error{ErrorCode::InvalidArgument, 0, "VFS root is empty"};
        auto directory = checked_handle(root.native(), FILE_READ_ATTRIBUTES, DirectoryShare, 0, true);
        if (!directory) return directory.error();
        auto path = final_path(directory->get());
        if (!path) return path.error();
        auto mount = std::make_shared<Mount>();
        mount->directory = std::move(directory).value();
        mount->root = std::move(path).value();
        mount->readOnly = readOnly;
        mount->encrypted = key != nullptr;
        std::unique_lock lock(mutex);
        if (mounts.find(*normalized) != mounts.end())
            return Error{ErrorCode::AlreadyExists, 0, "VFS mount already exists"};
        if (key) {
            if (auto status = initialize_vault(*mount, *key, policy); !status) return status;
        }
        mounts.emplace(std::move(normalized).value(), std::move(mount));
        return {};
    }

    Result<ResolvedUri> resolve(std::string_view uri, bool allowRoot) const {
        const auto separator = uri.find("://");
        if (separator == std::string_view::npos || uri.size() > 32767)
            return Error{ErrorCode::InvalidArgument, 0, "invalid VFS URI"};
        auto name = mount_name(uri.substr(0, separator));
        if (!name) return name.error();
        ResolvedUri result;
        {
            std::shared_lock lock(mutex);
            const auto mount = mounts.find(*name);
            if (mount == mounts.end()) return Error{ErrorCode::NotFound, 0, "VFS mount was not found"};
            result.mount = mount->second;
        }
        const auto relative = uri.substr(separator + 3);
        if (relative.empty() && allowRoot) return result;
        auto parts = path_components(relative);
        if (!parts) return parts.error();
        result.components = std::move(parts).value();
        return result;
    }
};

namespace {
constexpr std::size_t MaxDecodedCacheBytes = 64u << 20;
constexpr std::size_t ReadBatchBlocks = 16;

// Lazy uninitialized scratch for data immediately filled by Win32 or the
// decoder. Clear the used range when it held decrypted data.
class ReadScratch {
    std::unique_ptr<std::uint8_t[]> bytes_;
    std::size_t capacity_{0};
    bool sensitive_;

    void clear() const noexcept {
        if (sensitive_ && bytes_) SecureZeroMemory(bytes_.get(), capacity_);
    }

public:
    explicit ReadScratch(bool sensitive) : sensitive_(sensitive) {}
    ~ReadScratch() { clear(); }

    std::uint8_t *prepare(std::size_t bytes) {
        if (bytes > capacity_) {
            auto replacement = std::unique_ptr<std::uint8_t[]>(new std::uint8_t[bytes]);
            clear();
            bytes_ = std::move(replacement);
            capacity_ = bytes;
        }
        return bytes_.get();
    }
};

class DecodedBlockCache {
    static constexpr std::size_t Ways = 4;
    struct Entry {
        std::unique_ptr<std::uint8_t[]> bytes;
        std::uint64_t block{(std::numeric_limits<std::uint64_t>::max)()};
        std::uint64_t used{0};
    };
    struct Set {
        std::mutex mutex;
        std::array<Entry, Ways> entries;
        std::uint64_t clock{0};
    };
    std::size_t ways_;
    std::size_t setCount_;
    std::unique_ptr<Set[]> sets_;
    bool sensitive_;

public:
    DecodedBlockCache(std::size_t blocks, bool sensitive)
        : ways_((std::min)(blocks, Ways)), setCount_(blocks / ways_),
          sets_(std::make_unique<Set[]>(setCount_)), sensitive_(sensitive) {}

    ~DecodedBlockCache() {
        if (!sensitive_) return;
        for (std::size_t set = 0; set < setCount_; ++set) {
            for (auto &entry : sets_[set].entries) {
                if (entry.bytes) SecureZeroMemory(entry.bytes.get(), BlockSize);
            }
        }
    }

    template<class Load>
    Status copy(std::uint64_t block, std::size_t within, std::uint8_t *output,
                std::size_t take, Load load) {
        auto &set = sets_[block % setCount_];
        std::lock_guard lock(set.mutex);
        auto *victim = &set.entries.front();
        for (std::size_t way = 0; way < ways_; ++way) {
            auto &entry = set.entries[way];
            if (entry.block == block) {
                entry.used = ++set.clock;
                std::memcpy(output, entry.bytes.get() + within, take);
                return {};
            }
            if (entry.used < victim->used) victim = &entry;
        }
        if (!victim->bytes) victim->bytes.reset(new std::uint8_t[BlockSize]);
        victim->block = (std::numeric_limits<std::uint64_t>::max)();
        victim->used = 0;
        if (auto status = load(victim->bytes.get()); !status) {
            if (sensitive_) SecureZeroMemory(victim->bytes.get(), BlockSize);
            return status;
        }
        victim->block = block;
        victim->used = ++set.clock;
        std::memcpy(output, victim->bytes.get() + within, take);
        return {};
    }
};
} // namespace

struct VfsReadFile::Impl {
    Handle handle;
    std::uint64_t size{0};
    std::uint64_t storedSize{0};
    std::unique_ptr<Cipher> cipher;
    Header header{};
    BlockCodec codec{BlockCodec::None};
    std::vector<std::uint64_t> blockOffsets;
    std::unique_ptr<DecodedBlockCache> cache;

    std::size_t trailer_size() const noexcept { return cipher ? TagSize : ChecksumSize; }

    Status authenticate_record(std::uint8_t *input, ULONG stored, std::uint8_t *output,
                               std::uint64_t index) const {
        if (cipher) return cipher->transform(false, header, index, stored ? input : nullptr, stored,
                                              stored ? output : nullptr, input + stored);
        if (checksum(codec, input, stored) != load_u32(input + stored))
            return Error{ErrorCode::InvalidData, 0, "compressed VFS record checksum mismatch"};
        if (output != input && stored) std::memcpy(output, input, stored);
        return {};
    }

    Status load_compression_index() {
        const auto blocks = blocks_for(size);
        const auto indexBytes = static_cast<std::size_t>(blocks) * sizeof(std::uint32_t);
        const auto trailer = trailer_size();
        if (storedSize < HeaderSize + indexBytes + trailer ||
            storedSize > HeaderSize + size + (blocks + 1) * trailer + indexBytes)
            return Error{ErrorCode::InvalidData, 0, "invalid compressed VFS file size"};
        const auto indexOffset = storedSize - indexBytes - trailer;
        std::vector<std::uint8_t> index(indexBytes + trailer);
        OffsetRead reader;
        if (auto status = reader.read(handle.get(), indexOffset, index.data(), index.size()); !status)
            return status;
        if (auto status = authenticate_record(index.data(), static_cast<ULONG>(indexBytes), index.data(), blocks + 1);
            !status) return status;

        blockOffsets.reserve(static_cast<std::size_t>(blocks) + 1);
        std::uint64_t offset = HeaderSize;
        for (std::uint64_t block = 0; block < blocks; ++block) {
            const auto stored = load_u32(index.data() + block * sizeof(std::uint32_t));
            const auto expected = (std::min)(size - block * BlockSize, std::uint64_t{BlockSize});
            if (!stored || stored > expected || stored + trailer > indexOffset - offset)
                return Error{ErrorCode::InvalidData, 0, "invalid compressed VFS block index"};
            blockOffsets.push_back(offset);
            offset += stored + trailer;
        }
        if (offset != indexOffset) return Error{ErrorCode::InvalidData, 0, "compressed VFS index does not match data"};
        blockOffsets.push_back(offset);
        return {};
    }

    std::uint64_t disk_offset(std::uint64_t block) const noexcept {
        if (!blockOffsets.empty()) return blockOffsets[block];
        return HeaderSize + (std::min)(size, block * BlockSize) + block * trailer_size();
    }

    std::size_t logical_block_size(std::uint64_t block) const noexcept {
        return static_cast<std::size_t>((std::min)(size - block * BlockSize, std::uint64_t{BlockSize}));
    }

    Status decode_record(std::uint64_t block, std::uint8_t *record, std::size_t stored,
                         std::uint8_t *output, std::size_t expected) const {
        const bool compressed = stored != expected;
        auto *authenticated = compressed ? record : output;
        if (auto status = authenticate_record(record, static_cast<ULONG>(stored), authenticated, block + 1);
            !status) return status;
        if (compressed) return decode_block(codec, authenticated, stored, output, expected);
        return {};
    }

    Status read_records(OffsetRead &reader, std::uint64_t offset, std::uint8_t *output,
                        std::size_t remaining) const {
        ReadScratch payload(cipher != nullptr);
        ReadScratch partial(cipher != nullptr);
        while (remaining) {
            const auto block = offset / BlockSize;
            const auto within = static_cast<std::size_t>(offset % BlockSize);
            const auto blockSize = logical_block_size(block);
            const auto take = (std::min)(remaining, blockSize - within);
            const auto start = disk_offset(block);
            if (take == blockSize) {
                const auto count = (std::max)(std::size_t{1}, (std::min)(remaining / BlockSize, ReadBatchBlocks));
                const auto end = disk_offset(block + count);
                const auto bytes = static_cast<std::size_t>(end - start);
                auto *data = payload.prepare(bytes);
                if (auto status = reader.read(handle.get(), start, data, bytes); !status) return status;
                auto position = start;
                for (auto index = block; index < block + count; ++index) {
                    const auto next = disk_offset(index + 1);
                    const auto length = logical_block_size(index);
                    const auto stored = static_cast<std::size_t>(next - position - trailer_size());
                    if (auto status = decode_record(index, data + (position - start), stored, output, length);
                        !status) return status;
                    position = next;
                    output += length;
                    offset += length;
                    remaining -= length;
                }
                continue;
            }
            const auto load = [&](std::uint8_t *destination) -> Status {
                const auto bytes = static_cast<std::size_t>(disk_offset(block + 1) - start);
                auto *data = payload.prepare(bytes);
                if (auto status = reader.read(handle.get(), start, data, bytes); !status) return status;
                return decode_record(block, data, bytes - trailer_size(), destination, blockSize);
            };
            if (cache) {
                if (auto status = cache->copy(block, within, output, take, load); !status) return status;
            } else {
                auto *plain = partial.prepare(blockSize);
                if (auto status = load(plain); !status) return status;
                std::memcpy(output, plain + within, take);
            }
            output += take;
            offset += take;
            remaining -= take;
        }
        return {};
    }
};

VfsReadFile::VfsReadFile(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VfsReadFile::~VfsReadFile() = default;
VfsReadFile::VfsReadFile(VfsReadFile &&) noexcept = default;
VfsReadFile &VfsReadFile::operator=(VfsReadFile &&) noexcept = default;

std::uint64_t VfsReadFile::size() const noexcept { return impl_ ? impl_->size : 0; }
std::uint64_t VfsReadFile::stored_size() const noexcept { return impl_ ? impl_->storedSize : 0; }
bool VfsReadFile::block_encoded() const noexcept { return impl_ && !impl_->blockOffsets.empty(); }

Result<std::size_t> VfsReadFile::read_at(std::uint64_t offset, void *output, std::size_t bytes) const {
    if (!impl_) return Error{ErrorCode::InvalidState, 0, "VFS file is closed"};
    if (bytes && !output) return Error{ErrorCode::InvalidArgument, 0, "VFS read buffer is null"};
    if (!bytes || offset >= impl_->size) return std::size_t{0};
    const auto count = static_cast<std::size_t>((std::min)(impl_->size - offset, std::uint64_t{bytes}));
    OffsetRead reader;
    const auto status = impl_->cipher || !impl_->blockOffsets.empty()
        ? impl_->read_records(reader, offset, static_cast<std::uint8_t *>(output), count)
        : reader.read(impl_->handle.get(), offset, output, count);
    if (!status) {
        SecureZeroMemory(output, count);
        return status.error();
    }
    return count;
}

VirtualFileSystem::VirtualFileSystem() : impl_(std::make_unique<Impl>()) {}
VirtualFileSystem::~VirtualFileSystem() = default;

Status VirtualFileSystem::validate_relative_path(std::string_view path) {
    auto parts = path_components(path);
    return parts ? Status{} : Status{parts.error()};
}

Result<VfsKey> VirtualFileSystem::generate_key() {
    VfsKey key{};
    if (auto status = random_bytes(key.data(), key.size()); !status) return status.error();
    Result<VfsKey> result(key);
    SecureZeroMemory(key.data(), key.size());
    return result;
}

Status VirtualFileSystem::mount_directory(std::string_view name, const std::filesystem::path &root,
                                          bool readOnly) {
    return impl_->add_mount(name, root, nullptr, readOnly, VfsFormatPolicy::CurrentOnly);
}

Status VirtualFileSystem::mount_encrypted(std::string_view name, const std::filesystem::path &root,
                                          const VfsKey &key, bool readOnly, VfsFormatPolicy policy) {
    return impl_->add_mount(name, root, &key, readOnly, policy);
}

Status VirtualFileSystem::unmount(std::string_view name) {
    auto normalized = mount_name(name);
    if (!normalized) return normalized.error();
    std::unique_lock lock(impl_->mutex);
    if (!impl_->mounts.erase(*normalized)) return Error{ErrorCode::NotFound, 0, "VFS mount was not found"};
    return {};
}

Result<VfsReadFile> VirtualFileSystem::open_read(std::string_view uri, VfsReadOptions options) const {
    if (options.decodedCacheBytes > MaxDecodedCacheBytes)
        return Error{ErrorCode::LimitExceeded, 0, "VFS decoded cache exceeds 64 MiB"};
    auto resolved = impl_->resolve(uri, false);
    if (!resolved) return resolved.error();
    auto parent = walk_directories(*resolved, resolved->components.size() - 1);
    if (!parent) return parent.error();
    auto handle = checked_handle(join(parent->path, resolved->components.back()), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_DELETE, FILE_FLAG_OVERLAPPED, false);
    if (!handle) return handle.error();
    LARGE_INTEGER physicalSize{};
    if (!GetFileSizeEx(handle->get(), &physicalSize)) return win32_error(ErrorCode::IoError, "reading VFS file size");
    auto file = std::make_unique<VfsReadFile::Impl>();
    file->handle = std::move(handle).value();
    file->size = static_cast<std::uint64_t>(physicalSize.QuadPart);
    file->storedSize = file->size;
    if (options.verifyStored) {
        VfsReadFile stored(std::move(file));
        if (auto status = options.verifyStored(stored); !status) return status.error();
        file = std::move(stored.impl_);
    }
    if (resolved->mount->encrypted) {
        file->cipher = std::make_unique<Cipher>();
        const auto &mount = *resolved->mount;
        const auto *legacyKey = mount.legacyKey ? &mount.legacyKey->bytes : nullptr;
        auto format = verified_header(file->handle.get(), file->size, HeaderType::File,
                                      mount.vaultKey.bytes, legacyKey, file->header, *file->cipher);
        if (!format) return format.error();
        file->size = format->size;
        file->codec = format->codec;
        if (file->codec != BlockCodec::None) {
            if (auto status = file->load_compression_index(); !status) return status.error();
        }
    } else if (file->size >= 8) {
        OffsetRead reader;
        if (auto status = reader.read(file->handle.get(), 0, file->header.data(), 8); !status) return status.error();
        const auto type = plain_compression_type(file->header);
        if (type != HeaderType::File) {
            if (file->size < HeaderSize)
                return Error{ErrorCode::InvalidData, 0, "truncated compressed VFS header"};
            if (auto status = reader.read(file->handle.get(), 8, file->header.data() + 8, HeaderSize - 8); !status)
                return status.error();
            auto format = parse_header(file->header, type);
            if (!format) return format.error();
            file->codec = format->codec;
            if (checksum(file->codec, file->header.data(), HeaderDataSize) != load_u32(file->header.data() + HeaderDataSize))
                return Error{ErrorCode::InvalidData, 0, "compressed VFS header checksum mismatch"};
            file->size = format->size;
            if (auto status = file->load_compression_index(); !status) return status.error();
        }
    }
    if (file->codec != BlockCodec::None || file->cipher) {
        const auto blocks = (std::min)(std::uint64_t{options.decodedCacheBytes / BlockSize}, blocks_for(file->size));
        if (blocks) file->cache = std::make_unique<DecodedBlockCache>(static_cast<std::size_t>(blocks), file->cipher != nullptr);
    }
    return VfsReadFile(std::move(file));
}

Status VirtualFileSystem::write_atomic(std::string_view uri, const void *data, std::size_t bytes,
                                       VfsCompression compression) const {
    if (bytes && !data) return Error{ErrorCode::InvalidArgument, 0, "VFS write buffer is null"};
    return write_atomic(uri, bytes, [data](std::uint64_t offset, void *buffer, std::size_t size) {
        std::memcpy(buffer, static_cast<const std::uint8_t *>(data) + offset, size);
        return Status{};
    }, compression);
}

Status VirtualFileSystem::write_atomic(std::string_view uri, std::uint64_t bytes,
                                       const WriteSource &source, VfsCompression compression) const {
    auto resolved = impl_->resolve(uri, false);
    if (!resolved) return resolved.error();
    if (resolved->mount->readOnly) return Error{ErrorCode::AccessDenied, 0, "VFS mount is read-only"};
    if (((resolved->mount->encrypted || compression != VfsCompression::None) && bytes > MaxEncryptedSize) ||
        bytes > static_cast<std::uint64_t>((std::numeric_limits<LONGLONG>::max)()))
        return Error{ErrorCode::LimitExceeded, 0, "VFS file exceeds the size limit"};
    if (bytes && !source) return Error{ErrorCode::InvalidArgument, 0, "VFS write source is empty"};
    auto parent = walk_directories(*resolved, resolved->components.size() - 1);
    if (!parent) return parent.error();
    const auto destination = join(parent->path, resolved->components.back());
    const DWORD attrs = GetFileAttributesW(destination.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return Error{ErrorCode::AccessDenied, 0, "VFS write destination must be a regular file"};
    auto handle = open_temporary(*parent);
    if (!handle) return handle.error();
    TemporaryFile temporary{std::move(handle).value()};
    if (auto status = transfer(*resolved->mount, temporary.handle.get(), bytes, source, compression); !status)
        return status;
    if (!FlushFileBuffers(temporary.handle.get())) return win32_error(ErrorCode::IoError, "flushing VFS file");
    if (auto status = move_entry(temporary.handle.get(), destination, true); !status) return status;
    temporary.committed = true;
    return {};
}

Status VirtualFileSystem::create_directories(std::string_view uri) const {
    auto resolved = impl_->resolve(uri, true);
    if (!resolved) return resolved.error();
    if (resolved->mount->readOnly) return Error{ErrorCode::AccessDenied, 0, "VFS mount is read-only"};
    auto directory = walk_directories(*resolved, resolved->components.size(), true);
    return directory ? Status{} : Status{directory.error()};
}

Result<std::vector<VfsEntry>> VirtualFileSystem::list(std::string_view uri, std::size_t maxEntries) const {
    auto resolved = impl_->resolve(uri, true);
    if (!resolved) return resolved.error();
    auto directory = walk_directories(*resolved, resolved->components.size());
    if (!directory) return directory.error();
    WIN32_FIND_DATAW data{};
    struct Search {
        HANDLE handle;
        ~Search() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
    } search{FindFirstFileExW(join(directory->path, L"*").c_str(), FindExInfoBasic, &data,
                             FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH)};
    if (search.handle == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) return std::vector<VfsEntry>{};
        return win32_error(error, ErrorCode::IoError, "listing VFS directory");
    }
    std::vector<VfsEntry> entries;
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !valid_component(data.cFileName)) continue;
        auto name = detail::utf8_from_wide(data.cFileName, std::char_traits<wchar_t>::length(data.cFileName));
        if (name.empty()) return Error{ErrorCode::InvalidData, 0, "VFS entry name cannot be represented in UTF-8"};
        if (entries.size() == maxEntries)
            return Error{ErrorCode::LimitExceeded, 0, "VFS directory exceeds the listing limit"};
        entries.push_back({std::move(name), (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
    } while (FindNextFileW(search.handle, &data));
    const auto error = GetLastError();
    if (error != ERROR_NO_MORE_FILES) return win32_error(error, ErrorCode::IoError, "listing VFS directory");
    std::sort(entries.begin(), entries.end(), [](const VfsEntry &left, const VfsEntry &right) {
        return left.name < right.name;
    });
    return entries;
}

Status VirtualFileSystem::remove(std::string_view uri) const {
    auto resolved = impl_->resolve(uri, false);
    if (!resolved) return resolved.error();
    if (resolved->mount->readOnly) return Error{ErrorCode::AccessDenied, 0, "VFS mount is read-only"};
    auto parent = walk_directories(*resolved, resolved->components.size() - 1);
    if (!parent) return parent.error();
    auto handle = checked_handle(join(parent->path, resolved->components.back()), DELETE | FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, false, true);
    return handle ? delete_entry(handle->get()) : Status{handle.error()};
}

Status VirtualFileSystem::rename(std::string_view from, std::string_view to) const {
    auto source = impl_->resolve(from, false);
    if (!source) return source.error();
    auto target = impl_->resolve(to, false);
    if (!target) return target.error();
    if (source->mount != target->mount) return Error{ErrorCode::NotSupported, 0, "VFS rename requires the same mount"};
    if (source->mount->readOnly) return Error{ErrorCode::AccessDenied, 0, "VFS mount is read-only"};
    auto sourceParent = walk_directories(*source, source->components.size() - 1);
    if (!sourceParent) return sourceParent.error();
    auto targetParent = walk_directories(*target, target->components.size() - 1);
    if (!targetParent) return targetParent.error();
    auto handle = checked_handle(join(sourceParent->path, source->components.back()), DELETE | FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, false, true);
    if (!handle) return handle.error();
    return move_entry(handle->get(), join(targetParent->path, target->components.back()), false);
}
} // namespace shinkou::platform
