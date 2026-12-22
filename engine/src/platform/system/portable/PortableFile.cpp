// Portable files, directories and polling directory watcher built on
// std::filesystem plus the C stdio API.

#include "PortableBackend.h"

#include "PortableCommon.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(SHINKOU_PLATFORM_WINDOWS)
#include "../windows/WindowsBackend.h"
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace shinkou::platform::detail {
namespace {

namespace fs = std::filesystem;

bool invalid_path(std::string_view path) {
    return path.empty() || path.find('\0') != std::string_view::npos;
}

fs::path to_path(std::string_view text) {
    return portable_path_from_utf8(text);
}

void fill_native_metadata(const fs::path &path, FileInfo &info) {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.native().c_str(), GetFileExInfoStandard, &data))
        return;
    info.is_read_only = (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    info.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    info.created_nanoseconds = unix_nanoseconds_from_filetime(data.ftCreationTime);
    info.modified_nanoseconds = unix_nanoseconds_from_filetime(data.ftLastWriteTime);
    info.accessed_nanoseconds = unix_nanoseconds_from_filetime(data.ftLastAccessTime);
#else
    struct stat status{};
    if (stat(path.c_str(), &status) != 0)
        return;
    info.is_read_only = (status.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)) == 0;
    if (S_ISREG(status.st_mode))
        info.size = static_cast<std::uint64_t>(status.st_size);
#if defined(SHINKOU_PLATFORM_APPLE)
    const auto &modified = status.st_mtimespec;
    const auto &accessed = status.st_atimespec;
#else
    const auto &modified = status.st_mtim;
    const auto &accessed = status.st_atim;
#endif
    info.modified_nanoseconds =
        static_cast<std::int64_t>(modified.tv_sec) * kNanosecondsPerSecond + modified.tv_nsec;
    info.accessed_nanoseconds =
        static_cast<std::int64_t>(accessed.tv_sec) * kNanosecondsPerSecond + accessed.tv_nsec;
#if defined(SHINKOU_PLATFORM_APPLE)
    info.created_nanoseconds =
        static_cast<std::int64_t>(status.st_birthtimespec.tv_sec) * kNanosecondsPerSecond +
        status.st_birthtimespec.tv_nsec;
#endif
#endif
}

void fill_file_info(const fs::path &path, FileInfo &info) {
    info = {};
    info.path = portable_path_to_utf8(path);
    info.name = portable_path_to_utf8(path.filename());
    std::error_code error;
    const fs::file_status status = fs::symlink_status(path, error);
    if (!error) {
        info.is_directory = fs::is_directory(status);
        info.is_symlink = fs::is_symlink(status);
    }
    fill_native_metadata(path, info);
}

} // namespace

// ---------------------------------------------------------------------------
// File stream
// ---------------------------------------------------------------------------
#if !defined(SHINKOU_PLATFORM_WINDOWS)
class PortableFileStream final : public IFileStream {
  public:
    PortableFileStream(const std::string &path, const OpenOptions &options)
        : mode_(options.mode), write_through_(options.write_through) {
        if (invalid_path(path)) {
            error_ = make_error(ErrorCode::InvalidArgument, 0, "invalid file path");
            return;
        }
        // fopen cannot express write-only access without creating or truncating.
        // Let open select the flags in a single operation, then wrap the descriptor.
        int flags = O_RDONLY;
        const char *mode = "rb";
        switch (mode_) {
        case OpenMode::Read:
            break;
        case OpenMode::Write:
            flags = O_WRONLY;
            mode = "wb";
            break;
        case OpenMode::ReadWrite:
            flags = O_RDWR;
            mode = "r+b";
            break;
        case OpenMode::Append:
            flags = O_WRONLY | O_APPEND;
            mode = "ab";
            break;
        }
        if (mode_ != OpenMode::Read) {
            if (options.create_if_missing)
                flags |= O_CREAT;
            if (options.truncate)
                flags |= O_TRUNC;
        }
#if defined(O_CLOEXEC)
        flags |= O_CLOEXEC;
#endif
        const int descriptor = ::open(path.c_str(), flags, 0666);
        if (descriptor < 0) {
            error_ = portable_error({errno, std::generic_category()}, ErrorCode::IoError, "open");
            return;
        }
        struct stat status{};
        if (::fstat(descriptor, &status) != 0 || S_ISDIR(status.st_mode)) {
            error_ = S_ISDIR(status.st_mode)
                         ? make_error(ErrorCode::TypeMismatch, 0, "path is a directory")
                         : portable_last_error(ErrorCode::IoError, "fstat");
            ::close(descriptor);
            return;
        }
        file_ = ::fdopen(descriptor, mode);
        if (file_ == nullptr) {
            error_ = portable_last_error(ErrorCode::IoError, "fdopen");
            ::close(descriptor);
            return;
        }
        if (mode_ == OpenMode::Append && !portable_fseek(file_, 0, SEEK_END)) {
            error_ = portable_last_error(ErrorCode::IoError, "fseek(append)");
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    ~PortableFileStream() override {
        if (file_ != nullptr)
            std::fclose(file_);
    }

    bool valid() const noexcept {
        return file_ != nullptr;
    }

    const SystemError &error() const noexcept {
        return error_;
    }

    Result<std::size_t> read(void *buffer, std::size_t bytes) override {
        if (file_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "file is not open");
        if (bytes == 0)
            return static_cast<std::size_t>(0);
        if (buffer == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "null read buffer");
        if (mode_ == OpenMode::Write || mode_ == OpenMode::Append)
            return make_error(ErrorCode::AccessDenied, 0, "file is not readable");
        if (last_write_ && std::fflush(file_) != 0)
            return portable_last_error(ErrorCode::IoError, "fflush");
        last_write_ = false;
        const std::size_t read = std::fread(buffer, 1, bytes, file_);
        if (read < bytes && std::ferror(file_) != 0)
            return portable_last_error(ErrorCode::IoError, "fread");
        return read;
    }

    Result<std::size_t> write(const void *buffer, std::size_t bytes) override {
        if (file_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "file is not open");
        if (bytes == 0)
            return static_cast<std::size_t>(0);
        if (buffer == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "null write buffer");
        if (mode_ == OpenMode::Read)
            return make_error(ErrorCode::AccessDenied, 0, "file is not writable");
        // A stdio update stream needs a positioning operation between input
        // and output so unread buffered data does not move the write offset.
        if (mode_ == OpenMode::ReadWrite && !last_write_ && !portable_fseek(file_, 0, SEEK_CUR))
            return portable_last_error(ErrorCode::IoError, "fseek");
        last_write_ = true;
        const std::size_t written = std::fwrite(buffer, 1, bytes, file_);
        if (written < bytes && std::ferror(file_) != 0)
            return portable_last_error(ErrorCode::IoError, "fwrite");
        if ((write_through_ || mode_ == OpenMode::Append) && std::fflush(file_) != 0)
            return portable_last_error(ErrorCode::IoError, "fflush");
        if (write_through_ && ::fsync(fileno(file_)) != 0)
            return portable_last_error(ErrorCode::IoError, "write_through");
        return written;
    }

    Status write_all(const void *buffer, std::size_t bytes) override {
        const auto *pointer = static_cast<const std::uint8_t *>(buffer);
        std::size_t remaining = bytes;
        while (remaining > 0) {
            const auto result = write(pointer, remaining);
            if (!result.ok())
                return result.error();
            if (result.value() == 0)
                return make_error(ErrorCode::IoError, 0, "write made no progress");
            pointer += result.value();
            remaining -= result.value();
        }
        return Status{};
    }

    std::uint64_t size() const override {
        if (file_ == nullptr || (last_write_ && std::fflush(file_) != 0))
            return 0;
        struct stat status{};
        return ::fstat(fileno(file_), &status) == 0 && status.st_size >= 0
                   ? static_cast<std::uint64_t>(status.st_size)
                   : 0;
    }

    std::uint64_t position() const override {
        if (file_ == nullptr)
            return 0;
        const std::int64_t position = portable_ftell(file_);
        return position < 0 ? 0 : static_cast<std::uint64_t>(position);
    }

    Status seek(std::int64_t offset, SeekOrigin origin) override {
        if (file_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "file is not open");
        if (static_cast<std::int64_t>(static_cast<off_t>(offset)) != offset)
            return make_error(ErrorCode::InvalidArgument, 0, "seek offset out of range");
        int native = SEEK_SET;
        switch (origin) {
        case SeekOrigin::Begin:
            native = SEEK_SET;
            break;
        case SeekOrigin::Current:
            native = SEEK_CUR;
            break;
        case SeekOrigin::End:
            native = SEEK_END;
            break;
        }
        if (!portable_fseek(file_, offset, native))
            return portable_last_error(ErrorCode::IoError, "fseek");
        return Status{};
    }

    Status flush() override {
        if (file_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "file is not open");
        if (last_write_ && std::fflush(file_) != 0)
            return portable_last_error(ErrorCode::IoError, "fflush");
        return Status{};
    }

    Status truncate(std::uint64_t size) override {
        if (file_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "file is not open");
        if (mode_ == OpenMode::Read)
            return make_error(ErrorCode::AccessDenied, 0, "file is not writable");
        if (size > INT64_MAX || static_cast<std::uint64_t>(static_cast<off_t>(size)) != size)
            return make_error(ErrorCode::InvalidArgument, 0, "file size out of range");
        // POSIX fflush also discards prefetched input on seekable streams.
        if (std::fflush(file_) != 0)
            return portable_last_error(ErrorCode::IoError, "fflush(truncate)");
        if (!portable_truncate(file_, static_cast<std::int64_t>(size)))
            return portable_last_error(ErrorCode::IoError, "truncate");
        return Status{};
    }

    void *native_handle() noexcept override {
        return file_;
    }

  private:
    OpenMode mode_;
    bool write_through_;
    bool last_write_{false};
    std::FILE *file_{nullptr};
    SystemError error_;
};
#endif

// ---------------------------------------------------------------------------
// Directory iterator
// ---------------------------------------------------------------------------
class PortableDirectoryIterator final : public IDirectoryIterator {
  public:
    explicit PortableDirectoryIterator(const std::string &path) {
        if (invalid_path(path)) {
            error_ = make_error(ErrorCode::InvalidArgument, 0, "invalid directory path");
            return;
        }
        std::error_code error;
        const fs::path native = to_path(path);
        if (!fs::is_directory(native, error)) {
            error_ = error ? portable_error(error, ErrorCode::IoError, "directory_iterator")
                           : make_error(ErrorCode::TypeMismatch, 0, "path is not a directory");
            return;
        }
        iterator_ = fs::directory_iterator(native, error);
        if (error) {
            error_ = portable_error(error, ErrorCode::IoError, "directory_iterator");
            return;
        }
        valid_ = true;
    }

    bool next(FileInfo &entry, SystemError &error) override {
        error = {};
        if (!valid_) {
            error = error_;
            return false;
        }
        if (iterator_ == fs::directory_iterator{})
            return false;
        std::error_code code;
        fill_file_info(iterator_->path(), entry);
        iterator_.increment(code);
        if (code) {
            error_ = portable_error(code, ErrorCode::IoError, "directory_iterator::increment");
            valid_ = false;
        }
        return true;
    }

  private:
    fs::directory_iterator iterator_;
    bool valid_{false};
    SystemError error_;
};

// ---------------------------------------------------------------------------
// Polling directory watcher
// ---------------------------------------------------------------------------
namespace {

struct WatchedEntry {
    std::uint64_t size{0};
    std::int64_t modified{0};
    bool is_directory{false};

    bool operator==(const WatchedEntry &other) const noexcept {
        return size == other.size && modified == other.modified &&
               is_directory == other.is_directory;
    }
};

using Snapshot = std::map<std::string, WatchedEntry>;

Snapshot take_snapshot(const fs::path &root, bool recursive) {
    Snapshot snapshot;
    std::error_code error;
    const auto add_entry = [&snapshot, &error](const fs::directory_entry &entry) {
        WatchedEntry value;
        value.is_directory = entry.is_directory(error);
        const std::uintmax_t size = entry.file_size(error);
        value.size = error ? 0 : static_cast<std::uint64_t>(size);
        error.clear();
        const auto time = entry.last_write_time(error);
        value.modified =
            error ? 0
                  : static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  time.time_since_epoch())
                                                  .count());
        error.clear();
        snapshot[portable_path_to_utf8(entry.path())] = value;
    };

    if (recursive) {
        fs::recursive_directory_iterator iterator(
            root, fs::directory_options::skip_permission_denied, error);
        if (error)
            return snapshot;
        const fs::recursive_directory_iterator end;
        for (; iterator != end; iterator.increment(error)) {
            if (error)
                break;
            add_entry(*iterator);
        }
    } else {
        fs::directory_iterator iterator(root, error);
        if (error)
            return snapshot;
        const fs::directory_iterator end;
        for (; iterator != end; iterator.increment(error)) {
            if (error)
                break;
            add_entry(*iterator);
        }
    }
    return snapshot;
}

class PortableFileWatcher final : public IFileWatcher {
  public:
    PortableFileWatcher(const std::string &path, bool recursive)
        : root_(to_path(path)), recursive_(recursive) {
        std::error_code error;
        if (!fs::is_directory(root_, error)) {
            error_ = error ? portable_error(error, ErrorCode::IoError, "watch_directory")
                           : make_error(ErrorCode::NotFound, 0, "watch path is not a directory");
            return;
        }
        snapshot_ = take_snapshot(root_, recursive_);
        valid_ = true;
    }

    bool valid() const noexcept {
        return valid_;
    }

    const SystemError &error() const noexcept {
        return error_;
    }

    bool wait_for_change(Nanoseconds timeout) override {
        if (!valid_)
            return false;
        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            if (poll())
                return true;
            if (timeout == 0)
                return false;
            if (timeout > 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - start)
                                         .count();
                if (elapsed >= timeout)
                    return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
    }

    void drain(std::vector<FileChangeEvent> &events) override {
        events.insert(events.end(), std::make_move_iterator(pending_.begin()),
                      std::make_move_iterator(pending_.end()));
        pending_.clear();
    }

  private:
    bool poll() {
        Snapshot next = take_snapshot(root_, recursive_);
        std::vector<FileChangeEvent> changes;
        for (const auto &[path, value] : next) {
            const auto found = snapshot_.find(path);
            if (found == snapshot_.end()) {
                FileChangeEvent event;
                event.kind = FileChangeKind::Added;
                event.path = path;
                changes.push_back(std::move(event));
            } else if (!(found->second == value)) {
                FileChangeEvent event;
                event.kind = FileChangeKind::Modified;
                event.path = path;
                changes.push_back(std::move(event));
            }
        }
        for (const auto &[path, value] : snapshot_) {
            if (next.find(path) != next.end())
                continue;
            FileChangeEvent event;
            event.kind = FileChangeKind::Removed;
            event.path = path;
            changes.push_back(std::move(event));
        }
        snapshot_ = std::move(next);
        if (changes.empty())
            return false;
        pending_.insert(pending_.end(), std::make_move_iterator(changes.begin()),
                        std::make_move_iterator(changes.end()));
        return true;
    }

    fs::path root_;
    bool recursive_{false};
    bool valid_{false};
    Snapshot snapshot_;
    std::vector<FileChangeEvent> pending_;
    SystemError error_;
};

} // namespace

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------
Result<std::unique_ptr<IFileStream>> make_portable_file_stream(const std::string &path,
                                                               const OpenOptions &options) {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    // The CRT cannot express FILE_SHARE_DELETE or atomic append after seek.
    return make_windows_file_stream(path, options);
#else
    auto stream = std::make_unique<PortableFileStream>(path, options);
    if (!stream->valid())
        return stream->error();
    return std::unique_ptr<IFileStream>(std::move(stream));
#endif
}

Result<std::unique_ptr<IDirectoryIterator>>
make_portable_directory_iterator(const std::string &path) {
    return std::unique_ptr<IDirectoryIterator>(std::make_unique<PortableDirectoryIterator>(path));
}

Result<std::unique_ptr<IFileWatcher>> make_portable_file_watcher(const std::string &path,
                                                                 bool recursive) {
    if (invalid_path(path))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid watch path");
    auto watcher = std::make_unique<PortableFileWatcher>(path, recursive);
    if (!watcher->valid())
        return watcher->error();
    return std::unique_ptr<IFileWatcher>(std::move(watcher));
}

// ---------------------------------------------------------------------------
// PortableSystem filesystem entry points
// ---------------------------------------------------------------------------
Result<FileInfo> PortableSystem::stat(const std::string &path) {
    if (invalid_path(path))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid path");
    const fs::path native = to_path(path);
    std::error_code error;
    const fs::file_status status = fs::symlink_status(native, error);
    if (error)
        return portable_error(error, ErrorCode::IoError, "stat");
    if (status.type() == fs::file_type::not_found)
        return make_error(ErrorCode::NotFound, 0, "path does not exist");
    FileInfo info;
    fill_file_info(native, info);
    return info;
}

bool PortableSystem::exists(const std::string &path) {
    if (invalid_path(path))
        return false;
    std::error_code error;
    return fs::exists(to_path(path), error) && !error;
}

Status PortableSystem::create_directory(const std::string &path, bool recursive) {
    if (invalid_path(path))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid directory path");
    const fs::path native = to_path(path);
    std::error_code error;
    if (recursive) {
        fs::create_directories(native, error);
        if (error)
            return portable_error(error, ErrorCode::IoError, "create_directories");
        return Status{};
    }
    if (fs::exists(native, error)) {
        if (!error && fs::is_directory(native, error))
            return Status{};
        return make_error(ErrorCode::AlreadyExists, 0, "path exists and is not a directory");
    }
    fs::create_directory(native, error);
    if (error)
        return portable_error(error, ErrorCode::IoError, "create_directory");
    return Status{};
}

Status PortableSystem::remove_file(const std::string &path) {
    if (invalid_path(path))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid file path");
    const fs::path native = to_path(path);
    // Unlike filesystem::remove, these operations never delete a directory.
#if defined(SHINKOU_PLATFORM_WINDOWS)
    if (!DeleteFileW(native.c_str()))
        return win32_error(ErrorCode::IoError, "DeleteFileW");
#else
    if (::unlink(native.c_str()) != 0)
        return portable_error({errno, std::generic_category()}, ErrorCode::IoError, "unlink");
#endif
    return Status{};
}

Status PortableSystem::remove_directory(const std::string &path, bool recursive) {
    if (invalid_path(path))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid directory path");
    fs::path native = to_path(path);
    // A trailing separator on a directory link can force traversal of its target.
    if (!native.has_filename() && native.has_relative_path())
        native = native.parent_path();
    std::error_code error;
    if (!fs::is_directory(native, error)) {
        if (error)
            return portable_error(error, ErrorCode::IoError, "is_directory");
        return make_error(ErrorCode::TypeMismatch, 0, "path is not a directory");
    }
    if (recursive) {
        const std::uintmax_t removed = fs::remove_all(native, error);
        if (error)
            return portable_error(error, ErrorCode::IoError, "remove_all");
        if (removed == 0)
            return make_error(ErrorCode::NotFound, 0, "directory does not exist");
        return Status{};
    }
    if (!fs::remove(native, error)) {
        if (error)
            return portable_error(error, ErrorCode::IoError, "remove");
        return make_error(ErrorCode::NotFound, 0, "directory does not exist");
    }
    return Status{};
}

Status PortableSystem::rename(const std::string &from, const std::string &to) {
    if (invalid_path(from) || invalid_path(to))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid rename path");
    std::error_code error;
    fs::rename(to_path(from), to_path(to), error);
    if (error)
        return portable_error(error, ErrorCode::IoError, "rename");
    return Status{};
}

Status PortableSystem::copy_file(const std::string &from, const std::string &to, bool overwrite) {
    if (invalid_path(from) || invalid_path(to))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid copy path");
    std::error_code error;
    fs::copy_file(to_path(from), to_path(to),
                  overwrite ? fs::copy_options::overwrite_existing : fs::copy_options::none, error);
    if (error)
        return portable_error(error, ErrorCode::IoError, "copy_file");
    return Status{};
}

Status PortableSystem::set_current_directory(const std::string &path) {
    if (invalid_path(path))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid directory path");
    std::error_code error;
    fs::current_path(to_path(path), error);
    if (error)
        return portable_error(error, ErrorCode::IoError, "current_path");
    return Status{};
}

Result<std::string> PortableSystem::create_temp_file(const std::string &prefix) {
    std::error_code error;
    const fs::path directory = fs::temp_directory_path(error);
    if (error)
        return portable_error(error, ErrorCode::IoError, "temp_directory_path");

    std::string safe_prefix = prefix.empty() ? "shinkou" : prefix;
    for (char &character : safe_prefix) {
        const bool valid = (character >= 'a' && character <= 'z') ||
                           (character >= 'A' && character <= 'Z') ||
                           (character >= '0' && character <= '9') || character == '_';
        if (!valid)
            character = '_';
    }

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        const std::string name =
            safe_prefix + "_" + std::to_string(stamp) + "_" + std::to_string(attempt) + ".tmp";
        const fs::path candidate = directory / to_path(name);
#if defined(SHINKOU_PLATFORM_WINDOWS)
        HANDLE file = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            return portable_path_to_utf8(candidate);
        }
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS)
            return win32_error(code, ErrorCode::IoError, "CreateFileW(temp)");
#else
        const int descriptor = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (descriptor >= 0) {
            ::close(descriptor);
            return portable_path_to_utf8(candidate);
        }
        if (errno != EEXIST)
            return portable_error({errno, std::generic_category()}, ErrorCode::IoError, "open(temp)");
#endif
    }
    return make_error(ErrorCode::IoError, 0, "could not create a temporary file");
}

} // namespace shinkou::platform::detail
