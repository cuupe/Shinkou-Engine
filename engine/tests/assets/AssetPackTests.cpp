#include "shinkou/assets/AssetPack.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>

namespace {
using namespace shinkou;
using assets::AssetPack;
using platform::VfsCompression;
using platform::VirtualFileSystem;
namespace fs = std::filesystem;

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
void require(const core::Result<T> &value) {
    if (!value) throw std::runtime_error(value.error().describe());
}

struct Scratch {
    fs::path path = fs::temp_directory_path() / ("shinkou-asset-pack-tests-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~Scratch() { std::error_code error; fs::remove_all(path, error); }
};

class DependencyProcessor final : public assets::IAssetProcessor {
public:
    bool process(const assets::AssetProcessContext &context, assets::AssetArtifact &artifact,
                 std::string &) const override {
        require(context.sourcePath.generic_string() == "level.lvl", "processor did not receive logical path");
        artifact.payload = context.sourceBytes;
        artifact.format = "test-level";
        const auto prefix = context.key.uri.substr(0, context.key.uri.find("://") + 3);
        artifact.dependencies.push_back({{prefix + "folder/data.bin", "raw"}, true});
        return true;
    }
};

void flip_byte(const fs::path &path, std::streamoff offset) {
    std::fstream stream(path, std::ios::binary | std::ios::in | std::ios::out);
    stream.seekg(offset);
    const int value = stream.get();
    require(value != EOF, "test fixture byte unavailable");
    stream.seekp(offset);
    stream.put(static_cast<char>(value ^ 0x80));
    stream.close();
    require(stream.good(), "test fixture write failed");
}

void contracts(const fs::path &root) {
    for (auto name : {"data", "packages", "vault", "extract"}) fs::create_directories(root / name);
    VirtualFileSystem vfs;
    require(vfs.mount_directory("source", root / "data"));
    require(vfs.mount_directory("packs", root / "packages"));
    require(vfs.mount_directory("extract", root / "extract"));
    auto key = VirtualFileSystem::generate_key();
    require(key);
    require(vfs.mount_encrypted("vault", root / "vault", *key));
    require(vfs.create_directories("source://folder"));
    require(vfs.write_atomic("source://level.lvl", "level", 5));
    require(vfs.write_atomic(u8"source://folder/空.txt", nullptr, 0));
    std::vector<std::uint8_t> original(65536 * 5 + 19, 42);
    std::mt19937 random(42);
    for (std::size_t i = 65536; i < 65536 * 4; ++i) original[i] = static_cast<std::uint8_t>(random());
    require(vfs.write_atomic("source://folder/data.bin", original.data(), original.size()));

    require(vfs.write_atomic("packs://empty", nullptr, 0, VfsCompression::Fast));
    require(vfs.write_atomic("vault://empty", nullptr, 0, VfsCompression::Fast));
    for (const auto uri : {"packs://empty", "vault://empty"}) {
        const auto empty = vfs.open_read(uri);
        require(empty);
        require(empty->size() == 0 && empty->block_encoded(), "empty compressed file lost its format");
    }
    require(AssetPack::build(vfs, "source://", "packs://game.shpak"));
    require(AssetPack::build(vfs, "source://", "vault://game.shpak", VfsCompression::Fast));
    require(AssetPack::build(vfs, "source://", "vault://deflate.shpak", VfsCompression::Balanced));
    require(AssetPack::build(vfs, "source://", "packs://store.shpak", VfsCompression::Store));
    require(!AssetPack::build(vfs, "source://", "source://nested.shpak"), "pack accepted an output in its input tree");
    const auto stored = AssetPack::open(vfs, "packs://store.shpak");
    require(stored);
    require((*stored)->verify());

    const auto native = AssetPack::open(vfs, "packs://game.shpak");
    const auto secret = AssetPack::open(vfs, "vault://game.shpak");
    const auto deflate = AssetPack::open(vfs, "vault://deflate.shpak", 0);
    const auto boundedCache = AssetPack::open(vfs, "vault://game.shpak", 64 * 1024);
    require(native);
    require(secret);
    require(deflate);
    require(boundedCache);
    require(!AssetPack::open(vfs, "vault://game.shpak", 65u << 20), "cache accepted over-allocation");
    for (const auto &pack : {*native, *secret, *deflate}) {
        require(pack->entries().size() == 3 && pack->stored_size() < (*stored)->stored_size() &&
                pack->stored_size() > 65536 * 3, "block fallback or compression size is wrong");
        require(pack->verify());
        const auto data = pack->read("folder/data.bin", original.size());
        require(data);
        require(*data == original, "pack round trip differs");
        std::array<std::uint8_t, 110> range{};
        const auto ranged = pack->read_at("folder/data.bin", 65500, range.data(), range.size());
        require(ranged);
        require(*ranged == range.size() && std::equal(range.begin(), range.end(), original.begin() + 65500),
                "range crossing two blocks differed");
        require(!pack->read("folder/data.bin", 1024), "packed asset ignored the caller's limit");
        require(pack->contains(u8"folder/空.txt"), "zero length Unicode entry missing");
    }
    std::atomic<bool> failed{false};
    std::vector<std::thread> readers;
    for (std::size_t worker = 0; worker < 4; ++worker) {
        readers.emplace_back([&, worker] {
            std::array<std::uint8_t, 4096> range{};
            for (std::size_t i = 0; i < 60; ++i) {
                const auto offset = ((i / 3) * 65536 + 64129 + worker * 37) % (original.size() - range.size());
                const auto read = (*boundedCache)->read_at("folder/data.bin", offset, range.data(), range.size());
                if (!read || *read != range.size() || !std::equal(range.begin(), range.end(), original.begin() + offset))
                    failed = true;
            }
        });
    }
    for (auto &reader : readers) reader.join();
    require(!failed, "concurrent reads across the one-block cache returned incorrect bytes");

    assets::AssetSystemConfig config;
    config.projectRoot = root / "data";
    config.cacheRoot = root / "cache";
    config.workerCount = 2;
    config.enableFileWatching = false;
    assets::AssetSystem assets(config);
    assets.register_extension("lvl", "level");
    assets.register_processor("level", std::make_unique<DependencyProcessor>());
    require(assets.mount_source("game", *secret));
    require(assets.initialize(), "asset runtime did not initialize");
    const auto level = assets.load({"game://level.lvl", ""});
    require(level && level.data->size() == 5 && level.data->dependencies.size() == 1,
            level.error.c_str());
    const auto loaded = assets.request({"game://folder/data.bin", ""}).get();
    require(loaded && *loaded.data->bytes == original, "runtime did not load the packed dependency");
    const auto typed = assets.load({"game://folder/data.bin", "texture"});
    require(typed && typed.data->format == "texture" && *typed.data->bytes == original,
            "typed asset changed while transferring its owned buffer");
    require(fs::is_empty(config.cacheRoot), "encrypted source wrote an unencrypted artifact cache");
    require(!assets.load({"game://missing.bin", ""}), "runtime unexpectedly loaded a missing pack entry");
    require((*secret)->extract(vfs, "extract://"));
    auto extracted = vfs.open_read("extract://folder/data.bin");
    require(extracted);
    std::vector<std::uint8_t> materialized(original.size());
    require(extracted->read_at(0, materialized.data(), materialized.size()));
    require(materialized == original && !(*secret)->extract(vfs, "extract://"), "extraction contents or overwrite policy failed");

    const auto packagePath = root / "packages" / "game.shpak";
    const auto alteredPath = root / "packages" / "altered.shpak";
    fs::copy_file(packagePath, alteredPath);
    flip_byte(alteredPath, static_cast<std::streamoff>(fs::file_size(alteredPath) / 2));
    const auto modified = AssetPack::open(vfs, "packs://altered.shpak");
    require(modified);
    require(!(*modified)->verify(), "damaged stored block passed verification");
    fs::copy_file(packagePath, root / "packages" / "index.shpak");
    const auto indexPath = root / "packages" / "index.shpak";
    flip_byte(indexPath, static_cast<std::streamoff>(fs::file_size(indexPath) - 1));
    require(!AssetPack::open(vfs, "packs://index.shpak"), "damaged block index was accepted");
    require(vfs.write_atomic("packs://truncated.shpak", "SHKPCZ03", 8));
    require(!vfs.open_read("packs://truncated.shpak"), "truncated compressed signature was accepted as plain data");
}
} // namespace

int main() {
    try {
        Scratch scratch;
        contracts(scratch.path);
        std::cout << "Asset pack, VFS compression, encryption and runtime contracts passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
