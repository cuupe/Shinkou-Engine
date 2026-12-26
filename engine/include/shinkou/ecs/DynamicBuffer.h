#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <initializer_list>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace shinkou::ecs {

namespace detail {
template <class T>
inline constexpr bool can_inline_buffer =
    std::is_trivially_copyable_v<T> && std::is_nothrow_default_constructible_v<T> &&
    std::is_copy_assignable_v<T>;
} // namespace detail

// A per-entity contiguous list. Short lists of plain values stay in the chunk.
// Once spilled, clear() retains the allocation and moving the component transfers
// its ownership. Copying a component (e.g. recording a command) takes a snapshot.
template <class T, std::size_t InlineCapacity = detail::can_inline_buffer<T> ? 16 / sizeof(T) : 0>
class DynamicBuffer {
    static_assert(!std::is_same_v<T, bool>, "Use byte elements for contiguous boolean buffers");
    static_assert(InlineCapacity == 0 || detail::can_inline_buffer<T>,
                  "Use InlineCapacity = 0 for elements requiring lifetime management");

    struct Inline {
        std::array<T, InlineCapacity> values{};
        std::size_t size{};
    };
    using Heap = std::vector<T>;
    using Storage = std::conditional_t<InlineCapacity == 0, Heap, std::variant<Inline, Heap>>;

  public:
    using value_type = T;
    DynamicBuffer() = default;
    DynamicBuffer(std::initializer_list<T> values) {
        reserve(values.size());
        for (const auto &value : values)
            push_back(value);
    }

    std::size_t size() const noexcept {
        if (const auto *local = inline_storage(storage_))
            return local->size;
        return heap(storage_).size();
    }
    std::size_t capacity() const noexcept {
        return inline_storage(storage_) ? InlineCapacity : heap(storage_).capacity();
    }
    bool empty() const noexcept {
        return size() == 0;
    }
    const T *data() const noexcept {
        if (const auto *local = inline_storage(storage_))
            return local->values.data();
        return heap(storage_).data();
    }
    T *data() noexcept {
        if (auto *local = inline_storage(storage_))
            return local->values.data();
        return heap(storage_).data();
    }
    const T &operator[](std::size_t index) const noexcept {
        return data()[index];
    }
    T &operator[](std::size_t index) noexcept {
        return data()[index];
    }
    const T *begin() const noexcept {
        return data();
    }
    T *begin() noexcept {
        return data();
    }
    const T *end() const noexcept {
        return data() + size();
    }
    T *end() noexcept {
        return data() + size();
    }

    void reserve(std::size_t count) {
        if (count <= capacity())
            return;
        if constexpr (InlineCapacity > 0) {
            if (const auto *local = inline_storage(storage_)) {
                Heap values;
                values.reserve(count);
                values.assign(local->values.begin(), local->values.begin() + local->size);
                storage_.template emplace<Heap>(std::move(values));
                return;
            }
        }
        heap(storage_).reserve(count);
    }

    template <class... Args> T &emplace_back(Args &&...args) {
        if constexpr (InlineCapacity > 0) {
            if (auto *local = inline_storage(storage_)) {
                // Arguments can refer to an inline element, including on spill.
                T value(std::forward<Args>(args)...);
                if (local->size == InlineCapacity) {
                    reserve(2 * InlineCapacity);
                    return heap(storage_).emplace_back(std::move(value));
                }
                return local->values[local->size++] = value;
            }
        }
        return heap(storage_).emplace_back(std::forward<Args>(args)...);
    }
    void push_back(const T &value) {
        emplace_back(value);
    }
    void push_back(T &&value) {
        emplace_back(std::move(value));
    }
    void pop_back() noexcept {
        assert(!empty());
        if (auto *local = inline_storage(storage_))
            --local->size;
        else
            heap(storage_).pop_back();
    }
    void resize(std::size_t count) {
        if constexpr (InlineCapacity > 0) {
            if (auto *local = inline_storage(storage_)) {
                if (count <= InlineCapacity) {
                    for (auto i = local->size; i < count; ++i)
                        local->values[i] = T{};
                    local->size = count;
                    return;
                }
                reserve(count);
            }
        }
        heap(storage_).resize(count);
    }
    void clear() noexcept {
        if (auto *local = inline_storage(storage_))
            local->size = 0;
        else
            heap(storage_).clear();
    }

  private:
    template <class S> static auto *inline_storage(S &storage) noexcept {
        if constexpr (InlineCapacity > 0)
            return std::get_if<Inline>(&storage);
        else
            return static_cast<Inline *>(nullptr);
    }
    template <class S> static auto &heap(S &storage) noexcept {
        if constexpr (InlineCapacity > 0)
            return std::get<Heap>(storage);
        else
            return storage;
    }

    Storage storage_;
};

} // namespace shinkou::ecs
