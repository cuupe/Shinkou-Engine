#include "shinkou/assets/AssetPack.h"
#include "shinkou/core/Path.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <set>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace shinkou::assets {
namespace {
using core::Error;
using core::ErrorCode;
using core::Result;
using core::Status;
using platform::VfsReadFile;
using platform::VirtualFileSystem;

constexpr std::string_view Magic = "SHKPACK1";
constexpr std::size_t HeaderSize = 16;
constexpr std::size_t MaxEntries = 131072;
constexpr std::size_t MaxIndexBytes = 32 * 1024 * 1024;
constexpr std::uint64_t MaxPackSize = std::uint64_t{64} << 30;
constexpr std::size_t MaxPathBytes = 4096;
constexpr std::size_t BufferSize = 256 * 1024;

template<class Number>
void append_integer(std::vector<std::uint8_t> &output, Number value) {
    for (std::size_t index = 0; index < sizeof(Number); ++index)
        output.push_back(static_cast<std::uint8_t>(value >> (index * 8)));
}

template<class Number>
Number read_integer(const std::uint8_t *input) {
    Number value = 0;
    for (std::size_t index = 0; index < sizeof(Number); ++index)
        value |= static_cast<Number>(input[index]) << (index * 8);
    return value;
}

bool valid_path(std::string_view path) {
    return path.size() <= MaxPathBytes && VirtualFileSystem::validate_relative_path(path).ok();
}

std::string child_uri(std::string_view root, std::string_view path) {
    std::string uri(root);
    if (uri.back() != '/') uri += '/';
    uri.append(path);
    return uri;
}

Status require_exact_read(const VfsReadFile &file, std::uint64_t offset, void *output, std::size_t count) {
    const auto read = file.read_at(offset, output, count);
    if (!read) return read.error();
    if (*read != count) return Error{ErrorCode::InvalidData, 0, "truncated asset pack"};
    return {};
}

std::string folded_ascii(std::string_view text) {
    std::string value(text);
    for (auto &character : value) {
        if (character >= 'A' && character <= 'Z') character += 'a' - 'A';
    }
    return value;
}

struct PackIndex {
    std::vector<AssetPackEntry> entries;
    std::vector<std::uint64_t> offsets;

    std::size_t find(std::string_view relative) const {
        const auto position = std::lower_bound(entries.begin(), entries.end(), relative,
            [](const AssetPackEntry &entry, std::string_view path) { return entry.path < path; });
        if (position == entries.end() || position->path != relative) return entries.size();
        return static_cast<std::size_t>(position - entries.begin());
    }
};

struct WindowsPathLess {
    using is_transparent = void;
    bool operator()(std::wstring_view left, std::wstring_view right) const noexcept {
        return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                    static_cast<int>(right.size()), TRUE) == CSTR_LESS_THAN;
    }
};

template<class Entries>
Status validate_namespace(const Entries &entries) {
    std::set<std::wstring, WindowsPathLess> names;
    for (const auto &entry : entries) {
        const auto path = core::path_from_utf8(entry.path).generic_wstring();
        if (!names.insert(path).second)
            return Error{ErrorCode::Conflict, 0, "case-insensitive asset pack path collision"};
    }
    for (const auto &path : names) {
        auto slash = path.find('/');
        while (slash != std::wstring::npos) {
            if (names.find(std::wstring_view(path).substr(0, slash)) != names.end())
                return Error{ErrorCode::Conflict, 0, "asset pack file also names a directory"};
            slash = path.find('/', slash + 1);
        }
    }
    return {};
}

Result<PackIndex> read_index(const VfsReadFile &file) {
    std::array<std::uint8_t, HeaderSize> header{};
    if (auto status = require_exact_read(file, 0, header.data(), header.size()); !status) return status.error();
    if (!std::equal(Magic.begin(), Magic.end(), header.begin()))
        return Error{ErrorCode::InvalidData, 0, "invalid asset pack signature"};
    const auto count = read_integer<std::uint32_t>(header.data() + 8);
    const auto indexSize = read_integer<std::uint32_t>(header.data() + 12);
    if (count > MaxEntries || indexSize > MaxIndexBytes || indexSize > file.size() - HeaderSize || count > indexSize / 13)
        return Error{ErrorCode::InvalidData, 0, "invalid asset pack index size"};
    std::vector<std::uint8_t> input(indexSize);
    if (auto status = require_exact_read(file, HeaderSize, input.data(), input.size()); !status) return status.error();
    PackIndex result;
    result.entries.reserve(count);
    result.offsets.reserve(count);
    std::size_t cursor = 0;
    std::uint64_t payload = HeaderSize + indexSize;
    for (std::uint32_t entry = 0; entry < count; ++entry) {
        if (input.size() - cursor < 12) return Error{ErrorCode::InvalidData, 0, "truncated asset pack index"};
        const auto length = read_integer<std::uint32_t>(input.data() + cursor);
        const auto size = read_integer<std::uint64_t>(input.data() + cursor + 4);
        cursor += 12;
        if (length > MaxPathBytes || length > input.size() - cursor || size > file.size() - payload)
            return Error{ErrorCode::InvalidData, 0, "invalid asset pack entry bounds"};
        std::string path(reinterpret_cast<const char *>(input.data() + cursor), length);
        if (!valid_path(path) || (!result.entries.empty() && result.entries.back().path >= path))
            return Error{ErrorCode::InvalidData, 0, "invalid or duplicate asset pack path"};
        result.entries.push_back({std::move(path), size});
        result.offsets.push_back(payload);
        cursor += length;
        payload += size;
    }
    if (cursor != input.size() || payload != file.size())
        return Error{ErrorCode::InvalidData, 0, "asset pack index and payload do not match"};
    if (auto status = validate_namespace(result.entries); !status) return status.error();
    return result;
}

struct BuildEntry {
    std::string path;
    std::string uri;
    std::uint64_t size;
};

Result<std::vector<BuildEntry>> collect(const VirtualFileSystem &files, std::string_view root) {
    if (root.empty() || root.find("://") == std::string_view::npos)
        return Error{ErrorCode::InvalidArgument, 0, "asset pack source must be a VFS directory URI"};
    std::vector<std::string> pending{std::string{}};
    std::vector<BuildEntry> entries;
    std::size_t discovered = 0;
    while (!pending.empty()) {
        auto prefix = std::move(pending.back());
        pending.pop_back();
        auto list = files.list(prefix.empty() ? std::string(root) : child_uri(root, prefix), MaxEntries);
        if (!list) return list.error();
        for (auto &item : *list) {
            if (++discovered > MaxEntries) return Error{ErrorCode::LimitExceeded, 0, "too many asset pack entries"};
            auto path = prefix.empty() ? std::move(item.name) : prefix + '/' + item.name;
            if (!valid_path(path)) return Error{ErrorCode::InvalidData, 0, "invalid asset pack source path"};
            if (item.directory) {
                pending.push_back(std::move(path));
                continue;
            }
            auto uri = child_uri(root, path);
            auto file = files.open_read(uri);
            if (!file) return file.error();
            entries.push_back({std::move(path), std::move(uri), file->size()});
        }
    }
    std::sort(entries.begin(), entries.end(), [](const auto &left, const auto &right) {
        return left.path < right.path;
    });
    if (auto status = validate_namespace(entries); !status) return status.error();
    return entries;
}
} // namespace

struct AssetPack::Impl {
    VfsReadFile file;
    PackIndex index;
};

AssetPack::AssetPack(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
AssetPack::~AssetPack() = default;

Status AssetPack::build(const VirtualFileSystem &files, std::string_view sourceDirectory,
                        std::string_view output, platform::VfsCompression compression) {
    auto sourcePrefix = folded_ascii(sourceDirectory);
    if (!sourcePrefix.empty() && sourcePrefix.back() != '/') sourcePrefix += '/';
    if (sourcePrefix.empty() || folded_ascii(output).rfind(sourcePrefix, 0) == 0)
        return Error{ErrorCode::InvalidArgument, 0, "asset pack output must be outside its source directory"};
    auto entries = collect(files, sourceDirectory);
    if (!entries) return entries.error();
    std::size_t indexBytes = 0;
    std::uint64_t payloadBytes = 0;
    for (const auto &entry : *entries) {
        indexBytes += entry.path.size() + 12;
        if (indexBytes > MaxIndexBytes || entry.size > MaxPackSize - payloadBytes)
            return Error{ErrorCode::LimitExceeded, 0, "asset pack exceeds size limit"};
        payloadBytes += entry.size;
    }
    if (payloadBytes > MaxPackSize - HeaderSize - indexBytes)
        return Error{ErrorCode::LimitExceeded, 0, "asset pack exceeds size limit"};
    std::vector<std::uint8_t> header(Magic.begin(), Magic.end());
    header.reserve(HeaderSize + indexBytes);
    append_integer(header, static_cast<std::uint32_t>(entries->size()));
    append_integer(header, static_cast<std::uint32_t>(indexBytes));
    for (const auto &entry : *entries) {
        append_integer(header, static_cast<std::uint32_t>(entry.path.size()));
        append_integer(header, entry.size);
        header.insert(header.end(), entry.path.begin(), entry.path.end());
    }
    std::unique_ptr<VfsReadFile> source;
    std::size_t current = 0;
    std::uint64_t within = 0;
    const auto profile = compression == platform::VfsCompression::None ? platform::VfsCompression::Store : compression;
    return files.write_atomic(output, header.size() + payloadBytes,
        [&](std::uint64_t offset, void *outputData, std::size_t count) -> Status {
            auto *out = static_cast<std::uint8_t *>(outputData);
            if (offset < header.size()) {
                const auto available = (std::min)(count, header.size() - static_cast<std::size_t>(offset));
                std::memcpy(out, header.data() + offset, available);
                out += available;
                count -= available;
            }
            while (count) {
                const auto &entry = (*entries)[current];
                if (!source) {
                    auto file = files.open_read(entry.uri);
                    if (!file) return file.error();
                    if (file->size() != entry.size)
                        return Error{ErrorCode::Conflict, 0, "asset source changed while building the pack"};
                    source = std::make_unique<VfsReadFile>(std::move(file).value());
                }
                const auto amount = static_cast<std::size_t>((std::min)(std::uint64_t{count}, entry.size - within));
                if (auto status = require_exact_read(*source, within, out, amount); !status) return status;
                within += amount;
                out += amount;
                count -= amount;
                if (within == entry.size) {
                    source.reset();
                    within = 0;
                    ++current;
                }
            }
            return {};
        }, profile);
}

Result<std::shared_ptr<const AssetPack>> AssetPack::open(const VirtualFileSystem &files, std::string_view uri,
                                                        std::size_t decodedCacheBytes) {
    auto file = files.open_read(uri, {decodedCacheBytes});
    if (!file) return file.error();
    return open(std::move(file).value());
}

Result<std::shared_ptr<const AssetPack>> AssetPack::open(platform::VfsReadFile file) {
    if (!file.block_encoded() || file.size() < HeaderSize || file.size() > MaxPackSize)
        return Error{ErrorCode::InvalidData, 0, "invalid asset pack container"};
    auto index = read_index(file);
    if (!index) return index.error();
    return std::shared_ptr<const AssetPack>(new AssetPack(std::make_unique<Impl>(
        Impl{std::move(file), std::move(index).value()})));
}

const std::vector<AssetPackEntry> &AssetPack::entries() const noexcept { return impl_->index.entries; }
std::uint64_t AssetPack::stored_size() const noexcept { return impl_->file.stored_size(); }

bool AssetPack::contains(std::string_view relative) const {
    return impl_->index.find(relative) != entries().size();
}

Result<std::vector<std::uint8_t>> AssetPack::read(std::string_view relative, std::uint64_t maxBytes) const {
    const auto index = impl_->index.find(relative);
    if (index == entries().size()) return Error{ErrorCode::NotFound, 0, "asset is not in the pack"};
    const auto size = entries()[index].size;
    if (size > maxBytes || size > (std::numeric_limits<std::size_t>::max)())
        return Error{ErrorCode::LimitExceeded, 0, "packed asset exceeds read limit"};
    std::vector<std::uint8_t> content(static_cast<std::size_t>(size));
    if (auto status = require_exact_read(impl_->file, impl_->index.offsets[index], content.data(), content.size()); !status)
        return status.error();
    return content;
}

Result<std::size_t> AssetPack::read_at(std::string_view relative, std::uint64_t offset,
                                      void *output, std::size_t bytes) const {
    const auto index = impl_->index.find(relative);
    if (index == entries().size()) return Error{ErrorCode::NotFound, 0, "asset is not in the pack"};
    const auto size = entries()[index].size;
    if (offset >= size) return std::size_t{0};
    const auto count = static_cast<std::size_t>((std::min)(size - offset, std::uint64_t{bytes}));
    return impl_->file.read_at(impl_->index.offsets[index] + offset, output, count);
}

Status AssetPack::verify() const {
    std::vector<std::uint8_t> buffer(BufferSize);
    for (std::uint64_t offset = 0; offset < impl_->file.size();) {
        const auto count = static_cast<std::size_t>((std::min)(impl_->file.size() - offset, std::uint64_t{buffer.size()}));
        if (auto status = require_exact_read(impl_->file, offset, buffer.data(), count); !status) return status;
        offset += count;
    }
    return {};
}

Status AssetPack::extract(const VirtualFileSystem &files, std::string_view directory) const {
    if (directory.empty()) return Error{ErrorCode::InvalidArgument, 0, "missing asset pack extraction directory"};
    if (auto status = files.create_directories(directory); !status) return status;
    auto existing = files.list(directory, 1);
    if (!existing) return existing.error();
    if (!existing->empty()) return Error{ErrorCode::Conflict, 0, "asset pack extraction requires an empty directory"};
    if (auto status = verify(); !status) return status;
    for (std::size_t index = 0; index < entries().size(); ++index) {
        const auto &entry = entries()[index];
        const auto slash = entry.path.rfind('/');
        if (slash != std::string::npos) {
            if (auto status = files.create_directories(child_uri(directory, std::string_view(entry.path).substr(0, slash)));
                !status) return status;
        }
        const auto fileOffset = impl_->index.offsets[index];
        if (auto status = files.write_atomic(child_uri(directory, entry.path), entry.size,
                [&](std::uint64_t offset, void *data, std::size_t count) {
                    return require_exact_read(impl_->file, fileOffset + offset, data, count);
                }); !status) return status;
    }
    return {};
}
} // namespace shinkou::assets
