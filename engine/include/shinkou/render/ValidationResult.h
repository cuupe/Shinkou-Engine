#pragma once

#include <string>
#include <vector>

namespace shinkou::render {

// Keep validation domains distinct for overloads and accidental assignment.
template <class Domain> struct ValidationResult {
    std::vector<std::string> errors;

    bool valid() const noexcept {
        return errors.empty();
    }
};

} // namespace shinkou::render
