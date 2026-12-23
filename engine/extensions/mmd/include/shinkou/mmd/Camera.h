#pragma once

#include "shinkou/Math.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace shinkou::mmd {

struct CameraPose {
    math::Vec3 target{}, rotation{}; // raw VMD target and Euler angles in radians
    float distance{-20.f}, fovDegrees{45.f};
    bool orthographic{};
};

class VmdCamera {
    struct Key {
        std::uint32_t frame{};
        CameraPose pose;
        std::array<std::uint8_t, 24> curves{};
    };
    std::vector<Key> keys_;

  public:
    bool load(const std::filesystem::path &path, std::string &error);
    CameraPose sample(float seconds) const;
    std::size_t key_count() const noexcept { return keys_.size(); }
    float key_time(std::size_t index) const { return keys_.at(index).frame / 30.f; }
    float duration() const noexcept { return keys_.empty() ? 0.f : keys_.back().frame / 30.f; }
};

} // namespace shinkou::mmd
