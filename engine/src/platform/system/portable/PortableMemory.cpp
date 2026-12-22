// Reserve whole OS pages in both backends. Heap allocations cannot safely
// be decommitted or returned to the allocator while still protected.

#include "PortableBackend.h"
#include "PortableCommon.h"

#if defined(SHINKOU_PLATFORM_WINDOWS)
#include "../windows/WindowsBackend.h"
#else
#include "MemoryCommon.h"
#include <unistd.h>
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace shinkou::platform::detail {
#if !defined(SHINKOU_PLATFORM_WINDOWS)
namespace {

class PortableReservedRegion final : public IReservedRegion {
  public:
    PortableReservedRegion(std::size_t bytes, MemoryFlags flags) {
        // LargePages is a hint. Use standard pages when no huge-page pool is supported.
        page_ = portable_page_size();
        size_ = round_up_to_page(bytes, page_);
        if (!size_ || !valid_memory_flags(flags)) {
            error_ = make_error(ErrorCode::InvalidArgument, 0, "invalid reservation size or flags");
            return;
        }
        const bool commit = (static_cast<std::uint32_t>(flags) &
                             static_cast<std::uint32_t>(MemoryFlags::CommitOnReserve)) != 0;
        if (commit && !committed_.prepare()) {
            error_ = make_error(ErrorCode::OutOfMemory, 0, "cannot track committed pages");
            return;
        }
        const int protection = commit ? (PROT_READ | PROT_WRITE) : PROT_NONE;
        void *region = mmap(nullptr, size_, protection, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (region == MAP_FAILED) {
            error_ = portable_last_error(ErrorCode::OutOfMemory, "mmap(reserve)");
            return;
        }
        base_ = region;
        if (commit)
            committed_.commit(0, size_, size_);
    }

    ~PortableReservedRegion() override {
        (void)release();
    }

    bool valid() const noexcept {
        return base_ != nullptr;
    }

    const SystemError &error() const noexcept {
        return error_;
    }

    void *address() noexcept override {
        return base_;
    }

    std::size_t size() const noexcept override {
        return size_;
    }

    std::size_t committed_size() const noexcept override {
        return committed_.size();
    }

    bool uses_large_pages() const noexcept override {
        return false;
    }

    Status commit(std::size_t offset, std::size_t bytes) override {
        if (base_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "region was not reserved");
        if (!in_range(offset, bytes))
            return make_error(ErrorCode::OutOfRange, 0, "commit range is outside the reservation");
        if (offset % page_ != 0)
            return make_error(ErrorCode::InvalidArgument, 0, "commit offset is not page aligned");
        const std::size_t length = round_up_to_page(bytes, page_);
        if (!committed_.prepare())
            return make_error(ErrorCode::OutOfMemory, 0, "cannot track committed pages");
        if (mprotect(static_cast<std::uint8_t *>(base_) + offset, length, PROT_READ | PROT_WRITE) !=
            0)
            return portable_last_error(ErrorCode::OutOfMemory, "mprotect(commit)");
        committed_.commit(offset, offset + length, size_);
        return Status{};
    }

    Status decommit(std::size_t offset, std::size_t bytes) override {
        if (base_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "region was not reserved");
        if (!in_range(offset, bytes))
            return make_error(ErrorCode::OutOfRange, 0,
                              "decommit range is outside the reservation");
        if (offset % page_ != 0)
            return make_error(ErrorCode::InvalidArgument, 0, "decommit offset is not page aligned");
        const std::size_t length = round_up_to_page(bytes, page_);
        auto *address = static_cast<std::uint8_t *>(base_) + offset;
        if (!committed_.prepare_decommit(offset, offset + length))
            return make_error(ErrorCode::OutOfMemory, 0, "cannot track committed pages");
        if (mprotect(address, length, PROT_NONE) != 0)
            return portable_last_error(ErrorCode::SystemFailure, "mprotect(decommit)");
#if defined(MADV_DONTNEED)
        (void)madvise(address, length, MADV_DONTNEED);
#elif defined(MADV_FREE)
        (void)madvise(address, length, MADV_FREE);
#endif
        committed_.decommit(offset, offset + length);
        return Status{};
    }

    Status protect(std::size_t offset, std::size_t bytes, MemoryProtection protection) override {
        if (base_ == nullptr)
            return make_error(ErrorCode::InvalidArgument, 0, "region was not reserved");
        if (!in_range(offset, bytes))
            return make_error(ErrorCode::OutOfRange, 0, "protect range is outside the reservation");
        if (offset % page_ != 0)
            return make_error(ErrorCode::InvalidArgument, 0, "protect offset is not page aligned");
        if (!valid_memory_protection(protection))
            return make_error(ErrorCode::InvalidArgument, 0, "invalid memory protection");
        const std::size_t length = round_up_to_page(bytes, page_);
        if (!committed_.contains(offset, offset + length))
            return make_error(ErrorCode::InvalidArgument, 0, "protect requires committed pages");
        if (mprotect(static_cast<std::uint8_t *>(base_) + offset, length,
                     mmap_protection(protection)) != 0)
            return portable_last_error(ErrorCode::AccessDenied, "mprotect(protect)");
        return Status{};
    }

    Status lock(std::size_t offset, std::size_t bytes) override {
        if (base_ == nullptr || !in_range(offset, bytes))
            return make_error(ErrorCode::OutOfRange, 0, "lock range is outside the reservation");
        if (!committed_.contains(offset, offset + bytes))
            return make_error(ErrorCode::InvalidArgument, 0, "lock requires committed pages");
        if (mlock(static_cast<std::uint8_t *>(base_) + offset, bytes) != 0)
            return portable_last_error(ErrorCode::AccessDenied, "mlock");
        return Status{};
    }

    Status unlock(std::size_t offset, std::size_t bytes) override {
        if (base_ == nullptr || !in_range(offset, bytes))
            return make_error(ErrorCode::OutOfRange, 0, "unlock range is outside the reservation");
        if (munlock(static_cast<std::uint8_t *>(base_) + offset, bytes) != 0)
            return portable_last_error(ErrorCode::AccessDenied, "munlock");
        return Status{};
    }

    Status flush_instruction_cache(std::size_t offset, std::size_t bytes) override {
        if (base_ == nullptr || !in_range(offset, bytes))
            return make_error(ErrorCode::OutOfRange, 0,
                              "instruction-cache range is outside the reservation");
#if defined(__GNUC__) || defined(__clang__)
        auto *start = static_cast<char *>(base_) + offset;
        __builtin___clear_cache(start, start + bytes);
#else
        (void)offset;
        (void)bytes;
#endif
        return Status{};
    }

    Status release() override {
        if (base_ == nullptr)
            return Status{};
        if (munmap(base_, size_) != 0)
            return portable_last_error(ErrorCode::SystemFailure, "munmap");
        base_ = nullptr;
        size_ = 0;
        committed_ = {};
        return Status{};
    }

    void *native_handle() noexcept override {
        return base_;
    }

  private:
    bool in_range(std::size_t offset, std::size_t bytes) const noexcept {
        return bytes != 0 && offset <= size_ && bytes <= size_ - offset;
    }

    void *base_{nullptr};
    std::size_t size_{0};
    CommittedRanges committed_;
    std::size_t page_{4096};
    SystemError error_;
};

} // namespace
#endif

Result<std::unique_ptr<IReservedRegion>> make_portable_reserved_region(std::size_t bytes,
                                                                       MemoryFlags flags) {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    return make_windows_reserved_region(bytes, flags);
#else
    auto region = std::make_unique<PortableReservedRegion>(bytes, flags);
    if (!region->valid())
        return region->error();
    return std::unique_ptr<IReservedRegion>(std::move(region));
#endif
}

} // namespace shinkou::platform::detail
