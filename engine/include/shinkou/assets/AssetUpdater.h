#pragma once

#include "shinkou/assets/AssetPack.h"

#include <chrono>

#if defined(_WIN32)
namespace shinkou::assets {

struct AssetUpdateConfig {
    std::string scheme;
    std::string channel;
    std::string compatibility;
    std::string bundledPackUri;
    std::uint64_t bundledVersion{1};
    std::filesystem::path cacheDirectory;
    std::wstring repositoryUrl;
    // Hex-encoded P-256 public point, X then Y (128 hex characters).
    std::string publicKey;
    std::uint64_t maxPackageBytes{2ull << 30};
    std::size_t decodedCacheBytes{8u << 20};
    std::chrono::seconds checkInterval{300};
};

struct AssetUpdateStatus {
    std::uint64_t activeVersion{0};
    bool checking{false};
    core::Error lastError;
};

class AssetUpdateResponse {
public:
    virtual ~AssetUpdateResponse() = default;
    // Fill up to size bytes. Zero indicates EOF.
    virtual core::Result<std::size_t> read(void *output, std::size_t size) = 0;
};

class AssetUpdater final {
public:
    // The default fetcher uses WinHTTP HTTPS. A custom fetcher opens a
    // repository-relative file and still goes through all content checks.
    using Fetch = std::function<core::Result<std::unique_ptr<AssetUpdateResponse>>(std::string_view)>;

    AssetUpdater(AssetSystem &assets, const platform::VirtualFileSystem &bundledFiles,
                 AssetUpdateConfig config, Fetch fetch = {});
    ~AssetUpdater();

    // Call before any assets in this scheme are requested. Select the cached
    // package or the bundled fallback, even when the repository is offline.
    core::Status initialize();
    core::Status start();
    void check_now();
    void stop();
    AssetUpdateStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace shinkou::assets
#endif
