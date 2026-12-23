#pragma once

#include "shinkou/core/Hash.h"
#include <type_traits>

namespace shinkou::editor {

// Preserve byte order, scalar widths and zero as the uninitialized revision.
template <class... Fields>
std::uint64_t preview_revision(std::string_view path, std::string_view format,
                               const Fields &...fields) noexcept {
    static_assert((std::is_arithmetic_v<Fields> && ...));
    auto hash = core::hash_string(path, core::legacyFnvOffset);
    hash = core::hash_string(format, hash);
    ((hash = core::hash_bytes(&fields, sizeof(fields), hash)), ...);
    return hash == 0 ? 1 : hash;
}

} // namespace shinkou::editor
