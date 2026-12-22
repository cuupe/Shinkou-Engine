#include "shinkou/assets/AssetPack.h"
#include "shinkou/core/Path.h"

#include <iostream>
#include <limits>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using shinkou::assets::AssetPack;
using shinkou::core::Error;
using shinkou::core::ErrorCode;
using shinkou::core::Result;
using shinkou::core::Status;
using shinkou::core::path_to_utf8;
using shinkou::platform::VfsCompression;
using shinkou::platform::VirtualFileSystem;

Result<std::string> mount_file(VirtualFileSystem &files, const fs::path &path, bool readOnly) {
    std::error_code error;
    const auto absolute = fs::absolute(path, error);
    if (error || absolute.filename().empty()) return Error{ErrorCode::InvalidArgument, 0, "invalid pack file path"};
    if (auto status = files.mount_directory("archive", absolute.parent_path(), readOnly); !status)
        return status.error();
    return "archive://" + path_to_utf8(absolute.filename());
}

Status pack(VirtualFileSystem &files, const fs::path &source, const fs::path &destination,
            VfsCompression compression) {
    std::error_code error;
    const auto relative = fs::relative(destination, source, error);
    if (error || relative.empty() || *relative.begin() != fs::path(L"..")) {
        // Different Windows volumes have no relative path and are separate.
        const auto sourceRoot = fs::absolute(source, error).root_name();
        if (error) return Error{ErrorCode::InvalidArgument, 0, "invalid pack source directory"};
        const auto destinationRoot = fs::absolute(destination, error).root_name();
        if (error || sourceRoot.empty() || destinationRoot.empty() ||
            _wcsicmp(sourceRoot.c_str(), destinationRoot.c_str()) == 0)
            return Error{ErrorCode::InvalidArgument, 0, "choose a pack path outside the source directory"};
    }
    if (auto status = files.mount_directory("source", source, true); !status) return status;
    auto output = mount_file(files, destination, false);
    if (!output) return output.error();
    if (auto status = AssetPack::build(files, "source://", *output, compression); !status) return status;
    auto package = AssetPack::open(files, *output);
    if (!package) return package.error();
    std::cout << (*package)->entries().size() << " assets, " << (*package)->stored_size() << " bytes on disk\n";
    return {};
}

Status inspect(VirtualFileSystem &files, std::wstring_view mode, const fs::path &path,
               const fs::path &destination) {
    auto uri = mount_file(files, path, true);
    if (!uri) return uri.error();
    auto package = AssetPack::open(files, *uri);
    if (!package) return package.error();
    if (mode == L"list") {
        for (const auto &entry : (*package)->entries())
            std::cout << entry.size << '\t' << entry.path << '\n';
        return {};
    }
    if (mode == L"verify") {
        if (auto status = (*package)->verify(); !status) return status;
        std::cout << "Verified " << (*package)->entries().size() << " assets\n";
        return {};
    }
    std::error_code error;
    fs::create_directories(destination, error);
    if (error) return Error{ErrorCode::IoError, error.value(), "could not create extraction directory"};
    if (auto status = files.mount_directory("output", destination); !status) return status;
    return (*package)->extract(files, "output://");
}

int usage() {
    std::cerr << "shinkou_asset_pack_tool pack <source-dir> <output-pack> [fast|balanced|store]\n"
                 "shinkou_asset_pack_tool list <pack>\n"
                 "shinkou_asset_pack_tool verify <pack>\n"
                 "shinkou_asset_pack_tool extract <pack> <empty-output-dir>\n";
    return 2;
}
} // namespace

int wmain(int argc, wchar_t **argv) {
    if (argc < 3) return usage();
    try {
        VirtualFileSystem files;
        const std::wstring_view mode = argv[1];
        Status status;
        if (mode == L"pack" && (argc == 4 || argc == 5)) {
            const std::wstring_view profile = argc == 5 ? argv[4] : L"fast";
            if (profile != L"fast" && profile != L"balanced" && profile != L"store") return usage();
            const auto compression = profile == L"store" ? VfsCompression::Store :
                profile == L"balanced" ? VfsCompression::Balanced : VfsCompression::Fast;
            status = pack(files, argv[2], argv[3], compression);
        } else if (((mode == L"list" || mode == L"verify") && argc == 3) ||
                   (mode == L"extract" && argc == 4)) {
            status = inspect(files, mode, argv[2], argc == 4 ? fs::path(argv[3]) : fs::path{});
        } else {
            return usage();
        }
        if (status) return 0;
        std::cerr << status.error().describe() << '\n';
    } catch (const std::exception &exception) {
        std::cerr << exception.what() << '\n';
    }
    return 1;
}
