#pragma once

#include <memory>
#include <utility>

namespace shinkou::ecs {

// Shared immutable runtime data. Construct the object as const and never accept
// a mutable shared_ptr alias. T should own its contents (no borrowed pointers).
template <class T> class BlobAsset {
  public:
    template <class... Args> static BlobAsset create(Args &&...args) {
        BlobAsset blob;
        blob.value_ = std::make_shared<const T>(std::forward<Args>(args)...);
        return blob;
    }

    explicit operator bool() const noexcept {
        return static_cast<bool>(value_);
    }
    const T *get() const noexcept {
        return value_.get();
    }
    const T &operator*() const noexcept {
        return *value_;
    }
    const T *operator->() const noexcept {
        return get();
    }
    void reset() noexcept {
        value_.reset();
    }

  private:
    std::shared_ptr<const T> value_;
};

} // namespace shinkou::ecs
