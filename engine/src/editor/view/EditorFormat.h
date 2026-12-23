#pragma once
#include <charconv>
#include <cmath>
#include <cstdio>
#include <string>
namespace shinkou::editor::detail {
inline std::string number(double n) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.5g", n);
    return buf;
}
inline bool parse(std::string_view s, float &value) {
    auto result = std::from_chars(s.data(), s.data() + s.size(), value);
    return result.ec == std::errc{} && result.ptr == s.data() + s.size() && std::isfinite(value);
}
} // namespace shinkou::editor::detail
