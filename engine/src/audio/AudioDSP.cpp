#include "shinkou/audio/AudioDSP.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <utility>

namespace shinkou::audio {
namespace {
using Type = AudioEffectType;
using State = AudioEffectChain::EffectState;
using Coefficients = AudioEffectChain::Coefficients;
constexpr double Pi = 3.14159265358979323846;

constexpr std::uint32_t bit(Type type) {
    return 1u << static_cast<unsigned>(type);
}
static_assert(static_cast<unsigned>(Type::Count) < 32);
constexpr auto All = bit(Type::Count) - 1;
constexpr auto Eq = bit(Type::ParametricEq) | bit(Type::LowShelf) | bit(Type::HighShelf);
constexpr auto Filters = Eq | bit(Type::LowPass) | bit(Type::HighPass) | bit(Type::BandPass) |
                         bit(Type::Notch);
constexpr auto Dynamics = bit(Type::Compressor) | bit(Type::NoiseGate);
constexpr auto Echoes = bit(Type::Reverb) | bit(Type::Delay);
constexpr auto ModulatedDelays = bit(Type::Flanger) | bit(Type::Chorus);
constexpr auto Lfo = ModulatedDelays | bit(Type::Tremolo);
constexpr auto Drive = bit(Type::Saturation) | bit(Type::SoftClip) | bit(Type::Distortion);

constexpr AudioEffectParameterInfo Parameters[]{
    {"amount", -16, 16, 1, 0.01f, "x", &AudioEffectDesc::amount, bit(Type::Gain)},
    {"pan", -1, 1, 0, 0.01f, "", &AudioEffectDesc::pan, bit(Type::Pan)},
    {"cutoffHz", 10, 96000, 12000, 1, "Hz", &AudioEffectDesc::cutoffHz, Filters},
    {"q", 0.1f, 30, 0.707f, 0.01f, "", &AudioEffectDesc::q, Filters},
    {"thresholdDb", -100, 12, -12, 0.1f, "dB", &AudioEffectDesc::thresholdDb, Dynamics},
    {"ratio", 1, 100, 4, 0.1f, ":1", &AudioEffectDesc::ratio, bit(Type::Compressor)},
    {"attackSeconds", 0, 2, 0.005f, 0.001f, "s", &AudioEffectDesc::attackSeconds, Dynamics},
    {"releaseSeconds", 0, 10, 0.08f, 0.001f, "s", &AudioEffectDesc::releaseSeconds,
     Dynamics | bit(Type::Limiter)},
    {"delaySeconds", 0, 2, 0.25f, 0.001f, "s", &AudioEffectDesc::delaySeconds, Echoes},
    {"feedback", -0.99f, 0.99f, 0.35f, 0.01f, "", &AudioEffectDesc::feedback,
     Echoes | ModulatedDelays},
    {"wet", 0, 1, 0.25f, 0.01f, "", &AudioEffectDesc::wet, Echoes | ModulatedDelays},
    {"mix", 0, 1, 1, 0.01f, "", &AudioEffectDesc::mix, All},
    {"gainDb", -48, 36, 0, 0.1f, "dB", &AudioEffectDesc::gainDb,
     Eq | bit(Type::Compressor) | bit(Type::MakeUpGain) | Drive},
    {"driveDb", 0, 48, 6, 0.1f, "dB", &AudioEffectDesc::driveDb, Drive},
    {"ceilingDb", -60, 0, -0.3f, 0.1f, "dB", &AudioEffectDesc::ceilingDb, bit(Type::Limiter)},
    {"rateHz", 0.01f, 30, 1, 0.01f, "Hz", &AudioEffectDesc::rateHz, Lfo},
    {"depth", 0, 1, 0.5f, 0.01f, "", &AudioEffectDesc::depth, Lfo},
    {"width", 0, 4, 1, 0.01f, "x", &AudioEffectDesc::width, bit(Type::StereoWidth)},
    {"smoothingSeconds", 0, 1, 0.005f, 0.001f, "s", &AudioEffectDesc::smoothingSeconds, All},
    {"damping", 0, 0.99f, 0.25f, 0.01f, "", &AudioEffectDesc::damping, bit(Type::Reverb)},
};

bool valid_format(const AudioFormat &format) noexcept {
    return format.channels && format.channels <= MaxAudioChannels && format.sampleRate &&
           format.sampleRate <= 768000;
}

// Size for the maximum legal tap plus interpolation. Equal capacities across
// snapshots let the callback change delay time without copying sample history.
std::size_t delay_capacity(Type type, std::uint32_t rate) noexcept {
    switch (type) {
    case Type::Delay:
        return 2 * rate + 2;
    case Type::Reverb:
        return static_cast<std::size_t>(0.425 * rate) + 2;
    case Type::Chorus:
    case Type::Flanger:
        return static_cast<std::size_t>(0.03 * rate) + 2;
    default:
        return 0;
    }
}

float db_to_linear(float db) noexcept {
    return std::pow(10.0f, db / 20.0f);
}

float clean(float value) noexcept {
    // Keep subnormals and invalid samples out of the feedback paths.
    return std::isfinite(value) && std::abs(value) >= 1e-30f ? value : 0.0f;
}

// Normalized biquads in transposed direct form II. Double-precision histories
// preserve low-frequency accuracy at high sample rates.
std::array<double, 5> biquad(const AudioEffectDesc &desc, double sampleRate) {
    const auto w = 2.0 * Pi * std::min(0.49, desc.cutoffHz / sampleRate);
    const auto c = std::cos(w);
    const auto alpha = std::sin(w) / (2.0 * desc.q);
    const auto a = std::pow(10.0, desc.gainDb / 40.0);
    const auto normalized = [](double b0, double b1, double b2, double a0, double a1, double a2) {
        return std::array<double, 5>{b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
    };
    switch (desc.type) {
    case Type::LowPass:
        return normalized((1 - c) / 2, 1 - c, (1 - c) / 2, 1 + alpha, -2 * c, 1 - alpha);
    case Type::HighPass:
        return normalized((1 + c) / 2, -1 - c, (1 + c) / 2, 1 + alpha, -2 * c, 1 - alpha);
    case Type::BandPass:
        return normalized(alpha, 0, -alpha, 1 + alpha, -2 * c, 1 - alpha);
    case Type::Notch:
        return normalized(1, -2 * c, 1, 1 + alpha, -2 * c, 1 - alpha);
    case Type::ParametricEq:
        return normalized(1 + alpha * a, -2 * c, 1 - alpha * a, 1 + alpha / a, -2 * c,
                          1 - alpha / a);
    case Type::LowShelf:
    case Type::HighShelf: {
        const double sign = desc.type == Type::LowShelf ? -1.0 : 1.0;
        const auto p = a + 1, m = a - 1, beta = 2 * std::sqrt(a) * alpha;
        return normalized(a * (p + sign * m * c + beta), -2 * a * (sign * m + p * c),
                          a * (p + sign * m * c - beta), p - sign * m * c + beta,
                          2 * (sign * m - p * c), p - sign * m * c - beta);
    }
    default:
        return {};
    }
}

Coefficients prepare_coefficients(const AudioEffectDesc &d, float sampleRate) {
    Coefficients p;
    const auto mask = bit(d.type);
    if (mask & Filters)
        p.biquad = biquad(d, sampleRate);
    p.mix = d.bypass ? 0 : d.mix * ((mask & (Echoes | ModulatedDelays)) ? d.wet : 1.0f);
    p.gain = d.type == Type::Gain ? d.amount : db_to_linear(d.gainDb);
    p.left = d.pan >= 1 ? 0 : static_cast<float>(std::cos((d.pan + 1) * Pi / 4));
    p.right = static_cast<float>(std::sin((d.pan + 1) * Pi / 4));
    p.drive = db_to_linear(d.driveDb);
    p.threshold = db_to_linear(d.type == Type::Limiter ? d.ceilingDb : d.thresholdDb);
    p.slope = 1.0f - 1.0f / d.ratio;
    const auto time_constant = [sampleRate](float seconds) {
        return seconds > 0 ? std::exp(-1.0f / (seconds * sampleRate)) : 0.0f;
    };
    p.attack = time_constant(d.attackSeconds);
    p.release = time_constant(d.releaseSeconds);
    p.delayFrames = std::max(1.0f, std::round(d.delaySeconds * sampleRate));
    p.feedback = d.feedback;
    p.damping = d.damping;
    p.phaseIncrement = d.rateHz / sampleRate;
    p.depth = d.depth;
    p.width = d.width;
    return p;
}

// Only runs during a parameter change. The ramp is independent of block size.
void advance(State &s) noexcept {
    if (s.rampFrames == 0)
        return;
    if (--s.rampFrames == 0) {
        s.current = s.target;
        return;
    }
    const float t = 1.0f / (s.rampFrames + 1);
    auto &p = s.current;
    const auto &end = s.target;
    const auto ramp = [t](auto &x, auto y) { x += (y - x) * t; };
    for (std::size_t i = 0; i < p.biquad.size(); ++i)
        ramp(p.biquad[i], end.biquad[i]);
    ramp(p.mix, end.mix);
    ramp(p.gain, end.gain);
    ramp(p.left, end.left);
    ramp(p.right, end.right);
    ramp(p.drive, end.drive);
    ramp(p.threshold, end.threshold);
    ramp(p.slope, end.slope);
    ramp(p.attack, end.attack);
    ramp(p.release, end.release);
    ramp(p.delayFrames, end.delayFrames);
    ramp(p.feedback, end.feedback);
    ramp(p.damping, end.damping);
    ramp(p.phaseIncrement, end.phaseIncrement);
    ramp(p.depth, end.depth);
    ramp(p.width, end.width);
}

float blend(float dry, float wet, float mix) noexcept {
    return clean((1 - mix) * dry + mix * wet);
}

float lfo(State &s) noexcept {
    const auto wave = static_cast<float>(std::sin(2 * Pi * s.phase));
    s.phase += s.current.phaseIncrement;
    s.phase -= std::floor(s.phase);
    return wave;
}

void dynamics(State &s, float *frame, const float *key, std::uint32_t channels) noexcept {
    const auto type = s.desc.type;
    const auto &p = s.current;
    float peak = 0;
    if (type == Type::Limiter || !key)
        key = frame;
    for (std::uint32_t ch = 0; ch < channels; ++ch)
        peak = std::max(peak, std::abs(clean(key[ch])));

    float desired = 1;
    if (type == Type::NoiseGate)
        desired = peak >= p.threshold ? 1 : 0;
    else if (peak > p.threshold)
        desired = type == Type::Limiter ? p.threshold / peak
                                        : std::pow(p.threshold / peak, p.slope);

    const bool attack = type == Type::NoiseGate ? desired > s.envelope : desired < s.envelope;
    const float coefficient = !attack ? p.release : type == Type::Limiter ? 0 : p.attack;
    s.envelope = clean(desired + coefficient * (s.envelope - desired));
    const auto gain = type == Type::Compressor ? s.envelope * p.gain : s.envelope;
    for (std::uint32_t ch = 0; ch < channels; ++ch)
        frame[ch] = blend(frame[ch], frame[ch] * gain, p.mix);
}

struct Tap {
    std::size_t first{}, second{};
    float fraction{};
    float read(const float *line, std::uint32_t channel) const noexcept {
        return line[first + channel] * (1 - fraction) + line[second + channel] * fraction;
    }
};

Tap delay_tap(const State &s, float frames, std::uint32_t channels) noexcept {
    const auto length = s.delayCapacityFrames;
    frames = std::clamp(frames, 1.0f, static_cast<float>(length - 1));
    const auto whole = static_cast<std::size_t>(frames);
    const auto i = (s.cursor >= whole ? s.cursor : s.cursor + length) - whole;
    return {i * channels, (i ? i - 1 : length - 1) * channels, frames - whole};
}

void delay(State &s, float *frame, std::uint32_t channels, float sampleRate) noexcept {
    const auto &p = s.current;
    auto a = delay_tap(s, p.delayFrames, channels);
    auto b = a;
    if (s.desc.type != Type::Delay) {
        const bool chorus = s.desc.type == Type::Chorus;
        const float center = sampleRate * (chorus ? 0.016f : 0.0025f);
        const float offset = center * (chorus ? 0.75f : 0.90f) * p.depth * lfo(s);
        a = delay_tap(s, center + offset, channels);
        b = delay_tap(s, center - offset, channels);
    }
    auto *line = s.delayBuffer.get();
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
        const auto echo = ((ch & 1) ? b : a).read(line, ch);
        line[s.cursor * channels + ch] = clean(frame[ch] + echo * p.feedback);
        frame[ch] = blend(frame[ch], echo, p.mix);
    }
    if (++s.cursor == s.delayCapacityFrames)
        s.cursor = 0;
}

// Four independently delayed, damped feedback paths. The normalized Hadamard
// transform conserves energy, so |feedback| < 1 yields a decaying tail.
void reverb(State &s, float *frame, std::uint32_t channels) noexcept {
    const auto &p = s.current;
    constexpr float pathLengths[]{0.1231f, 0.1573f, 0.1795f, 0.2117f};
    const auto stride = s.delayCapacityFrames * channels;
    Tap taps[4];
    for (unsigned i = 0; i < 4; ++i)
        taps[i] = delay_tap(s, pathLengths[i] * p.delayFrames, channels);
    auto *line = s.delayBuffer.get();
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
        float echo[4];
        for (unsigned i = 0; i < 4; ++i) {
            auto &history = s.reflections[i * MaxAudioChannels + ch];
            const auto sample = taps[i].read(line + stride * i, ch);
            history = clean(sample + p.damping * (history - sample));
            echo[i] = history;
        }
        const auto sum = echo[0] + echo[1], difference = echo[0] - echo[1];
        const auto otherSum = echo[2] + echo[3], otherDifference = echo[2] - echo[3];
        const float feedback[]{sum + otherSum, difference + otherDifference, sum - otherSum,
                               difference - otherDifference};
        const float sign = (ch & 1) ? -1.0f : 1.0f;
        for (unsigned i = 0; i < 4; ++i) {
            const auto input = (i == 3 ? sign : 1.0f) * frame[ch];
            line[s.cursor * channels + ch + stride * i] =
                clean(0.5f * (input + p.feedback * feedback[i]));
        }
        frame[ch] = blend(frame[ch], 0.5f * (sum + echo[2] + sign * echo[3]), p.mix);
    }
    if (++s.cursor == s.delayCapacityFrames)
        s.cursor = 0;
}

void insert(State &s, AudioRealtimeBuffer &buffer, const float *sidechain) noexcept {
    const auto channels = buffer.format.channels;
    const auto &p = s.current;
    for (std::uint32_t i = 0; i < buffer.frames; ++i) {
        advance(s);
        auto *frame = buffer.frame(i);
        switch (s.desc.type) {
        case Type::Gain:
        case Type::MakeUpGain:
        case Type::Tremolo: {
            const auto gain = s.desc.type == Type::Tremolo ? 1 - p.depth * (1 - lfo(s)) * 0.5f
                                                           : p.gain;
            const auto level = (1 - p.mix) + p.mix * gain;
            for (std::uint32_t ch = 0; ch < channels; ++ch)
                frame[ch] = clean(frame[ch] * level);
            break;
        }
        case Type::Pan:
            if (channels >= 2) {
                frame[0] = blend(frame[0], frame[0] * p.left, p.mix);
                frame[1] = blend(frame[1], frame[1] * p.right, p.mix);
            }
            break;
        case Type::StereoWidth:
            if (channels >= 2) {
                const auto mid = (frame[0] + frame[1]) * 0.5f;
                const auto side = (frame[0] - frame[1]) * (0.5f * p.width);
                frame[0] = blend(frame[0], mid + side, p.mix);
                frame[1] = blend(frame[1], mid - side, p.mix);
            }
            break;
        case Type::LowPass:
        case Type::HighPass:
        case Type::BandPass:
        case Type::Notch:
        case Type::ParametricEq:
        case Type::LowShelf:
        case Type::HighShelf:
            for (std::uint32_t ch = 0; ch < channels; ++ch) {
                const auto &b = p.biquad;
                const auto y = b[0] * frame[ch] + s.z1[ch];
                s.z1[ch] = b[1] * frame[ch] - b[3] * y + s.z2[ch];
                s.z2[ch] = b[2] * frame[ch] - b[4] * y;
                if (std::abs(s.z1[ch]) < 1e-30 && std::abs(s.z2[ch]) < 1e-30)
                    s.z1[ch] = s.z2[ch] = 0;
                frame[ch] = blend(frame[ch], static_cast<float>(y), p.mix);
            }
            break;
        case Type::NoiseGate:
        case Type::Limiter:
        case Type::Compressor:
            dynamics(s, frame, sidechain ? sidechain + std::size_t(i) * channels : nullptr,
                     channels);
            break;
        case Type::Delay:
        case Type::Chorus:
        case Type::Flanger:
            delay(s, frame, channels, static_cast<float>(buffer.format.sampleRate));
            break;
        case Type::Reverb:
            reverb(s, frame, channels);
            break;
        case Type::Saturation:
        case Type::SoftClip:
        case Type::Distortion:
            for (std::uint32_t ch = 0; ch < channels; ++ch) {
                const float x = frame[ch] * p.drive;
                const float y = s.desc.type == Type::Saturation ? std::tanh(x)
                              : s.desc.type == Type::SoftClip   ? x / (1 + std::abs(x))
                                                                : std::clamp(x, -1.0f, 1.0f);
                frame[ch] = blend(frame[ch], y * p.gain, p.mix);
            }
            break;
        default:
            break;
        }
    }
}

void custom_insert(State &s, AudioRealtimeBuffer &buffer, const float *sidechain) noexcept {
    // Fixed stack scratch supports arbitrary block sizes without heap traffic.
    constexpr std::uint32_t block = 64;
    float scratch[block * MaxAudioChannels];
    const auto channels = buffer.format.channels;
    for (std::uint32_t i = 0; i < buffer.frames;) {
        const auto frames = std::min(block, buffer.frames - i);
        auto *dry = buffer.frame(i);
        std::copy_n(dry, frames * channels, scratch);
        AudioRealtimeBuffer wet{buffer.format, scratch, frames, frames};
        s.processor->process(wet, sidechain ? sidechain + std::size_t(i) * channels : nullptr);
        for (std::uint32_t f = 0; f < frames; ++f) {
            advance(s);
            for (std::uint32_t ch = 0; ch < channels; ++ch) {
                const auto index = f * channels + ch;
                dry[index] = blend(dry[index], clean(scratch[index]), s.current.mix);
            }
        }
        i += frames;
    }
}
} // namespace

bool AudioEffectParameterInfo::applies_to(AudioEffectType type) const noexcept {
    return type < Type::Count && (typeMask & bit(type)) != 0;
}

const char *audio_effect_name(AudioEffectType type) noexcept {
    constexpr const char *names[]{
        "Gain", "Pan", "LowPass", "HighPass", "Compressor", "Limiter", "Delay", "Reverb",
        "ParametricEq", "LowShelf", "HighShelf", "BandPass", "Notch", "NoiseGate",
        "Saturation", "SoftClip", "Distortion", "Chorus", "Flanger", "Tremolo",
        "StereoWidth", "MakeUpGain", "Custom"};
    static_assert(std::size(names) == static_cast<unsigned>(Type::Count));
    return type < Type::Count ? names[static_cast<unsigned>(type)] : "Unknown";
}

const std::vector<AudioEffectParameterInfo> &audio_effect_parameters() {
    static const std::vector<AudioEffectParameterInfo> table(std::begin(Parameters),
                                                            std::end(Parameters));
    return table;
}

std::size_t audio_effect_delay_bytes(AudioEffectType type, AudioFormat format) noexcept {
    if (!valid_format(format))
        return 0;
    const auto lines = type == Type::Reverb ? 4u : 1u;
    return delay_capacity(type, format.sampleRate) * format.channels * lines * sizeof(float);
}

bool operator==(const AudioEffectDesc &lhs, const AudioEffectDesc &rhs) noexcept {
    if (lhs.type != rhs.type || lhs.bypass != rhs.bypass || lhs.name != rhs.name ||
        lhs.custom != rhs.custom)
        return false;
    for (const auto &p : Parameters)
        if (lhs.*p.member != rhs.*p.member)
            return false;
    return true;
}

void AudioEffectChain::set_format(AudioFormat format) {
    AudioEffectChain replacement(format);
    replacement.effects_.reserve(effects_.size());
    for (const auto &effect : effects_)
        replacement.add(effect.desc);
    *this = std::move(replacement);
}

void AudioEffectChain::prepare_state(EffectState &s) {
    if (!valid_format(format_) || s.desc.type >= Type::Count) {
        prepared_ = false;
        return;
    }
    for (const auto &p : Parameters) {
        auto &value = s.desc.*p.member;
        value = std::isfinite(value) ? std::clamp(value, p.minimum, p.maximum) : p.defaultValue;
    }
    const auto rate = format_.sampleRate;
    s.current = s.target = prepare_coefficients(s.desc, static_cast<float>(rate));
    if (s.desc.type == Type::NoiseGate)
        s.envelope = 0;
    if (s.desc.type == Type::Custom) {
        if (s.desc.custom)
            s.processor = s.desc.custom->create(format_, s.desc);
        if (!s.processor)
            prepared_ = false;
        return;
    }

    s.delayCapacityFrames = delay_capacity(s.desc.type, rate);
    if (s.delayCapacityFrames) {
        const auto samples = audio_effect_delay_bytes(s.desc.type, format_) / sizeof(float);
        s.delayBuffer = std::make_unique<float[]>(samples);
    }
}

void AudioEffectChain::clear() {
    effects_.clear();
    prepared_ = true;
}

void AudioEffectChain::add(AudioEffectDesc effect) {
    EffectState state;
    state.desc = std::move(effect);
    prepare_state(state);
    effects_.push_back(std::move(state));
}

bool AudioEffectChain::ready() const noexcept {
    return prepared_ && valid_format(format_);
}

void AudioEffectChain::reset() noexcept {
    for (auto &s : effects_) {
        s.cursor = 0;
        s.phase = 0;
        s.envelope = s.desc.type == Type::NoiseGate ? 0 : 1;
        s.z1.fill(0);
        s.z2.fill(0);
        s.reflections.fill(0);
        s.current = s.target;
        s.rampFrames = 0;
        s.transferred = false;
        if (s.delayBuffer) {
            const auto samples = audio_effect_delay_bytes(s.desc.type, format_) / sizeof(float);
            std::fill_n(s.delayBuffer.get(), samples, 0.0f);
        }
        if (s.processor)
            s.processor->reset();
    }
}

void AudioEffectChain::inherit_state(AudioEffectChain &previous) noexcept {
    if (this == &previous || !ready() || !previous.ready() ||
        format_.channels != previous.format_.channels ||
        format_.sampleRate != previous.format_.sampleRate ||
        format_.layout != previous.format_.layout)
        return;

    for (std::size_t i = 0; i < effects_.size(); ++i) {
        auto &s = effects_[i];
        const auto matches = [&](const State &old) {
            return !old.transferred && old.desc.type == s.desc.type && old.desc.name == s.desc.name;
        };
        auto &old = previous.effects_;
        State *source = i < old.size() && matches(old[i]) ? &old[i] : nullptr;
        if (!source && !s.desc.name.empty()) {
            const auto found = std::find_if(old.begin(), old.end(), matches);
            if (found != old.end())
                source = &*found;
        }
        if (!source)
            continue;
        source->transferred = true;
        const bool unchanged = s.desc == source->desc;
        if (unchanged)
            s.processor.swap(source->processor);
        s.delayBuffer.swap(source->delayBuffer);
        s.cursor = source->cursor;
        s.phase = source->phase;
        s.envelope = source->envelope;
        s.z1 = source->z1;
        s.z2 = source->z2;
        s.reflections = source->reflections;
        s.rampFrames = unchanged ? source->rampFrames
                                 : static_cast<std::uint32_t>(std::round(
                                       s.desc.smoothingSeconds * format_.sampleRate));
        s.current = s.rampFrames ? source->current : s.target;
    }
}

bool AudioEffectChain::process(AudioPcmBuffer &buffer) {
    if (!ready() || !buffer.valid() || buffer.format.channels != format_.channels ||
        buffer.format.sampleRate != format_.sampleRate)
        return false;
    std::size_t offset = 0;
    while (offset < buffer.frame_count()) {
        const auto frames = static_cast<std::uint32_t>(std::min<std::size_t>(
            buffer.frame_count() - offset, std::numeric_limits<std::uint32_t>::max()));
        AudioRealtimeBuffer view{format_, buffer.samples.data() + offset * format_.channels, frames,
                                 frames};
        if (!process(view))
            return false;
        offset += frames;
    }
    return true;
}

bool AudioEffectChain::process(AudioRealtimeBuffer &buffer) noexcept {
    return process(buffer, nullptr);
}

bool AudioEffectChain::process(AudioRealtimeBuffer &buffer, const float *sidechain) noexcept {
    if (!ready() || !buffer.valid() || buffer.format.channels != format_.channels ||
        buffer.format.sampleRate != format_.sampleRate)
        return false;
    if (effects_.empty())
        return true;
    const auto samples = std::size_t(buffer.frames) * format_.channels;
    for (std::size_t i = 0; i < samples; ++i)
        buffer.samples[i] = clean(buffer.samples[i]);
    for (auto &s : effects_) {
        // Keep delay lines, filters, envelopes and LFOs current while inaudible.
        // A fully bypassed custom processor receives no callbacks.
        constexpr auto stateful = Filters | Dynamics | bit(Type::Limiter) | Echoes | Lfo;
        if (!s.rampFrames && !s.current.mix && !(bit(s.desc.type) & stateful))
            continue;
        if (!s.rampFrames && (s.desc.type == Type::Gain || s.desc.type == Type::MakeUpGain)) {
            const auto gain = (1 - s.current.mix) + s.current.mix * s.current.gain;
            if (gain != 1)
                for (std::size_t i = 0; i < samples; ++i)
                    buffer.samples[i] = clean(buffer.samples[i] * gain);
            continue;
        }
        if (s.processor)
            custom_insert(s, buffer, sidechain);
        else
            insert(s, buffer, sidechain);
    }
    return true;
}

float AudioEffectChain::latency_seconds() const noexcept {
    // Legacy nominal delay estimate, not a dry-path compensation requirement.
    float latency = 0;
    for (const auto &s : effects_)
        if ((s.desc.type == Type::Delay || s.desc.type == Type::Reverb) && s.target.mix > 0)
            latency += s.desc.delaySeconds;
    return latency;
}

bool mix_add(AudioPcmBuffer &destination, const AudioPcmBuffer &source, float gain) {
    if (!destination.valid() || !source.valid() || !std::isfinite(gain) ||
        destination.format.channels != source.format.channels ||
        destination.format.sampleRate != source.format.sampleRate)
        return false;
    const auto count = std::min(destination.samples.size(), source.samples.size());
    for (std::size_t i = 0; i < count; ++i)
        destination.samples[i] += source.samples[i] * gain;
    return true;
}

bool convert_channels(const AudioPcmBuffer &source, AudioPcmBuffer &destination) {
    if (!source.valid() || destination.format.channels == 0 ||
        source.format.channels > MaxAudioChannels || destination.format.channels > MaxAudioChannels ||
        source.frame_count() > destination.samples.max_size() / destination.format.channels ||
        destination.format.sampleRate != source.format.sampleRate)
        return false;
    destination.resize_frames(source.frame_count());
    const auto in = source.format.channels;
    const auto out = destination.format.channels;
    for (std::size_t frame = 0; frame < source.frame_count(); ++frame) {
        if (in == out) {
            for (std::size_t channel = 0; channel < out; ++channel)
                destination.samples[frame * out + channel] = source.samples[frame * in + channel];
        } else if (out == 1) {
            float sum = 0.0f;
            for (std::size_t channel = 0; channel < in; ++channel)
                sum += source.samples[frame * in + channel];
            destination.samples[frame] = sum / static_cast<float>(in);
        } else {
            for (std::size_t channel = 0; channel < out; ++channel)
                destination.samples[frame * out + channel] =
                    source
                        .samples[frame * in + std::min(channel, static_cast<std::size_t>(in - 1))];
        }
    }
    return true;
}

bool resample_linear(const AudioPcmBuffer &source, AudioPcmBuffer &destination,
                     std::uint32_t sampleRate) {
    if (!source.valid() || source.frame_count() == 0 || sampleRate == 0 ||
        source.format.channels > MaxAudioChannels || sampleRate > 768000 ||
        source.frame_count() > std::numeric_limits<std::uint32_t>::max())
        return false;
    if (&source == &destination) {
        AudioPcmBuffer result;
        if (!resample_linear(source, result, sampleRate))
            return false;
        destination = std::move(result);
        return true;
    }
    const auto frames = (std::uint64_t(source.frame_count()) * sampleRate +
                         source.format.sampleRate - 1) / source.format.sampleRate;
    if (frames > destination.samples.max_size() / source.format.channels)
        return false;
    destination.format = source.format;
    destination.format.sampleRate = sampleRate;
    const auto outputFrames = static_cast<std::size_t>(frames);
    destination.resize_frames(outputFrames);
    const auto channels = source.format.channels;
    for (std::size_t frame = 0; frame < outputFrames; ++frame) {
        const auto sourcePosition =
            static_cast<double>(frame) * source.format.sampleRate / sampleRate;
        const auto lower = std::min<std::size_t>(static_cast<std::size_t>(sourcePosition),
                                                 source.frame_count() - 1);
        const auto upper = std::min(lower + 1, source.frame_count() - 1);
        const auto weight = static_cast<float>(sourcePosition - lower);
        for (std::size_t channel = 0; channel < channels; ++channel)
            destination.samples[frame * channels + channel] =
                source.samples[lower * channels + channel] * (1.0f - weight) +
                source.samples[upper * channels + channel] * weight;
    }
    return true;
}

void apply_gain(AudioPcmBuffer &buffer, float gain) {
    for (auto &sample : buffer.samples)
        sample *= gain;
}
void hard_clip(AudioPcmBuffer &buffer, float limit) {
    limit = std::max(std::abs(limit), 0.0001f);
    for (auto &sample : buffer.samples)
        sample = std::clamp(sample, -limit, limit);
}
} // namespace shinkou::audio
