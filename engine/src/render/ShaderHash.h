#pragma once

#include "shinkou/core/Hash.h"

namespace shinkou::render {

// Shader variants and pipeline keys both terminate string fields with NUL.
inline std::uint64_t hash_shader_string(std::uint64_t seed, std::string_view value) noexcept {
    return core::hash_string(std::string_view("\0", 1), core::hash_string(value, seed));
}

} // namespace shinkou::render
