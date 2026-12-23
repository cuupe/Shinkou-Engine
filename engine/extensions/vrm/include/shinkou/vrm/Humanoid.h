#pragma once
#include <cstddef>
#include <string>
#include <utility>
#include <vector>
namespace shinkou::data {
class Value;
}
namespace shinkou::vrm {
// The indices are glTF node IDs. Convert them only after topological sorting.
// Plain glTF is a successful, empty result. Invalid declarations leave output intact.
using HumanNodes = std::vector<std::pair<std::string, std::size_t>>;
bool read_humanoid(const data::Value &root, std::size_t nodeCount, HumanNodes &out,
                   std::string &error);
} // namespace shinkou::vrm
