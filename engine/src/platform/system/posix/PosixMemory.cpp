// POSIX kernel virtual memory: mmap reservations, file mappings and named
// shared memory (shm_open).

#include "PosixConfig.h"

#include "PosixBackend.h"
#include "PosixCommon.h"
#include "../portable/MemoryCommon.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace shinkou::platform::detail {
namespace {

bool writable(MemoryProtection protection) {
    return (static_cast<std::uint32_t>(protection) &
            static_cast<std::uint32_t>(MemoryProtection::Write)) != 0;
}

class PosixMappedRegion final : public IMappedRegion {
  public:
    PosixMappedRegion(void *data, std::size_t size, bool writable, bool owns_shared_name,
                      std::string shared_name)
        : data_(data), size_(size), writable_(writable), owns_shared_name_(owns_shared_name),
          shared_name_(std::move(shared_name)) {
    }

    ~PosixMappedRegion() override {
        if (data_ != nullptr)
            (void)munmap(data_, size_);
        if (owns_shared_name_ && !shared_name_.empty())
            (void)shm_unlink(shared_name_.c_str());
    }

    void *data() noexcept override {
        return data_;
    }

    std::size_t size() const noexcept override {
        return size_;
    }

    bool writable() const noexcept override {
        return writable_;
    }

    Status flush() override {
        if (data_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "mapping is not active");
        if (msync(data_, size_, MS_SYNC) != 0)
            return posix_last_error(ErrorCode::IoError, "msync");
        return Status{};
    }

    void *native_handle() noexcept override {
        return data_;
    }

  private:
    void *data_{nullptr};
    std::size_t size_{0};
    bool writable_{false};
    bool owns_shared_name_{false};
    std::string shared_name_;
};

} // namespace

Result<std::unique_ptr<IMappedRegion>> make_posix_file_mapping(const std::string &path,
                                                               std::size_t offset,
                                                               std::size_t bytes,
                                                               MemoryProtection protection) {
    if (path.empty() || path.find('\0') != std::string::npos)
        return make_error(ErrorCode::InvalidArgument, 0, "mapping path is invalid");
    if (!valid_memory_protection(protection))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid mapping protection");
    const std::size_t page = posix_page_size();
    if (offset % page != 0)
        return make_error(ErrorCode::InvalidArgument, 0,
                          "mapping offset must be a multiple of the page size");

    const bool write = writable(protection);
    const int descriptor = open(path.c_str(), write ? O_RDWR : O_RDONLY);
    if (descriptor < 0)
        return posix_last_error(ErrorCode::IoError, "open");

    struct stat status{};
    if (fstat(descriptor, &status) != 0) {
        const SystemError error = posix_last_error(ErrorCode::IoError, "fstat");
        close(descriptor);
        return error;
    }
    const std::uint64_t file_size =
        status.st_size > 0 ? static_cast<std::uint64_t>(status.st_size) : 0;
    if (static_cast<std::uint64_t>(offset) >= file_size) {
        close(descriptor);
        return make_error(ErrorCode::OutOfRange, 0, "mapping offset is past the end of the file");
    }
    const std::uint64_t available = file_size - static_cast<std::uint64_t>(offset);
    const std::uint64_t requested =
        bytes == 0 ? available : std::min<std::uint64_t>(bytes, available);
    if (requested > (std::numeric_limits<std::size_t>::max)()) {
        close(descriptor);
        return make_error(ErrorCode::OutOfRange, 0, "mapping exceeds the address space");
    }

    void *data = mmap(nullptr, static_cast<std::size_t>(requested), mmap_protection(protection),
                      MAP_SHARED, descriptor, static_cast<off_t>(offset));
    const int mapping_error = errno;
    close(descriptor);
    if (data == MAP_FAILED)
        return posix_error(mapping_error, ErrorCode::IoError, "mmap(file)");
    return std::unique_ptr<IMappedRegion>(new PosixMappedRegion(
        data, static_cast<std::size_t>(requested), write, false, std::string{}));
}

Result<std::unique_ptr<IMappedRegion>> make_posix_shared_memory(const std::string &name,
                                                                std::size_t bytes,
                                                                MemoryProtection protection,
                                                                bool create) {
    if (name.size() < 2 || name.find('\0') != std::string::npos)
        return make_error(ErrorCode::InvalidArgument, 0, "shared memory name is invalid");
    if (!valid_memory_protection(protection))
        return make_error(ErrorCode::InvalidArgument, 0, "invalid mapping protection");
    if (name.front() != '/')
        return make_error(ErrorCode::InvalidArgument, 0,
                          "POSIX shared memory names must start with '/'");
    if (name.find('/', 1) != std::string::npos)
        return make_error(ErrorCode::InvalidArgument, 0,
                          "POSIX shared memory names must not contain a second '/'");
    if (bytes == 0)
        return make_error(ErrorCode::InvalidArgument, 0, "shared memory size is zero");
    if (bytes > static_cast<std::uint64_t>((std::numeric_limits<off_t>::max)()))
        return make_error(ErrorCode::OutOfRange, 0, "shared memory size exceeds off_t");

    const bool write = writable(protection);
    const int flags = create ? (O_CREAT | O_EXCL | O_RDWR) : (write ? O_RDWR : O_RDONLY);
    const int descriptor = shm_open(name.c_str(), flags, 0600);
    if (descriptor < 0) {
        const int code = errno;
        if (create && code == EEXIST)
            return make_error(ErrorCode::AlreadyExists, code,
                              "shared memory name is already in use");
        return posix_error(code, create ? ErrorCode::SystemFailure : ErrorCode::NotFound,
                           "shm_open");
    }

    if (create) {
        if (ftruncate(descriptor, static_cast<off_t>(bytes)) != 0) {
            const SystemError error = posix_last_error(ErrorCode::SystemFailure, "ftruncate");
            close(descriptor);
            (void)shm_unlink(name.c_str());
            return error;
        }
    } else {
        struct stat status{};
        if (fstat(descriptor, &status) != 0) {
            const SystemError error = posix_last_error(ErrorCode::IoError, "fstat(shared)");
            close(descriptor);
            return error;
        }
        if (status.st_size <= 0 || static_cast<std::uint64_t>(status.st_size) < bytes) {
            close(descriptor);
            return make_error(ErrorCode::OutOfRange, 0,
                              "requested size exceeds the shared memory segment");
        }
    }

    void *data = mmap(nullptr, bytes, mmap_protection(protection), MAP_SHARED, descriptor, 0);
    const int mapping_error = errno;
    close(descriptor);
    if (data == MAP_FAILED) {
        if (create)
            (void)shm_unlink(name.c_str());
        return posix_error(mapping_error, ErrorCode::IoError, "mmap(shared)");
    }
    return std::unique_ptr<IMappedRegion>(
        new PosixMappedRegion(data, bytes, write, create, create ? name : std::string{}));
}

// ---------------------------------------------------------------------------
// PosixSystem memory entry points
// ---------------------------------------------------------------------------
Result<std::unique_ptr<IReservedRegion>> PosixSystem::reserve_memory(std::size_t bytes,
                                                                     MemoryFlags flags) {
    return make_portable_reserved_region(bytes, flags);
}

Result<std::unique_ptr<IMappedRegion>> PosixSystem::map_file(const std::string &path,
                                                             std::size_t offset, std::size_t bytes,
                                                             MemoryProtection protection) {
    return make_posix_file_mapping(path, offset, bytes, protection);
}

Result<std::unique_ptr<IMappedRegion>>
PosixSystem::create_shared_memory(const std::string &name, std::size_t bytes,
                                  MemoryProtection protection) {
    return make_posix_shared_memory(name, bytes, protection, true);
}

Result<std::unique_ptr<IMappedRegion>>
PosixSystem::open_shared_memory(const std::string &name, std::size_t bytes,
                                MemoryProtection protection) {
    return make_posix_shared_memory(name, bytes, protection, false);
}

} // namespace shinkou::platform::detail
