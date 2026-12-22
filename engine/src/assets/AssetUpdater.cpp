#include "shinkou/assets/AssetUpdater.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>

namespace shinkou::assets {
namespace {
using core::Error;
using core::ErrorCode;
using core::Result;
using core::Status;
using Bytes = std::vector<std::uint8_t>;
using Digest = std::array<std::uint8_t, 32>;
constexpr std::size_t SignatureSize = 64;
constexpr std::size_t MaxManifestBytes = 1024;
constexpr std::size_t NetworkReadBytes = 64u << 10;
constexpr std::string_view InstalledManifest = "updates://installed.shupdate";
constexpr const char *Slots[] = {"updates://content-a.shpak", "updates://content-b.shpak"};

Error error(ErrorCode code, const char *message) { return {code, 0, message}; }
Error win_error(const char *message) {
    const auto code = GetLastError();
    return {code == ERROR_WINHTTP_TIMEOUT ? ErrorCode::Timeout : ErrorCode::IoError,
            static_cast<std::int32_t>(code), message};
}

struct Algorithm {
    BCRYPT_ALG_HANDLE handle{};
    ~Algorithm() { if (handle) BCryptCloseAlgorithmProvider(handle, 0); }
};

struct Sha256 {
    Algorithm algorithm;
    BCRYPT_HASH_HANDLE hash{};
    ~Sha256() { if (hash) BCryptDestroyHash(hash); }

    Status initialize() {
        if (BCryptOpenAlgorithmProvider(&algorithm.handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
            BCryptCreateHash(algorithm.handle, &hash, nullptr, 0, nullptr, 0, 0) < 0)
            return error(ErrorCode::SystemFailure, "could not initialize SHA-256");
        return {};
    }
    Status update(const void *data, std::size_t size) const {
        if (BCryptHashData(hash, const_cast<PUCHAR>(static_cast<const UCHAR *>(data)),
                           static_cast<ULONG>(size), 0) < 0)
            return error(ErrorCode::SystemFailure, "could not hash asset update bytes");
        return {};
    }
    Result<Digest> finish() const {
        Digest value{};
        if (BCryptFinishHash(hash, value.data(), static_cast<ULONG>(value.size()), 0) < 0)
            return error(ErrorCode::SystemFailure, "could not finish SHA-256");
        return value;
    }
};

template<std::size_t N>
bool parse_hex(std::string_view input, std::array<std::uint8_t, N> &output) {
    if (input.size() != N * 2) return false;
    for (std::size_t i = 0; i < output.size(); ++i) {
        unsigned number{};
        const auto *start = input.data() + i * 2;
        auto parsed = std::from_chars(start, start + 2, number, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != start + 2) return false;
        output[i] = static_cast<std::uint8_t>(number);
    }
    return true;
}

std::string hex_digest(const Digest &digest) {
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    return hex;
}

struct ManifestKey {
    Algorithm algorithm;
    BCRYPT_KEY_HANDLE key{};
    ~ManifestKey() { if (key) BCryptDestroyKey(key); }

    Status initialize(std::string_view publicKey) {
        if (key) return {};
        struct {
            BCRYPT_ECCKEY_BLOB header{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32};
            std::array<std::uint8_t, 64> point{};
        } blob;
        if (!parse_hex(publicKey, blob.point))
            return error(ErrorCode::InvalidArgument, "invalid asset update public key encoding");
        Algorithm provider;
        BCRYPT_KEY_HANDLE imported{};
        if (BCryptOpenAlgorithmProvider(&provider.handle, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) < 0 ||
            BCryptImportKeyPair(provider.handle, nullptr, BCRYPT_ECCPUBLIC_BLOB, &imported,
                                reinterpret_cast<PUCHAR>(&blob), sizeof(blob), 0) < 0)
            return error(ErrorCode::InvalidArgument, "could not import asset update public key");
        std::swap(algorithm.handle, provider.handle);
        key = imported;
        return {};
    }
    Status verify(const Bytes &envelope) const {
        if (envelope.size() <= SignatureSize || envelope.size() > MaxManifestBytes)
            return error(ErrorCode::InvalidData, "invalid asset update envelope length");
        Sha256 hash;
        if (auto status = hash.initialize(); !status) return status;
        if (auto status = hash.update(envelope.data() + SignatureSize, envelope.size() - SignatureSize); !status)
            return status;
        auto digest = hash.finish();
        if (!digest) return digest.error();
        if (BCryptVerifySignature(key, nullptr, digest->data(), static_cast<ULONG>(digest->size()),
                                  const_cast<PUCHAR>(envelope.data()), SignatureSize, 0) < 0)
            return error(ErrorCode::AccessDenied, "asset update signature is invalid");
        return {};
    }
};

bool valid_token(std::string_view token) {
    return !token.empty() && token.size() <= 63 &&
           token.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") ==
               std::string_view::npos;
}

bool parse_number(std::string_view field, std::uint64_t &value) {
    if (field.empty() || field.front() == '0') return false;
    const auto parsed = std::from_chars(field.data(), field.data() + field.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == field.data() + field.size();
}

struct Manifest {
    std::uint64_t version{}, expires{}, bytes{};
    Digest digest{};
};

Result<Manifest> read_manifest(const Bytes &envelope, const ManifestKey &key, const AssetUpdateConfig &config) {
    if (auto status = key.verify(envelope); !status) return status.error();
    std::string_view remaining(reinterpret_cast<const char *>(envelope.data() + SignatureSize),
                               envelope.size() - SignatureSize);
    std::array<std::string_view, 8> fields{};
    for (auto &field : fields) {
        const auto newline = remaining.find('\n');
        if (newline == std::string_view::npos)
            return error(ErrorCode::InvalidData, "truncated asset update manifest");
        field = remaining.substr(0, newline);
        remaining.remove_prefix(newline + 1);
    }
    Manifest manifest;
    if (!remaining.empty() || fields[0] != "SHKUPDATE1" ||
        !parse_number(fields[4], manifest.version) || !parse_number(fields[5], manifest.expires) ||
        !parse_number(fields[6], manifest.bytes) || !parse_hex(fields[7], manifest.digest))
        return error(ErrorCode::InvalidData, "invalid asset update manifest");
    if (fields[1] != config.scheme || fields[2] != config.channel)
        return error(ErrorCode::AccessDenied, "asset update is for a different package or channel");
    if (fields[3] != config.compatibility)
        return error(ErrorCode::NotSupported, "asset update requires a different client compatibility version");
    if (manifest.bytes > config.maxPackageBytes)
        return error(ErrorCode::LimitExceeded, "asset update package exceeds the client size limit");
    return manifest;
}

struct HttpClose { void operator()(void *handle) const { WinHttpCloseHandle(handle); } };
using HttpHandle = std::unique_ptr<void, HttpClose>;

struct HttpResponse final : AssetUpdateResponse {
    HttpHandle session, connection, request;
    Result<std::size_t> read(void *output, std::size_t size) override {
        DWORD received{};
        if (!WinHttpReadData(request.get(), output, static_cast<DWORD>(size), &received))
            return win_error("reading HTTPS asset update response");
        return received;
    }
};

Result<AssetUpdater::Fetch> https_fetcher(const std::wstring &url) {
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUserNameLength = parts.dwPasswordLength =
        parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
    if (url.empty() || url.size() > 4096 || !WinHttpCrackUrl(url.c_str(), 0, 0, &parts) ||
        parts.nScheme != INTERNET_SCHEME_HTTPS || !parts.dwHostNameLength ||
        parts.dwUserNameLength || parts.dwPasswordLength || parts.dwExtraInfoLength)
        return error(ErrorCode::InvalidArgument, "asset update repository must be an HTTPS directory URL");
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    const std::wstring path = parts.dwUrlPathLength ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : L"/";
    if (path.back() != L'/' || path.find_first_not_of(
            L"/ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.") != std::wstring::npos ||
        path.find(L"/../") != std::wstring::npos || path.find(L"/./") != std::wstring::npos)
        return error(ErrorCode::InvalidArgument, "invalid asset update repository URL path");
    return AssetUpdater::Fetch{[host, path, port = parts.nPort](std::string_view file)
                                  -> Result<std::unique_ptr<AssetUpdateResponse>> {
        auto response = std::make_unique<HttpResponse>();
        constexpr int TimeoutMs = 10000;
        response->session.reset(WinHttpOpen(L"ShinkouAssetUpdater/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!response->session || !WinHttpSetTimeouts(response->session.get(), TimeoutMs, TimeoutMs, TimeoutMs, TimeoutMs))
            return win_error("opening WinHTTP asset update session");
        response->connection.reset(WinHttpConnect(response->session.get(), host.c_str(), port, 0));
        if (!response->connection) return win_error("connecting to asset update repository");
        const auto resource = path + std::wstring(file.begin(), file.end());
        response->request.reset(WinHttpOpenRequest(response->connection.get(), L"GET", resource.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
        if (!response->request) return win_error("opening HTTPS asset update request");
        DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
        DWORD headerTimeout = TimeoutMs;
        if (!WinHttpSetOption(response->request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) ||
            !WinHttpSetOption(response->request.get(), WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT,
                              &headerTimeout, sizeof(headerTimeout)) ||
            !WinHttpSendRequest(response->request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(response->request.get(), nullptr))
            return win_error("requesting HTTPS asset update");
        DWORD status{}, length = sizeof(status);
        if (!WinHttpQueryHeaders(response->request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &length, WINHTTP_NO_HEADER_INDEX))
            return win_error("reading asset update HTTP status");
        if (status != HTTP_STATUS_OK)
            return Error{ErrorCode::IoError, static_cast<std::int32_t>(status), "asset update HTTP request failed"};
        return std::unique_ptr<AssetUpdateResponse>(std::move(response));
    }};
}

struct CacheLock {
    HANDLE handle{INVALID_HANDLE_VALUE};
    ~CacheLock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};

} // namespace

struct AssetUpdater::Impl {
    AssetSystem &assets;
    const platform::VirtualFileSystem &bundledFiles;
    const AssetUpdateConfig config;
    Fetch fetch;
    platform::VirtualFileSystem cache;
    CacheLock cacheLock;
    ManifestKey key;
    std::optional<Manifest> installed;
    unsigned installedSlot{1};
    Error cacheError;
    bool initialized{false};
    mutable std::mutex mutex;
    AssetUpdateStatus current;
    std::condition_variable wake;
    std::thread worker;
    std::atomic<bool> stopping{false};
    bool requested{true};

    Impl(AssetSystem &system, const platform::VirtualFileSystem &files, AssetUpdateConfig settings, Fetch transport)
        : assets(system), bundledFiles(files), config(std::move(settings)), fetch(std::move(transport)) {}

    Result<std::shared_ptr<const AssetPack>> open_pack(unsigned slot, const Manifest &manifest) const {
        auto verified = cache.open_read(Slots[slot], {config.decodedCacheBytes, [&](const platform::VfsReadFile &stored) -> Status {
            if (stored.size() != manifest.bytes)
                return error(ErrorCode::InvalidData, "asset update package length does not match the manifest");
            Sha256 hash;
            if (auto status = hash.initialize(); !status) return status;
            Bytes buffer(static_cast<std::size_t>((std::min)(manifest.bytes, std::uint64_t{1u << 20})));
            for (std::uint64_t offset = 0; offset < manifest.bytes;) {
                if (stopping.load()) return error(ErrorCode::Cancelled, "asset update stopped");
                auto read = stored.read_at(offset, buffer.data(), buffer.size());
                if (!read) return read.error();
                if (!*read) return error(ErrorCode::InvalidData, "asset update package ended early");
                if (auto status = hash.update(buffer.data(), *read); !status) return status;
                offset += *read;
            }
            auto digest = hash.finish();
            if (!digest) return digest.error();
            if (*digest != manifest.digest)
                return error(ErrorCode::InvalidData, "asset update package SHA-256 does not match the manifest");
            return {};
        }});
        if (!verified) return verified.error();
        return AssetPack::open(std::move(verified).value());
    }

    Result<std::shared_ptr<const AssetPack>> recover() {
        auto state = cache.open_read(InstalledManifest);
        if (!state) return state.error();
        if (state->size() <= SignatureSize + 1 || state->size() > MaxManifestBytes + 1)
            return error(ErrorCode::InvalidData, "invalid installed asset update state");
        Bytes envelope(static_cast<std::size_t>(state->size() - 1));
        std::uint8_t slot{};
        auto read = state->read_at(0, &slot, 1);
        if (!read || *read != 1 || slot > 1)
            return error(ErrorCode::InvalidData, "invalid installed asset update slot");
        read = state->read_at(1, envelope.data(), envelope.size());
        if (!read || *read != envelope.size())
            return error(ErrorCode::InvalidData, "truncated installed asset update state");
        auto manifest = read_manifest(envelope, key, config);
        if (!manifest) return manifest.error();
        if (manifest->version <= config.bundledVersion)
            return error(ErrorCode::NotFound, "bundled asset package is newer than the cache");
        // Remember the signed version even when the package needs repair.
        installed = *manifest;
        installedSlot = slot;
        return open_pack(slot, *manifest);
    }

    Status initialize() {
        if (initialized) return {};
        if (!assets.initialized() || !valid_token(config.scheme) || !valid_token(config.channel) ||
            !valid_token(config.compatibility) || !config.bundledVersion || !config.maxPackageBytes ||
            config.cacheDirectory.empty() || config.checkInterval <= std::chrono::seconds::zero())
            return error(ErrorCode::InvalidArgument, "invalid asset updater configuration");
        if (!fetch) {
            auto transport = https_fetcher(config.repositoryUrl);
            if (!transport) return transport.error();
            fetch = std::move(transport).value();
        }
        if (auto status = key.initialize(config.publicKey); !status) return status;
        auto bundled = AssetPack::open(bundledFiles, config.bundledPackUri, config.decodedCacheBytes);
        if (!bundled) return bundled.error();
        auto version = config.bundledVersion;
        auto source = *bundled;
        installed.reset();
        installedSlot = 1;
        cacheError = {};
        CacheLock writer;
        Error recoverError;
        std::error_code directoryError;
        std::filesystem::create_directories(config.cacheDirectory, directoryError);
        if (directoryError) {
            cacheError = {ErrorCode::IoError, directoryError.value(), "creating asset update cache directory"};
        } else if (auto mounted = cache.mount_directory("updates", config.cacheDirectory); !mounted) {
            cacheError = mounted.error();
        } else {
            const auto lockPath = config.cacheDirectory / L".shinkou-update.lock";
            writer.handle = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (writer.handle == INVALID_HANDLE_VALUE) cacheError = win_error("locking asset update cache");
            auto recovered = recover();
            if (recovered) {
                source = std::move(recovered).value();
                version = installed->version;
            } else if (recovered.error().code != ErrorCode::NotFound) {
                recoverError = recovered.error();
            }
        }
        if (auto status = assets.mount_source(config.scheme, std::move(source)); !status) {
            // Directory setup can fail before the cache mount is installed.
            (void)cache.unmount("updates");
            return status;
        }
        std::swap(cacheLock.handle, writer.handle);
        {
            std::lock_guard lock(mutex);
            current.activeVersion = version;
            current.lastError = cacheError ? cacheError : recoverError;
        }
        initialized = true;
        return {};
    }

    Result<std::size_t> read(AssetUpdateResponse &response, void *output, std::size_t size,
                             std::chrono::steady_clock::time_point deadline) const {
        if (stopping.load()) return error(ErrorCode::Cancelled, "asset update stopped");
        if (std::chrono::steady_clock::now() >= deadline)
            return error(ErrorCode::Timeout, "asset update transfer exceeded its deadline");
        auto received = response.read(output, size);
        if (received && *received > size)
            return error(ErrorCode::InvalidData, "asset update response exceeded the read buffer");
        return received;
    }

    Result<std::uint64_t> update(std::uint64_t activeVersion) {
        if (cacheError) return cacheError;
        auto metadata = fetch("manifest.shupdate");
        if (!metadata) return metadata.error();
        if (!*metadata) return error(ErrorCode::InvalidData, "missing asset update response");
        Bytes envelope(MaxManifestBytes + 1);
        const auto metadataDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        std::size_t size = 0;
        while (size < envelope.size()) {
            auto count = read(**metadata, envelope.data() + size, envelope.size() - size, metadataDeadline);
            if (!count) return count.error();
            if (!*count) break;
            size += *count;
        }
        metadata->reset();
        envelope.resize(size);
        auto manifest = read_manifest(envelope, key, config);
        if (!manifest) return manifest.error();
        const auto minimum = installed ? installed->version : config.bundledVersion;
        if (manifest->version < minimum || (installed && manifest->version == minimum &&
            (manifest->digest != installed->digest || manifest->bytes != installed->bytes)))
            return error(ErrorCode::Conflict, "asset update version would roll back or replace a published version");
        if (manifest->version <= activeVersion) return activeVersion;
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if (now < 0 || manifest->expires <= static_cast<std::uint64_t>(now))
            return error(ErrorCode::AccessDenied, "asset update manifest has expired");

        auto package = fetch("pack-" + std::to_string(manifest->version) + "-" + hex_digest(manifest->digest) + ".shpak");
        if (!package) return package.error();
        if (!*package) return error(ErrorCode::InvalidData, "missing asset update package response");
        const unsigned slot = 1 - installedSlot;
        const auto packageDeadline = std::chrono::steady_clock::now() + std::chrono::hours(2);
        auto downloaded = cache.write_atomic(Slots[slot], manifest->bytes,
            [&](std::uint64_t offset, void *output, std::size_t bytes) -> Status {
                auto *dest = static_cast<std::uint8_t *>(output);
                std::size_t written = 0;
                while (written < bytes) {
                    const auto chunk = (std::min)(NetworkReadBytes, bytes - written);
                    auto count = read(**package, dest + written, chunk, packageDeadline);
                    if (!count) return count.error();
                    if (!*count) return error(ErrorCode::InvalidData, "asset update download ended early");
                    written += *count;
                }
                if (offset + bytes == manifest->bytes) {
                    std::uint8_t trailing;
                    auto count = read(**package, &trailing, 1, packageDeadline);
                    if (!count) return count.error();
                    if (*count) return error(ErrorCode::InvalidData, "asset update download exceeds the signed length");
                }
                return {};
            });
        if (!downloaded) return downloaded.error();
        package->reset();
        auto pack = open_pack(slot, *manifest);
        if (!pack) return pack.error();
        if (stopping.load()) return error(ErrorCode::Cancelled, "asset update stopped");
        envelope.insert(envelope.begin(), static_cast<std::uint8_t>(slot));
        if (auto status = cache.write_atomic(InstalledManifest, envelope.data(), envelope.size()); !status)
            return status.error();
        if (auto status = assets.replace_source(config.scheme, std::move(pack).value()); !status)
            return status.error();
        installed = *manifest;
        installedSlot = slot;
        return manifest->version;
    }

    void run() {
        std::unique_lock lock(mutex);
        while (!stopping.load()) {
            requested = false;
            current.checking = true;
            auto activeVersion = current.activeVersion;
            lock.unlock();
            Result<std::uint64_t> result = activeVersion;
            try {
                result = update(activeVersion);
            } catch (const std::exception &ex) {
                result = Error{ErrorCode::Unknown, 0, ex.what()};
            } catch (...) {
                result = error(ErrorCode::Unknown, "unexpected asset update failure");
            }
            lock.lock();
            current.checking = false;
            if (result) {
                current.activeVersion = *result;
                current.lastError = {};
            } else if (result.error().code != ErrorCode::Cancelled) {
                current.lastError = std::move(result.error());
            }
            wake.wait_for(lock, config.checkInterval, [&] { return stopping.load() || requested; });
        }
    }
};

AssetUpdater::AssetUpdater(AssetSystem &assets, const platform::VirtualFileSystem &bundledFiles,
                           AssetUpdateConfig config, Fetch fetch)
    : impl_(std::make_unique<Impl>(assets, bundledFiles, std::move(config), std::move(fetch))) {}

AssetUpdater::~AssetUpdater() { stop(); }
Status AssetUpdater::initialize() { return impl_->initialize(); }

Status AssetUpdater::start() {
    if (!impl_->initialized) return error(ErrorCode::InvalidState, "asset updater is not initialized");
    if (impl_->worker.joinable()) return {};
    impl_->stopping.store(false);
    try {
        impl_->worker = std::thread([this] { impl_->run(); });
    } catch (const std::system_error &ex) {
        return Error{ErrorCode::SystemFailure, ex.code().value(), ex.what()};
    }
    return {};
}

void AssetUpdater::check_now() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->requested = true;
    }
    impl_->wake.notify_one();
}

void AssetUpdater::stop() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping.store(true);
    }
    impl_->wake.notify_one();
    if (impl_->worker.joinable()) impl_->worker.join();
}

AssetUpdateStatus AssetUpdater::status() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->current;
}

} // namespace shinkou::assets
