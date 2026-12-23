#include "shinkou/vrm/Humanoid.h"
#include "shinkou/data/Value.h"
#include <cmath>
#include <unordered_set>

namespace shinkou::vrm {
bool read_humanoid(const data::Value &root, std::size_t nodeCount, HumanNodes &out,
                   std::string &error) {
    using data::Value;
    error.clear();
    auto fail = [&](const char *why) {
        error = why;
        return false;
    };
    const auto *extensions = root.find("extensions");
    const Value *profile = nullptr;
    bool legacy = false;
    if (extensions) {
        profile = extensions->find("VRMC_vrm");
        if (!profile)
            profile = extensions->find("VRMC_vrm_animation");
        if (!profile) {
            profile = extensions->find("VRM");
            legacy = true;
        }
    }
    if (!profile) {
        out.clear();
        return true;
    }
    auto *human = profile->find("humanoid");
    auto *bones = human ? human->find("humanBones") : nullptr;
    if (!bones || bones->kind() != (legacy ? Value::Kind::Array : Value::Kind::Object))
        return fail("Invalid VRM humanoid table");
    HumanNodes result;
    std::unordered_set<std::size_t> used;
    std::unordered_set<std::string> names;
    auto add = [&](std::string name, const Value &entry) {
        auto *index = entry.find("node");
        const double n = index ? index->number_or(-1) : -1;
        if (name.empty() || name.size() > 128 || !(n >= 0 && n < nodeCount) || std::floor(n) != n)
            return false;
        // VRM 0.x names the first two thumb joints proximal/intermediate.
        if (legacy)
            for (const std::string side : {"leftThumb", "rightThumb"}) {
                if (name == side + "Proximal")
                    name = side + "Metacarpal";
                else if (name == side + "Intermediate")
                    name = side + "Proximal";
            }
        auto id = static_cast<std::size_t>(n);
        if (!used.insert(id).second || !names.insert(name).second)
            return false;
        result.emplace_back(std::move(name), id);
        return true;
    };
    if (legacy) {
        for (auto &entry : bones->array_items()) {
            auto *slot = entry.find("bone");
            if (!slot || !add(slot->string_or(), entry))
                return fail("Invalid VRM humanoid node");
        }
    } else
        for (auto &[name, entry] : bones->object_items())
            if (!add(name, entry))
                return fail("Invalid VRMC humanoid node");
    out = std::move(result);
    return true;
}
} // namespace shinkou::vrm
