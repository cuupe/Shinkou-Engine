#pragma once

#include "shinkou/audio/AudioDSP.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <iterator>
#include <limits>

inline void check_audio_effects() {
#ifndef NDEBUG
    using namespace shinkou::audio;
    using Type = AudioEffectType;
    const AudioFormat stereo{AudioSampleFormat::Float32, AudioChannelLayout::Stereo, 2, 8000};
    const AudioFormat mono{AudioSampleFormat::Float32, AudioChannelLayout::Mono, 1, 8000};
    const auto near = [](float a, float b) { return std::abs(a - b) < 0.0001f; };
    assert(audio_effect_delay_bytes(Type::LowPass, stereo) == 0);
    assert(audio_effect_delay_bytes(Type::Delay, stereo) ==
           2 * audio_effect_delay_bytes(Type::Delay, mono));

    for (const auto &p : audio_effect_parameters()) {
        const AudioEffectDesc defaults{};
        assert(defaults.*p.member == p.defaultValue);
        assert(p.minimum <= p.defaultValue && p.defaultValue <= p.maximum);
    }

    // Every built-in must give the same samples offline and across callback boundaries.
    for (unsigned index = 0; index < static_cast<unsigned>(Type::Custom); ++index) {
        AudioEffectDesc d{static_cast<Type>(index)};
        d.cutoffHz = 1000;
        d.delaySeconds = 0.005f;
        d.gainDb = 3;
        d.width = 0.5f;
        AudioEffectChain offline(stereo), live(stereo);
        offline.add(d);
        live.add(d);
        AudioPcmBuffer source{stereo, {}};
        source.resize_frames(256);
        source.samples[0] = 1.5f;
        source.samples[1] = -0.25f;
        auto reference = source, split = source;
        assert(offline.process(reference));
        AudioRealtimeBuffer first{stereo, split.samples.data(), 7, 7};
        AudioRealtimeBuffer rest{stereo, split.frame(7), 249, 249};
        assert(live.process(first) && live.process(rest));
        assert(reference.samples == split.samples);
        const auto has_tail = [](const auto &samples) {
            return std::any_of(samples.begin() + 2, samples.end(),
                               [](float value) { return std::abs(value) > 1e-5f; });
        };
        if (d.type == Type::Delay || d.type == Type::Reverb || d.type == Type::Chorus ||
            d.type == Type::Flanger)
            assert(has_tail(split.samples));

        live.reset();
        std::fill(split.samples.begin(), split.samples.end(), 0);
        assert(live.process(split) && !has_tail(split.samples));
        live.clear();
        d.bypass = true;
        live.add(d);
        split = source;
        assert(live.process(split) && split.samples == source.samples);
    }

    AudioEffectChain previous(mono), replacement(mono);
    AudioEffectDesc echo{Type::Delay};
    echo.name = "echo";
    echo.wet = 1;
    echo.delaySeconds = 4.0f / mono.sampleRate;
    previous.add(echo);
    AudioPcmBuffer start{mono, {1, 0}};
    assert(previous.process(start) && start.samples[0] == 0);
    replacement.add({Type::Gain});
    replacement.add(echo);
    replacement.inherit_state(previous);
    AudioPcmBuffer end{mono, {0, 0, 0}};
    assert(replacement.process(end) && end.samples[2] == 1);
    replacement.set_format(stereo);
    AudioPcmBuffer silent{stereo, std::vector<float>(64)};
    assert(replacement.process(silent));
    assert(std::all_of(silent.samples.begin(), silent.samples.end(),
                       [](float x) { return x == 0; }));

    AudioEffectChain oldGain(mono), newGain(mono);
    AudioEffectDesc gain{Type::Gain, 0};
    oldGain.add(gain);
    gain.amount = 1;
    gain.smoothingSeconds = 4.0f / mono.sampleRate;
    newGain.add(gain);
    newGain.inherit_state(oldGain);
    AudioPcmBuffer ramp{mono, {1, 1, 1, 1}};
    assert(newGain.process(ramp));
    assert(near(ramp.samples[0], 0.25f) && near(ramp.samples[2], 0.75f) && ramp.samples[3] == 1);

    // Check steady-state DC gain instead of relying on just the first filter output.
    for (auto type : {Type::LowShelf, Type::HighShelf, Type::HighPass}) {
        AudioEffectDesc tone{type};
        tone.cutoffHz = 1000;
        tone.gainDb = 6;
        AudioEffectChain filter(mono);
        filter.add(tone);
        AudioPcmBuffer dc{mono, std::vector<float>(128, 1)};
        assert(filter.process(dc));
        const float expected = type == Type::LowShelf ? std::pow(10.0f, 0.3f)
                             : type == Type::HighPass ? 0 : 1;
        assert(near(dc.samples.back(), expected));
    }
    AudioEffectDesc width{Type::StereoWidth};
    width.width = 0;
    AudioEffectChain narrow(stereo);
    narrow.add(width);
    AudioPcmBuffer pair{stereo, {1, -1, 0.5f, 0}};
    assert(narrow.process(pair));
    assert(pair.samples[0] == 0 && pair.samples[1] == 0);
    assert(pair.samples[2] == 0.25f && pair.samples[3] == 0.25f);

    AudioEffectDesc dynamics{Type::Compressor};
    dynamics.thresholdDb = -20;
    dynamics.ratio = 2;
    dynamics.attackSeconds = dynamics.releaseSeconds = 0;
    float input[]{0.04f, 0.02f, 0.04f, 0.02f};
    const float key[]{1, 0, 0, 0};
    AudioRealtimeBuffer realtime{stereo, input, 2, 2};
    AudioEffectChain sidechain(stereo);
    sidechain.add(dynamics);
    assert(sidechain.process(realtime, key));
    assert(near(input[0], 0.04f * std::sqrt(0.1f)) && near(input[1], input[0] / 2));
    assert(input[2] == 0.04f);
    sidechain.clear();
    dynamics.type = Type::NoiseGate;
    sidechain.add(dynamics);
    assert(sidechain.process(realtime, key));
    assert(input[0] > 0 && input[2] == 0);

    AudioEffectChain limiter(mono);
    AudioEffectDesc ceiling{Type::Limiter};
    ceiling.ceilingDb = -6;
    limiter.add(ceiling);
    AudioPcmBuffer peaks{mono, {10, -3, std::numeric_limits<float>::infinity()}};
    assert(limiter.process(peaks));
    assert(near(peaks.samples[0], std::pow(10.0f, -0.3f)) && peaks.samples[2] == 0);
    assert(std::abs(peaks.samples[1]) < 0.502f);

    AudioEffectChain badParameters(stereo);
    AudioEffectDesc filter{Type::LowPass};
    filter.cutoffHz = std::numeric_limits<float>::quiet_NaN();
    filter.q = -5;
    badParameters.add(filter);
    assert(badParameters.process(realtime));
    assert(std::all_of(std::begin(input), std::end(input),
                       [](float x) { return std::isfinite(x); }));
    badParameters.add({Type::Custom});
    assert(!badParameters.ready() && !badParameters.process(realtime));

    struct Inverter final : IAudioEffectProcessor {
        void reset() noexcept override {}
        void process(AudioRealtimeBuffer &view, const float *) noexcept override {
            for (std::size_t i = 0; i < view.frames * view.format.channels; ++i)
                view.samples[i] = -view.samples[i];
        }
    };
    struct Factory final : IAudioEffectFactory {
        std::unique_ptr<IAudioEffectProcessor> create(const AudioFormat &,
                                                      const AudioEffectDesc &) const override {
            return std::make_unique<Inverter>();
        }
    };
    AudioEffectDesc custom{Type::Custom};
    custom.custom = std::make_shared<Factory>();
    custom.mix = 0.75f;
    AudioEffectChain plugin(stereo);
    plugin.add(custom);
    AudioPcmBuffer longBlock{stereo, std::vector<float>(300, 1)};
    assert(plugin.process(longBlock));
    assert(longBlock.samples.front() == -0.5f && longBlock.samples.back() == -0.5f);
#endif
}
