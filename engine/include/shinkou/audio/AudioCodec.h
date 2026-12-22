#pragma once

#include "shinkou/audio/AudioDSP.h"
#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace shinkou::audio {

enum class AudioResampleQuality : std::uint8_t { Linear, WindowedSinc };

struct AudioDecodeOptions {
    AudioFormat outputFormat{};
    // Retain both the source channel count and rate. Otherwise a zero in
    // either output field independently requests the source value.
    bool preserveNativeChannels{false};
    AudioResampleQuality resampleQuality{AudioResampleQuality::WindowedSinc};
    // Optional row-major gain matrix [output channel][input channel].
    // Empty selects speaker-aware routing in WAVE channel order.
    std::vector<float> channelMatrix{};
    // Bound each decoded or converted float buffer, including unknown lengths.
    std::size_t maxPcmBytes{512u * 1024u * 1024u};
};

struct AudioEncodeOptions {
    AudioSampleFormat sampleFormat{AudioSampleFormat::Int16};
    AudioChannelLayout layout{AudioChannelLayout::Stereo};
    std::uint32_t channels{2};
    std::uint32_t sampleRate{48000};
    AudioResampleQuality resampleQuality{AudioResampleQuality::WindowedSinc};
    std::vector<float> channelMatrix{};
    bool dither{false}; // deterministic triangular dither for integer WAV output
};

struct AudioTranscodeOptions {
    std::filesystem::path input{};
    std::filesystem::path output{};
    AudioEncodeOptions encoding{};
    bool overwrite{false};
};

struct AudioCodecResult {
    bool success{false};
    std::string error{};
};

class AudioCodec final {
  public:
    // Offline operations. The output is always interleaved Float32 PCM and
    // remains unchanged on failure. In-place conversion is supported.
    static AudioCodecResult convert(const AudioPcmBuffer &input, AudioPcmBuffer &output,
                                    const AudioDecodeOptions &options = {});
    static AudioCodecResult decode(const std::filesystem::path &path, AudioPcmBuffer &output,
                                   const AudioDecodeOptions &options = {});
    static AudioCodecResult encode_wav(const std::filesystem::path &path,
                                       const AudioPcmBuffer &input,
                                       const AudioEncodeOptions &options = {});
    static AudioCodecResult
    transcode_ffmpeg(const AudioTranscodeOptions &options,
                     const std::filesystem::path &ffmpegExecutable = "ffmpeg");
};
} // namespace shinkou::audio
