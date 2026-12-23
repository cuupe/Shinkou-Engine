#pragma once

#include "shinkou/audio/AudioCodec.h"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <stdexcept>

inline void check_audio_codec() {
    using namespace shinkou::audio;
    namespace fs = std::filesystem;
    const auto require = [](bool valid) {
        if (!valid)
            throw std::runtime_error("audio codec check failed");
    };

    AudioPcmBuffer source;
    source.format = {AudioSampleFormat::Float32, AudioChannelLayout::Mono, 1, 48000};
    source.samples = {-1.0f, -0.25f, 0.0f, 0.5f, 1.0f};
    const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir = fs::temp_directory_path() / ("shinkou-codec-" + std::to_string(id));
    require(fs::create_directory(dir));
    struct Scratch {
        fs::path file;
        ~Scratch() {
            std::error_code ec;
            fs::remove(file, ec);
            fs::remove(file.parent_path(), ec);
        }
    } scratch{dir / "pcm test.wav"};
    AudioDecodeOptions native;
    native.preserveNativeChannels = true;
    AudioPcmBuffer decoded;
    AudioEncodeOptions encoding;
    encoding.channels = 1;
    for (const auto type : {AudioSampleFormat::Int16, AudioSampleFormat::Int24,
                            AudioSampleFormat::Int32, AudioSampleFormat::Float32}) {
        encoding.sampleFormat = type;
        require(AudioCodec::encode_wav(scratch.file, source, encoding).success);
        require(AudioCodec::decode(scratch.file, decoded, native).success);
        require(decoded.format.channels == 1 && decoded.frame_count() == source.frame_count());
        for (std::size_t i = 0; i < source.samples.size(); ++i)
            require(std::abs(decoded.samples[i] - source.samples[i]) <= 1.0f / 32768.0f);
        if (type == AudioSampleFormat::Int24)
            require(fs::file_size(scratch.file) == 44 + 15 + 1); // odd data, padded RIFF
    }
    source.format = {AudioSampleFormat::Float32, AudioChannelLayout::FivePointOne, 6, 48000};
    source.samples = {0, 0, 0.5f, 1, 0, 0};
    encoding.channels = 6;
    require(AudioCodec::encode_wav(scratch.file, source, encoding).success);
    require(AudioCodec::decode(scratch.file, decoded, native).success);
    require(decoded.format.layout == AudioChannelLayout::FivePointOne &&
            decoded.samples == source.samples);
    require(AudioCodec::convert(decoded, decoded).success);
    require(decoded.samples.size() == 2 && std::abs(decoded.samples[0] - 0.353553f) < 1e-5f &&
            decoded.samples[0] == decoded.samples[1]); // center fold, no LFE
    native.maxPcmBytes = 4;
    require(!AudioCodec::decode(scratch.file, decoded, native).success);
    fs::resize_file(scratch.file, 16);
    require(!AudioCodec::decode(scratch.file, decoded).success && decoded.samples.size() == 2);

    AudioDecodeOptions conversion;
    conversion.channelMatrix = {0, 1, 1, 0};
    decoded.samples = {0.25f, 0.75f};
    require(AudioCodec::convert(decoded, decoded, conversion).success);
    require(decoded.samples[0] == 0.75f && decoded.samples[1] == 0.25f);
    conversion.channelMatrix[0] = std::numeric_limits<float>::infinity();
    require(!AudioCodec::convert(decoded, decoded, conversion).success);
    conversion.channelMatrix.clear();
    conversion.outputFormat.sampleRate = 24000;
    decoded.resize_frames(192);
    for (unsigned i = 0; i < 192; ++i) {
        decoded.frame(i)[0] = (i % 2 == 0) ? 1.0f : -1.0f;
        decoded.frame(i)[1] = 0.25f;
    }
    require(AudioCodec::convert(decoded, decoded, conversion).success);
    require(decoded.frame_count() == 96 && std::abs(decoded.frame(48)[0]) < 0.001f &&
            std::abs(decoded.frame(48)[1] - 0.25f) < 1e-5f);
}
