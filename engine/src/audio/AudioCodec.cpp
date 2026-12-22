#include "shinkou/audio/AudioCodec.h"
#include "AudioCodecConversion.h"

#include <cstring>
#include <fstream>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif (defined(__unix__) || defined(__APPLE__)) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
#include <cerrno>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#if defined(SHINKOU_WITH_MINIAUDIO)
#include <miniaudio.h>
#endif

namespace shinkou::audio {
namespace {
AudioCodecResult failure(std::string message) {
    return {false, std::move(message)};
}
AudioCodecResult success() {
    return {true, {}};
}

AudioFormat output_format(AudioFormat source, const AudioDecodeOptions &options) {
    if (options.preserveNativeChannels)
        return source;
    auto target = options.outputFormat;
    if (!target.channels) {
        target.channels = source.channels;
        target.layout = source.layout;
    }
    if (!target.sampleRate)
        target.sampleRate = source.sampleRate;
    return target;
}

AudioCodecResult decode_compressed(const std::filesystem::path &path, AudioPcmBuffer &pcm,
                                   std::size_t limit) {
#if defined(SHINKOU_WITH_MINIAUDIO)
    ma_decoder decoder{};
    auto config = ma_decoder_config_init(ma_format_f32, 0, 0);
#ifdef _WIN32
    const auto result = ma_decoder_init_file_w(path.c_str(), &config, &decoder);
#else
    const auto result = ma_decoder_init_file(path.c_str(), &config, &decoder);
#endif
    if (result != MA_SUCCESS)
        return failure("cannot open audio decoder");
    const std::unique_ptr<ma_decoder, decltype(&ma_decoder_uninit)> cleanup(&decoder,
                                                                          ma_decoder_uninit);
    ma_uint32 channels{}, rate{};
    if (ma_decoder_get_data_format(&decoder, nullptr, &channels, &rate, nullptr, 0) != MA_SUCCESS ||
        !codec::valid_format(channels, rate))
        return failure("unsupported decoder output format");
    pcm.format = {AudioSampleFormat::Float32, codec::layout_for(channels), channels, rate};
    // Length is optional or approximate for some compressed formats.
    std::array<float, 4096> block;
    for (;;) {
        ma_uint64 frames = 0;
        const auto status = ma_decoder_read_pcm_frames(&decoder, block.data(),
                                                       block.size() / channels, &frames);
        if (status != MA_SUCCESS && status != MA_AT_END)
            return failure("audio decoder read failed");
        const auto samples = static_cast<std::size_t>(frames * channels);
        if (samples > limit / sizeof(float) - pcm.samples.size())
            return failure("decoded audio exceeds PCM byte limit");
        for (std::size_t i = 0; i < samples; ++i)
            block[i] = codec::finite_sample(block[i]);
        pcm.samples.insert(pcm.samples.end(), block.data(), block.data() + samples);
        if (status == MA_AT_END || !frames)
            break;
    }
    return pcm.samples.empty() ? failure("empty decoded audio") : success();
#else
    (void)path;
    (void)pcm;
    (void)limit;
    return failure("compressed audio decoding requires SHINKOU_WITH_MINIAUDIO");
#endif
}

using Byte = unsigned char;

std::uint32_t read_le(const Byte *data, unsigned bytes) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= std::uint32_t(data[i]) << (8 * i);
    return value;
}

void write_le(std::ostream &stream, std::uint32_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        stream.put(static_cast<char>((value >> (8 * i)) & 255u));
}

constexpr Byte SubformatSuffix[] = {0, 0, 16, 0, 128, 0, 0, 170, 0, 56, 155, 113};

float unpack_sample(const Byte *data, unsigned bytes, bool floating) {
    const auto raw = read_le(data, std::min(4u, bytes));
    if (floating) {
        if (bytes == 8) {
            const auto bits = raw | (std::uint64_t(read_le(data + 4, 4)) << 32);
            double sample;
            std::memcpy(&sample, &bits, sizeof(sample));
            return codec::finite_sample(sample);
        }
        float sample;
        std::memcpy(&sample, &raw, sizeof(sample));
        return codec::finite_sample(sample);
    }
    if (bytes == 1)
        return (static_cast<float>(raw) - 128.0f) / 128.0f;
    const auto sign = std::uint32_t(1) << (8 * bytes - 1);
    return static_cast<float>(std::int64_t(raw ^ sign) - sign) / static_cast<float>(sign);
}

AudioCodecResult decode_native(const std::filesystem::path &path, AudioPcmBuffer &pcm,
                               std::size_t limit) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream)
        return failure("unable to open audio file");
    const std::streamoff fileSize = stream.tellg();
    const auto read = [&](Byte *bytes, std::size_t count) {
        return bool(stream.read(reinterpret_cast<char *>(bytes), static_cast<std::streamsize>(count)));
    };
    stream.seekg(0);
    Byte header[12];
    if (!read(header, 12) || std::memcmp(header, "RIFF", 4) || std::memcmp(header + 8, "WAVE", 4))
        return decode_compressed(path, pcm, limit);

    const std::streamoff end = 8 + std::streamoff(read_le(header + 4, 4));
    if (end > fileSize)
        return failure("truncated WAV file");
    std::streamoff dataOffset = 0;
    unsigned dataSize = 0, bytes = 0;
    bool floating = false;
    for (std::streamoff pos = 12; pos + 8 <= end; ) {
        stream.seekg(pos);
        if (!read(header, 8))
            return failure("truncated WAV chunk header");
        const auto size = read_le(header + 4, 4);
        pos += 8;
        if (pos + size > end)
            return failure("truncated WAV chunk");
        if (!std::memcmp(header, "fmt ", 4)) {
            Byte fmt[40]{};
            if (size < 16 || !read(fmt, std::min(size, 40u)))
                return failure("invalid WAV format header");
            auto tag = read_le(fmt, 2);
            const auto channels = read_le(fmt + 2, 2);
            const auto rate = read_le(fmt + 4, 4);
            const auto bits = read_le(fmt + 14, 2);
            auto layout = codec::layout_for(channels);
            if (tag == 0xfffe) {
                if (size < 40 || read_le(fmt + 16, 2) < 22 || read_le(fmt + 18, 2) > bits)
                    return failure("invalid extended WAV format header");
                if (std::memcmp(fmt + 28, SubformatSuffix, sizeof(SubformatSuffix)))
                    return decode_compressed(path, pcm, limit);
                tag = read_le(fmt + 24, 4);
                const auto mask = read_le(fmt + 20, 4);
                if ((channels == 4 && mask != 0x33 && mask != 0x603) ||
                    (channels == 6 && mask != 0x3f && mask != 0x60f) ||
                    (channels == 8 && mask != 0x63f))
                    layout = AudioChannelLayout::Custom;
            }
            if (tag != 1 && tag != 3)
                return decode_compressed(path, pcm, limit);
            floating = tag == 3;
            bytes = bits / 8;
            if (!codec::valid_format(channels, rate) || !bytes || bits % 8 ||
                (floating ? (bytes != 4 && bytes != 8) : bytes > 4) ||
                read_le(fmt + 12, 2) != channels * bytes)
                return failure("unsupported WAV PCM layout");
            pcm.format = {AudioSampleFormat::Float32, layout, channels, rate};
        } else if (!std::memcmp(header, "data", 4) && !dataOffset) {
            dataOffset = pos;
            dataSize = size;
        }
        if (bytes && dataOffset)
            break;
        pos += size + std::streamoff(size & 1);
    }
    if (!bytes || !dataSize || dataSize % (pcm.format.channels * bytes))
        return failure("invalid or missing WAV sample data");
    const auto samples = dataSize / bytes;
    if (samples > limit / sizeof(float))
        return failure("decoded WAV exceeds PCM byte limit");
    stream.seekg(dataOffset);
    pcm.samples.resize(samples);
    std::array<Byte, 16384> block;
    for (std::size_t index = 0; index < samples; ) {
        const auto count = std::min(block.size() / bytes, samples - index);
        if (!read(block.data(), count * bytes))
            return failure("truncated WAV samples");
        for (std::size_t i = 0; i < count; ++i)
            pcm.samples[index + i] = unpack_sample(block.data() + i * bytes, bytes, floating);
        index += count;
    }
    return success();
}

unsigned sample_bytes(AudioSampleFormat format) {
    switch (format) {
    case AudioSampleFormat::Int16:
        return 2;
    case AudioSampleFormat::Int24:
        return 3;
    case AudioSampleFormat::Int32:
    case AudioSampleFormat::Float32:
        return 4;
    }
    return 0;
}

unsigned speaker_mask(AudioChannelLayout layout) {
    switch (layout) {
    case AudioChannelLayout::Quad:
        return 0x33;
    case AudioChannelLayout::FivePointOne:
        return 0x3f;
    case AudioChannelLayout::SevenPointOne:
        return 0x63f;
    default:
        return 0;
    }
}

struct Quantizer {
    std::uint32_t seed{0xc7fc89ab};
    double noise() {
        seed = seed * 1664525u + 1013904223u;
        return double(seed) / 4294967296.0;
    }
    std::uint32_t pack(float sample, unsigned bytes, const AudioEncodeOptions &options) {
        if (options.sampleFormat == AudioSampleFormat::Float32) {
            std::uint32_t bits;
            std::memcpy(&bits, &sample, sizeof(bits));
            return bits;
        }
        const double scale = std::uint32_t(1) << (bytes * 8 - 1);
        double value = sample * scale;
        if (options.dither) {
            value += noise();
            value -= noise();
        }
        return static_cast<std::uint32_t>(
            std::llround(std::clamp(value, -scale, scale - 1.0)));
    }
};

} // namespace

AudioCodecResult AudioCodec::convert(const AudioPcmBuffer &input, AudioPcmBuffer &output,
                                     const AudioDecodeOptions &options) {
    codec::Converter converter(input);
    if (!converter.prepare(output_format(input.format, options), options.resampleQuality,
                           options.channelMatrix))
        return failure("invalid PCM format or channel matrix");
    AudioPcmBuffer result;
    result.format = converter.format();
    if (converter.frames() > options.maxPcmBytes / sizeof(float) / result.format.channels)
        return failure("converted audio exceeds PCM byte limit");
    result.resize_frames(static_cast<std::size_t>(converter.frames()));
    for (std::size_t i = 0; i < result.frame_count(); ++i)
        converter.render(i, result.samples.data() + i * result.format.channels);
    output = std::move(result);
    return success();
}

AudioCodecResult AudioCodec::decode(const std::filesystem::path &path, AudioPcmBuffer &output,
                                    const AudioDecodeOptions &options) {
    AudioPcmBuffer native;
    const auto result = decode_native(path, native, options.maxPcmBytes);
    if (!result.success)
        return result;
    const auto target = output_format(native.format, options);
    if (target.channels == native.format.channels && target.sampleRate == native.format.sampleRate &&
        options.channelMatrix.empty()) {
        output = std::move(native);
        return success();
    }
    return convert(native, output, options);
}

AudioCodecResult AudioCodec::encode_wav(const std::filesystem::path &path,
                                        const AudioPcmBuffer &input,
                                        const AudioEncodeOptions &options) {
    const auto bytes = sample_bytes(options.sampleFormat);
    const auto channels = options.channels;
    codec::Converter converter(input);
    if (!bytes || !converter.prepare({options.sampleFormat, options.layout, channels,
                                      options.sampleRate},
                                     options.resampleQuality, options.channelMatrix))
        return failure("invalid WAV format or channel matrix");

    const bool floating = options.sampleFormat == AudioSampleFormat::Float32;
    const bool extended = channels > 2;
    const auto tag = floating ? 3u : 1u;
    const auto fmtSize = extended ? 40u : (floating ? 18u : 16u);
    const auto frameBytes = channels * bytes;
    const auto dataBytes = converter.frames() * frameBytes;
    const auto riffSize = 20 + fmtSize + (floating ? 12u : 0u) + dataBytes + (dataBytes & 1);
    if (riffSize > std::numeric_limits<std::uint32_t>::max())
        return failure("WAV exceeds RIFF size limit");

    std::ofstream stream(path, std::ios::binary);
    if (!stream)
        return failure("cannot open WAV output");
    stream.write("RIFF", 4);
    write_le(stream, static_cast<std::uint32_t>(riffSize), 4);
    stream.write("WAVEfmt ", 8);
    write_le(stream, fmtSize, 4);
    write_le(stream, extended ? 0xfffe : tag, 2);
    write_le(stream, channels, 2);
    write_le(stream, options.sampleRate, 4);
    write_le(stream, options.sampleRate * frameBytes, 4);
    write_le(stream, frameBytes, 2);
    write_le(stream, bytes * 8, 2);
    if (extended) {
        write_le(stream, 22, 2);
        write_le(stream, bytes * 8, 2);
        write_le(stream, speaker_mask(converter.format().layout), 4);
        write_le(stream, tag, 4);
        stream.write(reinterpret_cast<const char *>(SubformatSuffix), sizeof(SubformatSuffix));
    } else if (floating) {
        write_le(stream, 0, 2);
    }
    if (floating) {
        stream.write("fact", 4);
        write_le(stream, 4, 4);
        write_le(stream, static_cast<std::uint32_t>(converter.frames()), 4);
    }
    stream.write("data", 4);
    write_le(stream, static_cast<std::uint32_t>(dataBytes), 4);

    std::array<char, 16384> block;
    std::array<float, MaxAudioChannels> frame;
    Quantizer quantizer;
    for (std::uint64_t index = 0; index < converter.frames() && stream; ) {
        std::size_t used = 0;
        while (used + frameBytes <= block.size() && index < converter.frames()) {
            converter.render(index++, frame.data());
            for (unsigned i = 0; i < channels; ++i) {
                const auto value = quantizer.pack(frame[i], bytes, options);
                for (unsigned b = 0; b < bytes; ++b)
                    block[used++] = static_cast<char>((value >> (8 * b)) & 255u);
            }
        }
        stream.write(block.data(), static_cast<std::streamsize>(used));
    }
    if (dataBytes & 1)
        stream.put(0);
    stream.close();
    return stream ? success() : failure("failed to write WAV output");
}

AudioCodecResult AudioCodec::transcode_ffmpeg(const AudioTranscodeOptions &options,
                                              const std::filesystem::path &ffmpegExecutable) {
    if (options.input.empty() || options.output.empty() || ffmpegExecutable.empty())
        return failure("ffmpeg, input and output paths are required");
    const auto &encoding = options.encoding;
    if (!codec::valid_format(encoding.channels, encoding.sampleRate) ||
        !sample_bytes(encoding.sampleFormat))
        return failure("invalid ffmpeg output format");
    if (!encoding.channelMatrix.empty() || encoding.dither)
        return failure("custom matrices and dither require encode_wav");
    std::error_code ec;
    const auto input = std::filesystem::absolute(options.input, ec);
    if (ec)
        return failure("invalid input path");
    const auto output = std::filesystem::absolute(options.output, ec);
    if (ec)
        return failure("invalid output path");
    if (!options.overwrite && (std::filesystem::exists(output, ec) || ec))
        return failure("output already exists or is inaccessible");
    const auto codecName = encoding.sampleFormat == AudioSampleFormat::Int16 ? "pcm_s16le"
                           : encoding.sampleFormat == AudioSampleFormat::Int24 ? "pcm_s24le"
                           : encoding.sampleFormat == AudioSampleFormat::Int32 ? "pcm_s32le"
                                                                                : "pcm_f32le";
    // Separate arguments prevent shell interpretation of asset filenames.
    std::filesystem::path args[] = {
        ffmpegExecutable, "-nostdin", "-hide_banner", "-loglevel", "error",
        options.overwrite ? "-y" : "-n", "-i", input, "-vn", "-ar",
        std::to_string(encoding.sampleRate), "-ac", std::to_string(encoding.channels),
        "-c:a", codecName, output};
    for (const auto &arg : args)
        if (arg.native().find(std::filesystem::path::value_type{}) != std::string::npos)
            return failure("invalid ffmpeg argument");
#if defined(_WIN32)
    std::wstring command;
    for (const auto &arg : args) {
        if (arg.native().find(L'"') != std::wstring::npos || arg.native().back() == L'\\')
            return failure("invalid ffmpeg path");
        if (!command.empty())
            command += L' ';
        command += L'"' + arg.native() + L'"';
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &startup, &child))
        return failure("unable to launch ffmpeg");
    CloseHandle(child.hThread);
    DWORD code{};
    const bool ok = WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                    GetExitCodeProcess(child.hProcess, &code) && code == 0;
    CloseHandle(child.hProcess);
    return ok ? success() : failure("ffmpeg transcoding failed");
#elif (defined(__unix__) || defined(__APPLE__)) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
    std::vector<char *> argv;
    for (const auto &arg : args)
        argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);
    pid_t child{};
    if (posix_spawnp(&child, argv[0], nullptr, nullptr, argv.data(), environ) != 0)
        return failure("unable to launch ffmpeg");
    int status{};
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return failure("unable to wait for ffmpeg");
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? success()
                                                        : failure("ffmpeg transcoding failed");
#else
    return failure("external transcoding unavailable on this platform");
#endif
}
} // namespace shinkou::audio
