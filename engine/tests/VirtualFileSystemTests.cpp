#include "shinkou/platform/VirtualFileSystem.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

namespace {
using shinkou::core::Error;
using shinkou::core::ErrorCode;
using shinkou::core::Result;
using shinkou::core::Status;
using shinkou::platform::VirtualFileSystem;
using shinkou::platform::VfsFormatPolicy;
using shinkou::platform::VfsKey;
using shinkou::platform::VfsReadFile;
namespace fs = std::filesystem;

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
void require(const Result<T> &result) {
    if (!result) throw std::runtime_error(result.error().describe());
}

struct TestDirectory {
    fs::path path = fs::temp_directory_path() /
        ("shinkou-vfs-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TestDirectory() { require(fs::create_directory(path), "could not create test directory"); }
    ~TestDirectory() { std::error_code error; fs::remove_all(path, error); }
};

void reject_junction(VirtualFileSystem &vfs, const fs::path &plain, const fs::path &vault) {
    // Use a junction so this contract runs on NTFS without Developer Mode.
    struct Junction {
        DWORD tag{IO_REPARSE_TAG_MOUNT_POINT};
        WORD length{0}, reserved{0}, substituteOffset{0}, substituteLength{0};
        WORD printOffset{0}, printLength{0};
        wchar_t names[2048]{};
    } junction;
    const auto target = L"\\??\\" + fs::absolute(plain).wstring();
    require(target.size() + 2 < std::size(junction.names), "junction fixture path is too long");
    std::copy(target.begin(), target.end(), junction.names);
    junction.substituteLength = static_cast<WORD>(target.size() * sizeof(wchar_t));
    junction.printOffset = junction.substituteLength + sizeof(wchar_t);
    junction.length = junction.printOffset + 8 + sizeof(wchar_t);
    const auto alias = vault / "external";
    require(fs::create_directory(alias), "cannot create junction fixture");
    const auto handle = CreateFileW(alias.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    require(handle != INVALID_HANDLE_VALUE, "cannot open junction fixture");
    DWORD returned = 0;
    const auto created = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &junction, junction.length + 8,
                                         nullptr, 0, &returned, nullptr);
    CloseHandle(handle);
    require(created, "cannot install junction fixture");
    const auto read = vfs.open_read("vault://external/plain");
    require(!read && read.error().code == ErrorCode::AccessDenied, "VFS followed a directory junction");
    require(!vfs.write_atomic("vault://external/escape", "x", 1) && !fs::exists(plain / "escape"),
            "VFS write escaped through a directory junction");
    require(!vfs.remove("vault://external"), "VFS accepted a junction as a regular entry");
    require(RemoveDirectoryW(alias.c_str()), "cannot remove junction fixture");
}

void flip_byte(const fs::path &path, std::streamoff offset) {
    std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
    stream.seekg(offset);
    const auto value = stream.get();
    require(value != EOF, "cannot read byte to alter test fixture");
    stream.seekp(offset);
    stream.put(static_cast<char>(value ^ 0x80));
    stream.close();
    require(stream.good(), "cannot alter test fixture");
}

std::vector<std::uint8_t> read_all(const VfsReadFile &file) {
    std::vector<std::uint8_t> content(static_cast<std::size_t>(file.size()));
    const auto count = file.read_at(0, content.data(), content.size());
    require(count);
    require(*count == content.size(), "whole file read returned a short result");
    return content;
}

void write_fixture(const fs::path &path, std::string_view hex) {
    const auto digit = [](char value) { return value <= '9' ? value - '0' : value - 'a' + 10; };
    std::ofstream file(path, std::ios::binary);
    for (std::size_t index = 0; index < hex.size(); index += 2)
        file.put(static_cast<char>(digit(hex[index]) * 16 + digit(hex[index + 1])));
    file.close();
    require(file.good(), "could not write VFS format fixture");
}

void format_contracts(VirtualFileSystem &vfs, const fs::path &root) {
    const auto legacy = root / "legacy";
    const auto current = root / "current";
    const auto other = root / "other";
    for (const auto &path : {legacy, current, other}) fs::create_directories(path);
    VfsKey key{};
    for (std::size_t index = 0; index < key.size(); ++index) key[index] = static_cast<std::uint8_t>(index);

    // Fixed vectors generated independently using HMAC-SHA-256 and AES-GCM.
    constexpr auto legacyMarker =
        "53484b56465330310000000000000000a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
        "b0b1b2b3b4b5b6b7b8b9babbbcbdbebf3e317b44c92430ace0d2c50abf567c23";
    constexpr auto legacyFile =
        "53484b56465330310f00000000000000c0c1c2c3c4c5c6c7c8c9cacbcccdcecf"
        "d0d1d2d3d4d5d6d7d8d9dadbdcdddedfd18791b9154eb972d28e51ddff2e200e"
        "539ee480b27b9c96336a26021346a12d51cb85478ab8b4f53702a1be59fbc5";
    constexpr auto currentMarker =
        "53484b564c5430320000000000000000a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
        "b0b1b2b3b4b5b6b7b8b9babbbcbdbebf90231d4cd9c49b88c96a70a276cb8510";
    constexpr auto currentFile =
        "53484b56465330320f00000000000000c0c1c2c3c4c5c6c7c8c9cacbcccdcecf"
        "d0d1d2d3d4d5d6d7d8d9dadbdcdddedf0fbbc2fb9414a101263fd309aa626d5e"
        "a91fea24a9c4c5c993032e4cbb33b823f86180dbf0ab1106c1480452743dd3";
    write_fixture(legacy / ".shinkou-vfs-key", legacyMarker);
    write_fixture(legacy / "sample", legacyFile);
    write_fixture(current / ".shinkou-vfs-key", currentMarker);
    write_fixture(current / "sample", currentFile);
    write_fixture(current / "legacy", legacyFile);
    write_fixture(current / "marker-as-file", currentMarker);
    const auto strict = vfs.mount_encrypted("strict", legacy, key, true, VfsFormatPolicy::CurrentOnly);
    require(!strict && strict.error().code == ErrorCode::NotSupported, "strict mount accepted a legacy marker");
    require(vfs.mount_encrypted("legacy", legacy, key));
    require(vfs.mount_encrypted("current", current, key));
    require(vfs.mount_encrypted("other", other, key, false, VfsFormatPolicy::CurrentOnly));

    for (const auto uri : {"legacy://sample", "current://sample"}) {
        const auto opened = vfs.open_read(uri);
        require(opened);
        const auto data = read_all(*opened);
        require(std::string(data.begin(), data.end()) == "format contract", "format fixture decryption failed");
    }
    const auto downgrade = vfs.open_read("current://legacy");
    require(!downgrade && downgrade.error().code == ErrorCode::NotSupported, "current vault accepted legacy file");
    require(!vfs.open_read("current://marker-as-file"), "vault marker was accepted as a file");
    fs::copy_file(current / "sample", other / "foreign");
    const auto foreign = vfs.open_read("other://foreign");
    require(!foreign && foreign.error().code == ErrorCode::InvalidData, "vault accepted another vault's ciphertext");

    require(vfs.write_atomic("legacy://sample", "upgraded", 8));
    std::ifstream disk(legacy / "sample", std::ios::binary);
    std::array<char, 8> format{};
    disk.read(format.data(), format.size());
    require(std::string_view(format.data(), format.size()) == "SHKVFS02", "legacy rewrite emitted the old format");
    disk.close();
    require(vfs.unmount("legacy"));
    require(vfs.mount_encrypted("legacy", legacy, key, true));
    const auto rewritten = vfs.open_read("legacy://sample");
    require(rewritten);
    const auto data = read_all(*rewritten);
    require(std::string(data.begin(), data.end()) == "upgraded", "legacy vault lost its rewritten file after remount");
}

void dpapi_contracts() {
    const auto key = VirtualFileSystem::generate_key();
    require(key);
    const auto protectedKey = VirtualFileSystem::protect_key_for_current_user(*key);
    require(protectedKey);
    const auto recovered = VirtualFileSystem::unprotect_key_for_current_user(*protectedKey);
    require(recovered);
    require(*key == *recovered, "DPAPI key changed after round trip");
    auto altered = *protectedKey;
    altered.back() ^= 0x80;
    require(!VirtualFileSystem::unprotect_key_for_current_user(altered), "DPAPI accepted a corrupted key blob");
    require(!VirtualFileSystem::unprotect_key_for_current_user({}), "DPAPI accepted an empty key blob");
    require(!VirtualFileSystem::unprotect_key_for_current_user(std::vector<std::uint8_t>(65537)),
            "DPAPI accepted an oversized key blob");
}

void contracts(VirtualFileSystem &vfs, const fs::path &plain, const fs::path &encrypted) {
    const auto key = VirtualFileSystem::generate_key();
    require(key);
    require(vfs.mount_directory("native", plain));
    require(vfs.mount_encrypted("vault", encrypted, *key));
    require(!vfs.mount_directory("NATIVE", plain), "duplicate mount name was accepted");
    require(vfs.create_directories(u8"vault://数据/cache"));
    const auto uri = u8"vault://数据/cache/item.bin";
    const auto diskFile = encrypted / fs::u8path(u8"数据/cache/item.bin");
    for (const auto invalid : {"vault://../outside", "vault://a\\b", "vault://x:stream",
                               "vault:///abs", "vault://a//b", "vault://NUL.txt", "vault://COM1",
                               "vault://a.", "vault://a/", "vault://.shinkou-vfs-private"}) {
        const auto result = vfs.write_atomic(invalid, "x", 1);
        require(!result && result.error().code == ErrorCode::InvalidArgument, "VFS accepted an invalid path");
    }
    require(vfs.write_atomic("native://plain", "raw", 3));
    reject_junction(vfs, plain, encrypted);
    require(vfs.mount_directory("readonly", plain, true));
    require(!vfs.write_atomic("readonly://plain", "new", 3) && !vfs.remove("readonly://plain"),
            "read-only mount allowed mutation");
    require(vfs.open_read("READONLY://plain"));
    require(vfs.create_directories("native://empty-directory"));
    require(vfs.remove("native://empty-directory"));
    const auto longParent = "native://" + std::string(120, 'a');
    const auto longMiddle = longParent + "/" + std::string(120, 'b');
    const auto longLeaf = longMiddle + "/" + std::string(120, 'c');
    require(vfs.create_directories(longLeaf));
    require(vfs.write_atomic(longLeaf + "/file", "x", 1));
    require(vfs.open_read(longLeaf + "/file"));
    require(vfs.remove(longLeaf + "/file"));
    require(vfs.remove(longLeaf));
    require(vfs.remove(longMiddle));
    require(vfs.remove(longParent));
    require(vfs.write_atomic("vault://empty", nullptr, 0));
    auto empty = vfs.open_read("vault://empty");
    require(empty);
    require(empty->size() == 0 && *empty->read_at(0, nullptr, 0) == 0, "invalid empty file");

    std::vector<std::uint8_t> original(3 * 65536 + 17);
    for (std::size_t i = 0; i < original.size(); ++i)
        original[i] = static_cast<std::uint8_t>((i * 11) ^ (i >> 8));
    require(vfs.write_atomic(uri, original.data(), original.size()));
    auto opened = vfs.open_read(uri);
    require(opened);
    require(read_all(*opened) == original, "encrypted round trip changed the file");
    require(fs::file_size(diskFile) == original.size() + 64 + 4 * 16, "unexpected encrypted file layout");
    std::ifstream onDisk(diskFile, std::ios::binary);
    onDisk.seekg(64);
    std::array<std::uint8_t, 128> prefix{};
    onDisk.read(reinterpret_cast<char *>(prefix.data()), prefix.size());
    onDisk.close();
    require(!std::equal(prefix.begin(), prefix.end(), original.begin()), "payload was stored as plaintext");

    std::atomic<bool> rangesMatch{true};
    std::vector<std::thread> readers;
    for (std::size_t thread = 0; thread < 4; ++thread) {
        readers.emplace_back([&, thread] {
            std::array<std::uint8_t, 4179> range{};
            for (std::size_t sample = 0; sample < 40; ++sample) {
                const auto offset = (thread * 397 + sample * 7919) % original.size();
                const auto expected = (std::min)(range.size(), original.size() - offset);
                const auto count = opened->read_at(offset, range.data(), range.size());
                if (!count || *count != expected || !std::equal(range.begin(), range.begin() + expected,
                                                                original.begin() + offset))
                    rangesMatch = false;
            }
        });
    }
    for (auto &reader : readers) reader.join();
    require(rangesMatch, "concurrent range read returned wrong data");

    const auto failed = vfs.write_atomic(uri, original.size(), [&](std::uint64_t offset, void *buffer, std::size_t size) {
        if (offset) return Status{Error{ErrorCode::Cancelled, 0, "test cancellation"}};
        std::memcpy(buffer, original.data(), size);
        return Status{};
    });
    require(!failed && failed.error().code == ErrorCode::Cancelled, "aborted write reported success");
    require(std::distance(fs::directory_iterator(diskFile.parent_path()), fs::directory_iterator{}) == 1,
            "aborted write leaked its temporary file");
    auto afterAbort = vfs.open_read(uri);
    require(afterAbort);
    require(read_all(*afterAbort) == original, "aborted write altered the destination");
    auto wrong = *key;
    wrong.front() ^= 1;
    const auto wrongResult = vfs.mount_encrypted("wrong", encrypted, wrong);
    require(!wrongResult && wrongResult.error().code == ErrorCode::InvalidData, "wrong key was accepted");
    require(!vfs.mount_encrypted("mixed", plain, *key), "existing plaintext directory accepted as a new vault");
    require(vfs.mount_encrypted("vault-readonly", encrypted, *key, true));
    require(!vfs.create_directories("vault-readonly://blocked"), "read-only vault allowed mutation");

    const auto listing = vfs.list(u8"vault://数据/cache", 1);
    require(listing);
    require(listing->size() == 1 && listing->front().name == "item.bin" && !listing->front().directory,
            "encrypted directory listing is wrong");
    require(!vfs.list(u8"vault://数据/cache", 0), "listing budget was ignored");
    require(vfs.write_atomic(uri, "new", 3));
    require(read_all(*opened) == original, "open reader lost its original file version");
    require(vfs.rename(uri, u8"vault://数据/cache/moved.bin"));
    require(!vfs.open_read(uri), "old name still exists after rename");
    require(vfs.unmount("vault"));
    require(read_all(*opened) == original, "unmount invalidated an existing reader");
    require(vfs.mount_encrypted("vault", encrypted, *key));

    const auto moved = encrypted / fs::u8path(u8"数据/cache/moved.bin");
    flip_byte(moved, 48);
    auto badHeader = vfs.open_read(u8"vault://数据/cache/moved.bin");
    require(!badHeader && badHeader.error().code == ErrorCode::InvalidData, "altered header was accepted");
    flip_byte(moved, 48);
    flip_byte(moved, 64);
    auto badPayload = vfs.open_read(u8"vault://数据/cache/moved.bin");
    require(badPayload);
    std::array<char, 3> out{'x', 'x', 'x'};
    const auto read = badPayload->read_at(0, out.data(), out.size());
    require(!read && read.error().code == ErrorCode::InvalidData && out == std::array<char, 3>{},
            "altered payload returned unverified data");
}

void benchmark(VirtualFileSystem &vfs) {
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t Size = 128u << 20;
    std::vector<std::uint8_t> source(1u << 20, 0x5a);
    std::vector<std::uint8_t> destination(1u << 20);
    for (const auto uri : {"native://benchmark.bin", "vault://benchmark.bin"}) {
        const auto startWrite = Clock::now();
        require(vfs.write_atomic(uri, Size, [&](std::uint64_t, void *buffer, std::size_t size) {
            std::memcpy(buffer, source.data(), size);
            return Status{};
        }));
        const auto writeTime = std::chrono::duration<double>(Clock::now() - startWrite).count();
        const auto file = vfs.open_read(uri);
        require(file);
        const auto startRead = Clock::now();
        for (std::size_t offset = 0; offset < Size; offset += destination.size())
            require(file->read_at(offset, destination.data(), destination.size()));
        const auto readTime = std::chrono::duration<double>(Clock::now() - startRead).count();
        std::mt19937_64 random(42);
        std::uniform_int_distribution<std::uint64_t> offset(0, Size - 4096);
        const auto startRandom = Clock::now();
        for (std::uint64_t i = 0; i < 5000; ++i)
            require(file->read_at(offset(random), destination.data(), 4096));
        const auto randomTime = std::chrono::duration<double>(Clock::now() - startRandom).count();
        std::cout << uri << " sequential write " << 128 / writeTime << " MiB/s, cached sequential read "
                  << 128 / readTime << " MiB/s, cached random 4 KiB " << 5000 / randomTime << " reads/s\n";
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc > 1 && std::string_view(argv[1]) == "--dpapi") {
            dpapi_contracts();
            std::cout << "Windows VFS user DPAPI contracts passed\n";
            return 0;
        }
        TestDirectory test;
        const auto native = test.path / "native";
        const auto encrypted = test.path / "encrypted";
        fs::create_directories(native);
        fs::create_directories(encrypted);
        VirtualFileSystem vfs;
        contracts(vfs, native, encrypted);
        format_contracts(vfs, test.path);
        if (argc > 1 && std::string_view(argv[1]) == "--benchmark") benchmark(vfs);
        std::cout << "Windows VFS contracts passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
