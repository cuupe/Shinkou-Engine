#pragma once

#include "shinkou/audio/AudioDSP.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace shinkou::audio {

// Control-thread only. The v1 text format uses append-only AudioEffectType IDs
// and named parameters, independent of struct layout, machine and user locale.
namespace preset_detail {
constexpr std::size_t maxEffects = 64;
constexpr std::size_t maxNameBytes = 512;
constexpr std::size_t maxFileBytes = 256 * 1024;

inline bool valid_name(const std::string &name) {
    return name.size() <= maxNameBytes &&
           name.find_first_of("\r\n\0", 0, 3) == std::string::npos;
}

inline bool valid_parameter(const AudioEffectParameterInfo &parameter, float value) {
    return std::isfinite(value) && value >= parameter.minimum && value <= parameter.maximum;
}

inline bool fail(std::string &error, const char *message) {
    error = message;
    return false;
}

// Write beside the destination, so an interrupted write cannot truncate a valid
// preset. Never open or clean a staging directory owned by another writer.
inline bool replace_file(const std::filesystem::path &path, const std::string &bytes,
                         std::string &error) {
    if (path.filename().empty() || bytes.size() > maxFileBytes)
        return fail(error, "Invalid preset path or size");
    auto staging = path;
    staging += ".writing";
    const auto file = staging / "preset";
    std::error_code ec;
    if (!std::filesystem::create_directory(staging, ec))
        return fail(error, "Cannot create preset staging directory");
    std::ofstream out(file, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (out)
        std::filesystem::rename(file, path, ec);
    const bool ok = out && !ec;
    if (!ok)
        std::filesystem::remove(file, ec);
    std::filesystem::remove(staging, ec);
    return ok || fail(error, "Cannot write or replace preset");
}
} // namespace preset_detail

inline bool save_audio_preset(const std::filesystem::path &path,
                              const std::vector<AudioEffectDesc> &effects, std::string &error) {
    using namespace preset_detail;
    error.clear();
    if (effects.size() > maxEffects)
        return fail(error, "Preset exceeds 64 effects");
    const auto &parameters = audio_effect_parameters();
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "ShinkouFX 1 " << effects.size() << '\n'
        << std::setprecision(std::numeric_limits<float>::max_digits10);
    for (const auto &effect : effects) {
        if (effect.type >= AudioEffectType::Custom || effect.custom)
            return fail(error, "Only built-in effects can be saved");
        if (!valid_name(effect.name))
            return fail(error, "Invalid preset effect name");
        out << static_cast<unsigned>(effect.type) << ' ' << effect.bypass << ' '
            << std::quoted(effect.name) << ' ' << parameters.size() << '\n';
        for (const auto &parameter : parameters) {
            const float value = effect.*parameter.member;
            if (!valid_parameter(parameter, value))
                return fail(error, "Effect parameter out of range");
            out << parameter.name << ' ' << value << '\n';
        }
    }
    if (!out)
        return fail(error, "Cannot encode preset");
    return replace_file(path, out.str(), error);
}

// On failure, preserve the caller's complete chain. Missing named parameters
// take descriptor defaults, so adding fields does not invalidate v1 files.
inline bool load_audio_preset(const std::filesystem::path &path,
                              std::vector<AudioEffectDesc> &effects, std::string &error) {
    using namespace preset_detail;
    error.clear();
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto length = static_cast<std::streamoff>(file.tellg());
    if (!file || length <= 0 || length > static_cast<std::streamoff>(maxFileBytes))
        return fail(error, "Preset missing, empty or too large");
    std::string bytes(static_cast<std::size_t>(length), '\0');
    if (!file.seekg(0).read(bytes.data(), static_cast<std::streamsize>(length)))
        return fail(error, "Cannot read preset");
    std::istringstream in(bytes);
    in.imbue(std::locale::classic());
    std::string tag;
    unsigned version = 0;
    std::size_t count = 0;
    if (!(in >> tag >> version >> count) || tag != "ShinkouFX" || version != 1 ||
        count > maxEffects)
        return fail(error, "Invalid preset header, version or effect count");
    const auto &parameters = audio_effect_parameters();
    std::vector<AudioEffectDesc> parsed(count);
    std::vector<bool> seen(parameters.size());
    for (auto &effect : parsed) {
        unsigned type = 0;
        std::size_t fields = 0;
        if (!(in >> type >> effect.bypass >> std::ws) || in.peek() != '"' ||
            !(in >> std::quoted(effect.name) >> fields) || fields > parameters.size() ||
            type >= static_cast<unsigned>(AudioEffectType::Custom) || !valid_name(effect.name))
            return fail(error, "Invalid or unsupported preset effect");
        effect.type = static_cast<AudioEffectType>(type);
        std::fill(seen.begin(), seen.end(), false);
        for (std::size_t i = 0; i < fields; ++i) {
            float value = 0.0f;
            if (!(in >> tag >> value))
                return fail(error, "Incomplete preset parameter");
            const auto it = std::find_if(parameters.begin(), parameters.end(),
                                         [&](const auto &p) { return tag == p.name; });
            if (it == parameters.end() || !valid_parameter(*it, value))
                return fail(error, "Invalid preset parameter");
            const auto index = static_cast<std::size_t>(it - parameters.begin());
            if (seen[index])
                return fail(error, "Duplicate preset parameter");
            seen[index] = true;
            effect.*it->member = value;
        }
    }
    if (!(in >> std::ws).eof())
        return fail(error, "Unexpected trailing preset content");
    effects.swap(parsed);
    return true;
}
} // namespace shinkou::audio
