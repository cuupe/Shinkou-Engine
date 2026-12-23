#pragma once

#include "shinkou/audio/AudioCodec.h"
#include "shinkou/audio/AudioSystem.h"
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>

inline void check_audio_pipeline() {
#ifndef NDEBUG
    using namespace shinkou::audio;
    constexpr auto music = static_cast<unsigned>(AudioBus::Music);
    constexpr auto speech = static_cast<unsigned>(AudioBus::Voice);
    constexpr auto sfx = static_cast<unsigned>(AudioBus::Sfx);
    const AudioFormat stereo{};
    const auto track = make_audio_handle(0, 1);
    AudioMixer mixer(stereo, 1, 8);
    auto mix = mixer.snapshot();
    mix.tracks.push_back({track, AudioBus::Music, {}});
    auto &channel = mix.tracks[0].strip;
    channel.volume = 0.5f;
    channel.sends.push_back({{AudioBus::Sfx}, 0.25f, true});
    mix.buses[music].effects.push_back({AudioEffectType::Gain, 0.5f});
    mix.buses[0].volume = 0.5f;
    assert(mixer.publish(mix));
    float samples[16]{};
    std::fill_n(samples, 16, 1.0f);
    std::array<const float *, AudioBusCount + 1> feeds{};
    feeds[AudioBusCount] = samples;
    float out[16]{};
    const auto render = [&] { return mixer.process(feeds.data(), feeds.size(), out, 8); };
    assert(render() && out[0] == 0.25f);
    assert(mixer.meter({AudioBus::Count, track}).rms == 0.5f);
    assert(mixer.meter({AudioBus::Music}).inputPeak == 0.5f);
    assert(mixer.meter({AudioBus::Sfx}).peak == 0.25f);
    channel.sends[0].preFader = false;
    assert(mixer.publish(mix) && render() && out[0] == 0.1875f);
    auto cycle = mix;
    cycle.buses[sfx].sends.push_back({{AudioBus::Master, track}});
    assert(!mixer.publish(cycle));
    cycle.buses[sfx].sends.clear();
    cycle.tracks[0].strip.sidechain = {AudioBus::Music};
    assert(!mixer.publish(cycle));
    cycle.tracks[0].strip.sidechain = {AudioBus::Count, make_audio_handle(0, 2)};
    assert(!mixer.publish(cycle));
    assert(mixer.stats().rejectedGraphs == 3 && render() && out[0] == 0.1875f);
    assert(!mixer.process(nullptr, 0, out, 9));

    channel.sends.clear();
    channel.automation = {{24, 0}, {28, 1}};
    assert(mixer.publish(mix) && render());
    assert(out[0] == 0 && out[4] == 0.0625f && out[8] == 0.125f);
    channel.automation = {{9, 0}, {9, 1}};
    assert(!mixer.publish(mix));
    channel.automation.clear();
    channel.muted = true;
    assert(mixer.publish(mix, 4) && render());
    assert(out[0] == 0.09375f && out[6] == 0);
    channel.muted = false;
    channel.sidechain = {AudioBus::Voice};
    AudioEffectDesc compressor{AudioEffectType::Compressor};
    compressor.attackSeconds = 0;
    compressor.thresholdDb = -20;
    channel.effects = {compressor};
    mix.buses[speech].dryGain = 0;
    feeds[speech] = samples;
    assert(mixer.publish(mix) && render() && out[0] < 0.03f && out[0] > 0);
    assert(mixer.meter({AudioBus::Voice}).peak == 1);
    // Only the last edit between blocks should become audible.
    for (int i = 0; i <= 16; ++i) {
        AudioMixSnapshot next;
        next.buses[speech].volume = i / 8.0f;
        assert(mixer.publish(std::move(next)));
    }
    assert(render() && out[0] == 2 && mixer.meter({}).clippedSamples == 16);
    auto dry = mixer.snapshot();
    dry.buses[speech].dryGain = 0;
    assert(mixer.publish(dry, 4) && render());
    assert(out[0] == 1.5f && out[2] == 1 && out[4] == 0.5f && out[6] == 0);
    AudioMixSnapshot bad;
    bad.buses[0].effects.push_back({AudioEffectType::Custom});
    assert(!mixer.publish(bad));
    bad.buses[0].volume = std::numeric_limits<float>::infinity();
    assert(!mixer.publish(bad));

    AudioConfig config;
    config.startDevice = false;
    config.maxVoices = 2;
    config.maxTracks = 2;
    config.audioThreadBufferFrames = 64;
    config.mixerRampFrames = 0;
    config.voicePolicy = AudioVoicePolicy::StealLowestPriority;
    AudioSystem control(create_null_audio_backend(), config);
    assert(control.initialize());
    const auto a = control.load("voices.wav");
    const auto t = control.create_track({"speech", AudioBus::Voice});
    AudioPlayParams p;
    p.track = t;
    p.maxInstances = 1;
    p.priority = 20;
    const auto first = control.play(a, p);
    assert(first && control.bus_snapshot(AudioBus::Voice).activeVoices == 1);
    assert(!control.bus_snapshot(AudioBus::Sfx).activeVoices);
    p.priority = 10;
    assert(!control.play(a, p));
    p.priority = 30;
    p.protectVoice = true;
    const auto replacement = control.play(a, p);
    assert(replacement && control.state(first) == AudioVoiceState::Invalid);
    assert(!control.play(a, p));
    assert(control.diagnostics().stolenVoices == 1 && control.diagnostics().droppedVoices == 2);
    const auto other = control.play(control.load("click.wav"));
    assert(other);
    control.stop_all(AudioBus::Voice);
    control.update(0);
    assert(control.is_playing(other) && !control.is_playing(replacement));
    auto before = control.mix_snapshot();
    before.buses[sfx].sidechain = {AudioBus::Count, t};
    assert(control.apply_mix(before));
    control.destroy_track(t);
    assert(control.mix_snapshot().buses[sfx].sidechain.track == 0);
    assert(control.create_track({"again"}) != t && !control.apply_mix(before));
    control.shutdown();
    assert(control.initialize() && control.load("voices.wav") != a);
    control.shutdown();

    // Exercise the real miniaudio graph in device-free mode when compiled in.
    AudioSystem audio(create_audio_backend(), config);
    assert(audio.initialize());
    if (!audio.supports_cursor())
        return;
    const auto path = std::filesystem::temp_directory_path() /
        std::filesystem::u8path("shinkou-mix-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
            "-\xe9\x9f\xb3.wav");
    AudioPcmBuffer pcm{stereo, std::vector<float>(1024, 0.25f)};
    assert(AudioCodec::encode_wav(path, pcm).success);
    const auto asset = audio.load(AudioAssetDesc{path, false, true});
    assert(asset && audio.asset_info(asset).sampleRate == 48000);
    const auto id = audio.create_track({"stem", AudioBus::Music});
    std::vector<AudioEffectDesc> inserts(1);
    inserts[0].amount = 0.5f;
    assert(id && audio.try_set_track_effects(id, std::move(inserts)));
    AudioPlayParams play;
    play.track = id;
    play.loop = true;
    play.startPaused = true;
    const auto v = audio.play(asset, play);
    std::array<float, 128> data{};
    const auto pull = [&] { return audio.render_offline({stereo, data.data(), 64, 64}); };
    assert(v && pull() && data.back() == 0);
    audio.resume(v);
    assert(pull() && std::abs(data.back() - 0.125f) < 0.001f);
    assert(audio.track_meter(id).peak > 0.12f && audio.bus_meter(AudioBus::Music).peak > 0.12f);
    audio.set_bus_muted(AudioBus::Music, true);
    assert(pull() && data.back() == 0);
    audio.set_bus_muted(AudioBus::Music, false);
    play.spatialized = true;
    play.virtualizeBeyondMaxDistance = true;
    play.position = {200, 0, 0};
    audio.set_spatial(v, play);
    audio.update(0);
    assert(audio.diagnostics().virtualVoices == 1 && pull());
    play.position = {};
    audio.set_spatial(v, play);
    audio.update(0);
    assert(audio.diagnostics().virtualVoices == 0 && pull());
    audio.stop(v, 0.001f);
    assert(pull() && pull());
    audio.update(0);
    assert(audio.state(v) == AudioVoiceState::Invalid);
    assert(audio.diagnostics().mixedFrames >= 7 * 64);
    play = {};
    play.loop = true;
    play.loopBeginFrame = 32;
    play.loopEndFrame = 96;
    play.startFrame = audio.diagnostics().mixedFrames + 64;
    const auto scheduled = audio.play(asset, play);
    assert(scheduled && pull() && data.back() == 0);
    assert(pull() && data.back() > 0 && pull() && data.back() > 0);
    assert(audio.cursor_seconds(scheduled) < 0.0021);
    audio.stop(scheduled);
    audio.update(0);
    play = {};
    play.streaming = true;
    const auto stream = audio.play(path, play);
    assert(stream && pull() && data.back() > 0);
    audio.stop(stream);
    audio.update(0);
    audio.unload(asset);
    audio.shutdown();
    assert(std::filesystem::remove(path));
    assert(audio.initialize() && pull() && data.back() == 0);
    // The Win32 tool uses only in-memory mono clips for its four looped tones.
    AudioPcmBuffer tone{{AudioSampleFormat::Float32, AudioChannelLayout::Mono, 1, 48000},
                        std::vector<float>(32, 0.25f)};
    const auto toneAsset = audio.load_pcm(std::move(tone));
    assert(toneAsset && audio.asset_info(toneAsset).channels == 1);
    AudioPlayParams toneParams;
    toneParams.loop = true;
    const auto toneVoice = audio.play(toneAsset, toneParams);
    assert(toneVoice && pull() && data.back() > 0);
    const auto duplicate = audio.play(toneAsset, toneParams);
    assert(duplicate && duplicate != toneVoice && pull() && data.back() > 0.3f);
    audio.unload(toneAsset);
    audio.update(0);
    assert(audio.state(duplicate) == AudioVoiceState::Invalid && pull() && data.back() == 0);
#endif
}
