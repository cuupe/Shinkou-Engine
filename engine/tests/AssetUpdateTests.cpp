#include "shinkou/assets/AssetUpdater.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace shinkou;
using namespace shinkou::assets;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
void require(const core::Result<T> &result) {
    if (!result) throw std::runtime_error(result.error().describe());
}

template<class Predicate>
void await(Predicate predicate, const char *message) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!predicate()) {
        require(std::chrono::steady_clock::now() < deadline, message);
        std::this_thread::sleep_for(2ms);
    }
}

struct Scratch {
    fs::path path = fs::temp_directory_path() / ("shinkou-asset-update-tests-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~Scratch() { std::error_code error; fs::remove_all(path, error); }
};

struct SigningKey {
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_KEY_HANDLE key{};

    SigningKey() {
        require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) >= 0 &&
                BCryptGenerateKeyPair(algorithm, &key, 256, 0) >= 0 &&
                BCryptFinalizeKeyPair(key, 0) >= 0, "could not generate test signing key");
    }
    ~SigningKey() {
        if (key) BCryptDestroyKey(key);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    }

    static std::string hex(const std::uint8_t *bytes, std::size_t length) {
        std::string text;
        for (std::size_t i = 0; i < length; ++i) {
            text.push_back("0123456789abcdef"[bytes[i] >> 4]);
            text.push_back("0123456789abcdef"[bytes[i] & 15]);
        }
        return text;
    }

    std::string public_key() const {
        std::array<std::uint8_t, sizeof(BCRYPT_ECCKEY_BLOB) + 64> blob{};
        ULONG bytes{};
        require(BCryptExportKey(key, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob.data(), blob.size(), &bytes, 0) >= 0 &&
                bytes == blob.size(), "could not export test public key");
        return hex(blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), 64);
    }

    static std::array<std::uint8_t, 32> sha256(void *data, std::size_t bytes) {
        BCRYPT_ALG_HANDLE algorithm{};
        require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0,
                "could not open test SHA-256");
        std::array<std::uint8_t, 32> digest{};
        const auto status = BCryptHash(algorithm, nullptr, 0, static_cast<PUCHAR>(data), static_cast<ULONG>(bytes),
                                       digest.data(), digest.size());
        BCryptCloseAlgorithmProvider(algorithm, 0);
        require(status >= 0, "could not hash test bytes");
        return digest;
    }

    std::pair<Bytes, std::string> release(Bytes &package, std::uint64_t version,
                                          std::string compatibility = "1", bool expired = false) const {
        auto digest = sha256(package.data(), package.size());
        const auto digestText = hex(digest.data(), digest.size());
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        auto text = "SHKUPDATE1\ngame\nstable\n" + compatibility + "\n" + std::to_string(version) + "\n" +
            std::to_string(expired ? now - 60 : now + 3600) + "\n" + std::to_string(package.size()) + "\n" +
            digestText + "\n";
        digest = sha256(text.data(), text.size());
        Bytes envelope(64);
        ULONG written{};
        require(BCryptSignHash(key, nullptr, digest.data(), digest.size(), envelope.data(), envelope.size(),
                               &written, 0) >= 0 && written == 64, "could not sign test update");
        envelope.insert(envelope.end(), text.begin(), text.end());
        return {std::move(envelope), "pack-" + std::to_string(version) + "-" + digestText + ".shpak"};
    }
};

struct Response final : AssetUpdateResponse {
    Bytes bytes;
    std::size_t position{};
    explicit Response(Bytes data) : bytes(std::move(data)) {}
    core::Result<std::size_t> read(void *output, std::size_t size) override {
        const auto count = (std::min)({bytes.size() - position, size, std::size_t{43}});
        if (count) std::memcpy(output, bytes.data() + position, count);
        position += count;
        return count;
    }
};

struct Repository {
    std::mutex mutex;
    Bytes manifest, package;
    std::string packageName;
    std::atomic_uint manifestRequests{0}, packageRequests{0};
    bool online{true};

    void publish(std::pair<Bytes, std::string> release, Bytes bytes) {
        std::lock_guard lock(mutex);
        manifest = std::move(release.first);
        packageName = std::move(release.second);
        package = std::move(bytes);
        online = true;
    }
    AssetUpdater::Fetch fetch() {
        return [&](std::string_view file) -> core::Result<std::unique_ptr<AssetUpdateResponse>> {
            std::lock_guard lock(mutex);
            if (file == "manifest.shupdate") {
                ++manifestRequests;
                if (online) return std::unique_ptr<AssetUpdateResponse>(new Response(manifest));
            } else if (file == packageName) {
                ++packageRequests;
                return std::unique_ptr<AssetUpdateResponse>(new Response(package));
            }
            return core::Error{core::ErrorCode::IoError, 0, "test repository unavailable"};
        };
    }
};

struct GateProcessor final : IAssetProcessor {
    std::atomic_bool &block;
    std::atomic_bool &entered;
    std::atomic_bool &release;
    GateProcessor(std::atomic_bool &block, std::atomic_bool &entered, std::atomic_bool &release)
        : block(block), entered(entered), release(release) {}
    bool process(const AssetProcessContext &context, AssetArtifact &artifact, std::string &) const override {
        if (block.exchange(false)) {
            entered.store(true);
            await([&] { return release.load(); }, "test loader gate did not open");
        }
        artifact.payload = context.sourceBytes;
        return true;
    }
};

struct DependencyProcessor final : IAssetProcessor {
    bool process(const AssetProcessContext &context, AssetArtifact &artifact, std::string &) const override {
        artifact.payload = context.sourceBytes;
        artifact.dependencies.push_back({{"game://data.bin", "hot"}, true});
        return true;
    }
};

bool has_bytes(const std::shared_ptr<const AssetData> &data, std::string_view expected) {
    return data && data->bytes && data->bytes->size() == expected.size() &&
           std::equal(data->bytes->begin(), data->bytes->end(), expected.begin());
}

void contracts(const fs::path &root) {
    fs::create_directories(root / "source");
    fs::create_directories(root / "packs");
    platform::VirtualFileSystem files;
    require(files.mount_directory("source", root / "source"));
    require(files.mount_directory("packs", root / "packs"));
    const auto build = [&](const char *name, std::string_view contents) {
        require(files.write_atomic("source://data.bin", contents.data(), contents.size()));
        require(AssetPack::build(files, "source://", std::string("packs://") + name));
        std::ifstream stream(root / "packs" / name, std::ios::binary);
        require(stream.good(), "could not read update package");
        return Bytes(std::istreambuf_iterator<char>(stream), {});
    };
    build("base.shpak", "old");
    auto v2 = build("two.shpak", "second");
    auto v3 = build("three.shpak", "third");
    std::ofstream(root / "dependent.bin", std::ios::binary) << "dependency";
    AssetSystemConfig runtime;
    runtime.projectRoot = root;
    runtime.enableDiskCache = false;
    runtime.enableFileWatching = false;
    runtime.workerCount = 2;
    SigningKey signing;
    AssetUpdateConfig config;
    config.scheme = "game";
    config.channel = "stable";
    config.compatibility = "1";
    config.bundledPackUri = "packs://base.shpak";
    config.cacheDirectory = root / "updates";
    config.publicKey = signing.public_key();
    config.checkInterval = 60s;
    Repository repository;
    const AssetKey data{"game://data.bin", "hot"};
    const AssetKey rawData{"game://data.bin", "raw"};
    const AssetKey dependent{"project://dependent.bin", "dependency"};

    const auto check = [&](AssetUpdater &updater, std::uint64_t version, core::ErrorCode code) {
        const auto requests = repository.manifestRequests.load();
        updater.check_now();
        await([&] {
            const auto status = updater.status();
            return repository.manifestRequests.load() > requests && !status.checking &&
                   status.activeVersion == version && status.lastError.code == code;
        }, "asset updater did not report the expected check result");
    };
    {
        AssetSystem system(runtime);
        require(system.initialize(), "could not start asset system");
        auto retryConfig = config;
        retryConfig.cacheDirectory = root / "retry-updates";
        AssetUpdater updater(system, files, retryConfig, repository.fetch());
        require(!system.load(rawData), "unmounted asset unexpectedly loaded");
        const auto conflict = updater.initialize();
        require(!conflict && conflict.error().code == core::ErrorCode::Conflict,
                "updater mounted a scheme with existing requests");

        system.shutdown();
        require(system.initialize(), "could not restart asset system after a mount conflict");
        require(updater.initialize());
        require(has_bytes(system.load(rawData).data, "old"), "retry did not mount the bundled package");
        repository.publish(signing.release(v2, 2), v2);
        require(updater.start());
        await([&] { return updater.status().activeVersion == 2; },
              "updater retry could not write to its cache");
        require(has_bytes(system.load(rawData).data, "second"), "retry did not activate the downloaded package");
    }
    {
        std::atomic_bool block{false}, entered{false}, release{false};
        AssetSystem system(runtime);
        require(system.initialize(), "could not start asset system");
        system.register_processor("hot", std::make_unique<GateProcessor>(block, entered, release));
        system.register_processor("dependency", std::make_unique<DependencyProcessor>());
        auto invalidConfig = config;
        invalidConfig.repositoryUrl = L"http://example.com/assets/";
        AssetUpdater invalidUpdater(system, files, invalidConfig);
        require(!invalidUpdater.initialize(), "plain HTTP repository was accepted");
        AssetUpdater updater(system, files, config, repository.fetch());
        require(updater.initialize());
        const auto old = system.load(data);
        const auto oldDependent = system.load(dependent);
        require(old && oldDependent && has_bytes(old.data, "old"), "bundled resources did not load");
        unsigned reloaded = 0;
        auto listener = system.subscribe([&](const AssetSnapshot &asset, AssetEventType event) {
            if (event == AssetEventType::Reloaded && (asset.key == data || asset.key == dependent)) ++reloaded;
        });
        block.store(true);
        const auto inFlight = system.reload_async(data, false);
        await([&] { return entered.load(); }, "old-generation load was not started");
        repository.publish(signing.release(v2, 2), v2);
        require(updater.start());
        await([&] { return updater.status().activeVersion == 2; }, "background update did not activate signed package");
        require(has_bytes(system.get(old.handle), "old"), "old handle stopped serving during refresh");
        release.store(true);
        require(inFlight.wait_for(5s) == std::future_status::ready && has_bytes(inFlight.get().data, "second"),
                "in-flight old package data was published after switching");
        const auto rebuiltDependent = system.load(dependent);
        require(rebuiltDependent && rebuiltDependent.handle.generation != oldDependent.handle.generation,
                "dependent outside the updated mount did not reload");
        system.poll();
        require(reloaded == 2, "resource reload notifications were missing or duplicated");
        system.unsubscribe(listener);
        require(has_bytes(old.data, "old") && !system.get(old.handle), "old snapshot lifetime or generation changed");

        const auto hits = repository.packageRequests.load();
        check(updater, 2, core::ErrorCode::None);
        require(repository.packageRequests.load() == hits, "up-to-date package downloaded again");
        auto invalid = signing.release(v3, 3);
        invalid.first[10] ^= 1;
        repository.publish(std::move(invalid), v3);
        check(updater, 2, core::ErrorCode::AccessDenied);
        repository.publish(signing.release(v3, 3, "2"), v3);
        check(updater, 2, core::ErrorCode::NotSupported);
        repository.publish(signing.release(v3, 3, "1", true), v3);
        check(updater, 2, core::ErrorCode::AccessDenied);
        repository.publish(signing.release(v3, 2), v3);
        check(updater, 2, core::ErrorCode::Conflict);
        require(repository.packageRequests.load() == hits, "failed metadata triggered a package download");
        auto damaged = v3;
        damaged[damaged.size() / 2] ^= 1;
        repository.publish(signing.release(v3, 3), damaged);
        check(updater, 2, core::ErrorCode::InvalidData);
        damaged.pop_back();
        repository.publish(signing.release(v3, 3), damaged);
        check(updater, 2, core::ErrorCode::InvalidData);
        damaged = v3;
        damaged.push_back(0);
        repository.publish(signing.release(v3, 3), damaged);
        check(updater, 2, core::ErrorCode::InvalidData);
        require(has_bytes(system.load(data).data, "second"), "failed download replaced the live package");
        repository.publish(signing.release(v3, 3), v3);
        check(updater, 3, core::ErrorCode::None);
        require(has_bytes(system.load(data).data, "third"), "retried package was not activated");
        repository.publish(signing.release(v2, 2), v2);
        check(updater, 3, core::ErrorCode::Conflict);
    }
    {
        AssetSystem system(runtime);
        require(system.initialize(), "could not restart asset system");
        {
            std::lock_guard lock(repository.mutex);
            repository.online = false;
        }
        AssetUpdater updater(system, files, config, repository.fetch());
        require(updater.initialize());
        require(updater.status().activeVersion == 3 && has_bytes(system.load(rawData).data, "third"),
                "last verified package was not loaded offline at restart");
        require(updater.start());
        await([&] { return updater.status().lastError.code == core::ErrorCode::IoError; },
              "offline client did not report the unavailable repository");
        require(has_bytes(system.load(rawData).data, "third"), "offline check replaced the active package");
    }
    {
        repository.publish(signing.release(v2, 2), v2);
        std::ofstream(config.cacheDirectory / "content-b.shpak", std::ios::binary | std::ios::trunc) << "broken";
        AssetSystem system(runtime);
        require(system.initialize(), "could not restart asset system with damaged cache");
        AssetUpdater updater(system, files, config, repository.fetch());
        require(updater.initialize());
        require(updater.status().activeVersion == 1 && has_bytes(system.load(rawData).data, "old"),
                "bundled fallback did not survive a damaged cache");
        require(updater.start());
        await([&] { return updater.status().lastError.code == core::ErrorCode::Conflict; },
              "damaged package allowed repository rollback");
        repository.publish(signing.release(v3, 3), v3);
        check(updater, 3, core::ErrorCode::None);
        require(has_bytes(system.load(rawData).data, "third"), "same-version repair did not restore signed package");
    }
}
} // namespace

int main() {
    try {
        Scratch scratch;
        contracts(scratch.path);
        std::cout << "Asset update signature, hot reload, rollback and recovery contracts passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
