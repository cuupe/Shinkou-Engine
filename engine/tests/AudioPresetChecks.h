#pragma once

#include "shinkou/audio/AudioPreset.h"
#include <cassert>
#include <chrono>

inline void check_audio_preset() {
#ifndef NDEBUG
    using namespace shinkou::audio;
    const auto root = std::filesystem::temp_directory_path() /
                      ("shinkou-preset-" + std::to_string(
                          std::chrono::steady_clock::now().time_since_epoch().count()));
    assert(std::filesystem::create_directory(root));
    const auto path = root / "chain.skfx";
    std::string error;
    std::vector<AudioEffectDesc> source;
    for (unsigned i = 0; i < static_cast<unsigned>(AudioEffectType::Custom); ++i) {
        AudioEffectDesc effect;
        effect.type = static_cast<AudioEffectType>(i);
        effect.name = "Room \"A\" \\ \xe6\xb7\xb7\xe9\x9f\xb3";
        effect.bypass = i % 2 != 0;
        effect.mix = 0.12345678f;
        source.push_back(effect);
    }
    assert(save_audio_preset(path, {}, error));
    assert(save_audio_preset(path, source, error));
    std::vector<AudioEffectDesc> restored;
    assert(load_audio_preset(path, restored, error) && restored == source && error.empty());
    AudioEffectDesc invalid;
    invalid.type = AudioEffectType::Custom;
    assert(!save_audio_preset(path, {invalid}, error) && !error.empty());
    invalid.type = AudioEffectType::Gain;
    invalid.amount = std::numeric_limits<float>::quiet_NaN();
    assert(!save_audio_preset(path, {invalid}, error));
    assert(load_audio_preset(path, restored, error) && restored == source);
    for (const char *text : {"ShinkouFX 2 0", "ShinkouFX 1 65", "ShinkouFX 1 0 junk",
                             "ShinkouFX 1 1 255 0 \"\" 0",
                             "ShinkouFX 1 1 0 0 \"\" 1 mix",
                             "ShinkouFX 1 1 0 0 \"\" 1 mix 2",
                             "ShinkouFX 1 1 0 1 \"\" 2 mix 1 mix 0"}) {
        std::ofstream(path) << text;
        assert(!load_audio_preset(path, restored, error) && !error.empty());
        assert(restored == source);
    }
    std::ofstream(path) << "ShinkouFX 1 1 0 1 \"lead\" 1 mix 0.25";
    assert(load_audio_preset(path, restored, error) && restored.size() == 1);
    assert(restored[0].bypass && restored[0].name == "lead" && restored[0].mix == 0.25f);
    assert(std::filesystem::remove(path));
    assert(std::filesystem::remove(root));
#endif
}
