#pragma once

#include "shinkou/audio/AudioCodec.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>

namespace shinkou::audio::codec {

inline bool valid_format(std::uint32_t channels, std::uint32_t rate) {
    return channels > 0 && channels <= MaxAudioChannels && rate > 0 && rate <= 768000;
}

inline AudioChannelLayout layout_for(std::uint32_t channels) {
    switch (channels) {
    case 1:
        return AudioChannelLayout::Mono;
    case 2:
        return AudioChannelLayout::Stereo;
    case 4:
        return AudioChannelLayout::Quad;
    case 6:
        return AudioChannelLayout::FivePointOne;
    case 8:
        return AudioChannelLayout::SevenPointOne;
    default:
        return AudioChannelLayout::Custom;
    }
}

inline float finite_sample(double value) {
    return std::abs(value) <= std::numeric_limits<float>::max() ? static_cast<float>(value) : 0.0f;
}

// A single conversion plan drives both in-memory decoding and bounded-block
// WAV writing. No intermediate track-sized resampling/remixing buffers.
class Converter {
    const AudioPcmBuffer &input_;
    AudioFormat target_{};
    std::uint64_t frames_{};
    std::vector<float> matrix_{};
    std::vector<float> kernel_{};
    std::uint32_t taps_{};
    std::uint32_t phases_{};

    void default_matrix() {
        const auto in = input_.format.channels;
        const auto out = target_.channels;
        if (in == out)
            return;
        matrix_.assign(in * out, 0.0f);
        const auto add = [&](unsigned dst, unsigned src, float gain) {
            matrix_[dst * in + src] += gain;
        };
        if (input_.format.layout == AudioChannelLayout::Custom ||
            target_.layout == AudioChannelLayout::Custom) {
            for (unsigned channel = 0; channel < std::min(in, out); ++channel)
                add(channel, channel, 1.0f);
            return;
        }
        // WAVE order: L R [C LFE] BL BR [SL SR]. Preserve front channels,
        // fold center/surround at -3 dB and omit LFE on stereo downmix.
        constexpr float fold = 0.70710678f;
        if (in == 1) {
            if (out == 6 || out == 8)
                add(2, 0, 1.0f);
            else {
                add(0, 0, 1.0f);
                add(1, 0, 1.0f);
            }
            return;
        }
        if (out <= 2 && (in == 4 || in == 6 || in == 8)) {
            for (unsigned side = 0; side < 2; ++side) {
                const auto dst = out == 1 ? 0u : side;
                const auto gain = out == 1 ? 0.5f : 1.0f;
                add(dst, side, gain);
                if (in >= 6)
                    add(dst, 2, gain * fold);
                add(dst, (in == 4 ? 2 : 4) + side, gain * fold);
                if (in == 8)
                    add(dst, 6 + side, gain * fold);
            }
            return;
        }
        if (out == 1) {
            for (unsigned channel = 0; channel < in; ++channel)
                add(0, channel, 1.0f / static_cast<float>(in));
            return;
        }
        if ((in == 4 && (out == 6 || out == 8)) || (out == 4 && (in == 6 || in == 8))) {
            for (unsigned side = 0; side < 2; ++side) {
                add(side, side, 1.0f);
                add((out == 4 ? 2 : 4) + side, (in == 4 ? 2 : 4) + side, 1.0f);
                if (in >= 6)
                    add(side, 2, fold);
                if (in == 8)
                    add(2 + side, 6 + side, fold);
            }
            return;
        }
        for (unsigned channel = 0; channel < std::min(in, out); ++channel)
            add(channel, channel, 1.0f);
        if (in == 8 && out == 6) {
            add(4, 6, fold);
            add(5, 7, fold);
        }
    }

    void prepare_kernel() {
        // Band-limit before decimation. Normalize each fractional phase for
        // unity DC response, including the repeated samples at clip edges.
        constexpr double pi = 3.14159265358979323846;
        const double ratio = double(target_.sampleRate) / input_.format.sampleRate;
        const double cutoff = std::min(1.0, ratio) * 0.96;
        const auto radius = static_cast<unsigned>(std::min(128.0, std::ceil(16.0 / cutoff)));
        taps_ = 2 * radius;
        // Integer ratios need only one phase. Common rates such as
        // 44.1 <-> 48 kHz also have a short exact repeating cycle.
        const auto cycle = target_.sampleRate / std::gcd(target_.sampleRate, input_.format.sampleRate);
        phases_ = std::min(512u, cycle);
        kernel_.resize((phases_ + 1) * taps_);
        for (unsigned phase = 0; phase <= phases_; ++phase) {
            auto *weights = kernel_.data() + phase * taps_;
            double sum = 0;
            for (unsigned t = 0; t < taps_; ++t) {
                const double x = double(t) + 1.0 - radius - double(phase) / phases_;
                const double a = pi * x / radius;
                const double window = 0.42 + 0.5 * std::cos(a) + 0.08 * std::cos(2.0 * a);
                const double sinc = x == 0.0 ? cutoff : std::sin(pi * cutoff * x) / (pi * x);
                weights[t] = static_cast<float>(window * sinc);
                sum += weights[t];
            }
            for (unsigned t = 0; t < taps_; ++t)
                weights[t] = static_cast<float>(weights[t] / sum);
        }
    }

  public:
    explicit Converter(const AudioPcmBuffer &input) : input_(input) {
    }

    bool prepare(AudioFormat target, AudioResampleQuality quality, const std::vector<float> &matrix) {
        const auto &src = input_.format;
        if (!input_.valid() || input_.samples.empty() ||
            input_.frame_count() > std::numeric_limits<std::uint32_t>::max() ||
            !valid_format(src.channels, src.sampleRate) ||
            !valid_format(target.channels, target.sampleRate) ||
            (quality != AudioResampleQuality::WindowedSinc && quality != AudioResampleQuality::Linear))
            return false;
        target_ = target;
        target_.sampleFormat = AudioSampleFormat::Float32;
        if (target_.layout != AudioChannelLayout::Custom &&
            target_.layout != AudioChannelLayout::AmbisonicBFormat)
            target_.layout = layout_for(target_.channels);
        if (matrix.empty()) {
            if (target.channels != src.channels &&
                (src.layout == AudioChannelLayout::AmbisonicBFormat ||
                 target.layout == AudioChannelLayout::AmbisonicBFormat))
                return false;
            default_matrix();
        } else {
            if (matrix.size() != src.channels * target.channels ||
                !std::all_of(matrix.begin(), matrix.end(), [](float v) { return std::isfinite(v); }))
                return false;
            matrix_ = matrix;
        }
        frames_ = (std::uint64_t(input_.frame_count()) * target.sampleRate + src.sampleRate - 1) /
                  src.sampleRate;
        if (target.sampleRate != src.sampleRate && quality == AudioResampleQuality::WindowedSinc)
            prepare_kernel();
        return true;
    }

    std::uint64_t frames() const {
        return frames_;
    }
    const AudioFormat &format() const {
        return target_;
    }

    void render(std::uint64_t index, float *output) const {
        const auto channels = input_.format.channels;
        const auto *samples = input_.samples.data();
        std::array<double, MaxAudioChannels> frame;
        if (input_.format.sampleRate == target_.sampleRate) {
            for (unsigned i = 0; i < channels; ++i)
                frame[i] = samples[index * channels + i];
        } else {
            const auto position = index * input_.format.sampleRate;
            const auto base = static_cast<std::size_t>(position / target_.sampleRate);
            const auto fraction = double(position % target_.sampleRate) / target_.sampleRate;
            const auto last = input_.frame_count() - 1;
            if (taps_ == 0) {
                const auto other = std::min(base + 1, last);
                for (unsigned i = 0; i < channels; ++i)
                    frame[i] = samples[base * channels + i] * (1.0 - fraction) +
                               samples[other * channels + i] * fraction;
            } else {
                const auto phase = static_cast<unsigned>(fraction * phases_ + 0.5);
                const auto *weights = kernel_.data() + phase * taps_;
                const auto start = std::int64_t(base) + 1 - taps_ / 2;
                std::fill_n(frame.begin(), channels, 0.0);
                for (unsigned t = 0; t < taps_; ++t) {
                    const auto offset = std::clamp<std::int64_t>(start + t, 0, last) * channels;
                    for (unsigned i = 0; i < channels; ++i)
                        frame[i] += double(samples[offset + i]) * weights[t];
                }
            }
        }
        for (unsigned i = 0; i < channels; ++i)
            frame[i] = finite_sample(frame[i]);
        if (matrix_.empty()) {
            for (unsigned i = 0; i < channels; ++i)
                output[i] = static_cast<float>(frame[i]);
            return;
        }
        for (unsigned dst = 0; dst < target_.channels; ++dst) {
            double sum = 0.0;
            for (unsigned i = 0; i < channels; ++i)
                sum += matrix_[dst * channels + i] * frame[i];
            output[dst] = finite_sample(sum);
        }
    }
};

} // namespace shinkou::audio::codec
