#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <lame/lame.h>

#include "foundation/result.hpp"

/// <summary>
/// Sample encoders shared by the in-process speech runtimes (sherpa_onnx, zonos3).
/// </summary>
namespace inferdeck::native_runtimes::speech_audio {

inline void append16(std::vector<std::byte>& output, std::uint16_t value)
{
    output.push_back(static_cast<std::byte>(value & 0xff));
    output.push_back(static_cast<std::byte>((value >> 8) & 0xff));
}

inline void append32(std::vector<std::byte>& output, std::uint32_t value)
{
    append16(output, static_cast<std::uint16_t>(value & 0xffff));
    append16(output, static_cast<std::uint16_t>(value >> 16));
}

inline std::vector<std::byte> pcm16(const float* samples, std::size_t count)
{
    std::vector<std::byte> output;
    output.reserve(count * 2);
    for (std::size_t index = 0; index < count; ++index)
    {
        const auto value = static_cast<std::int16_t>(
            std::lrint(std::clamp(samples[index], -1.0f, 1.0f) * 32767.0f));
        append16(output, static_cast<std::uint16_t>(value));
    }
    return output;
}

/// <summary>Wraps mono 16-bit PCM in a WAV header.</summary>
inline std::vector<std::byte> wave(const std::vector<std::byte>& pcm, int sample_rate)
{
    std::vector<std::byte> output;
    output.reserve(44 + pcm.size());
    for (char value : std::string("RIFF")) output.push_back(static_cast<std::byte>(value));
    append32(output, static_cast<std::uint32_t>(36 + pcm.size()));
    for (char value : std::string("WAVEfmt ")) output.push_back(static_cast<std::byte>(value));
    append32(output, 16);
    append16(output, 1);
    append16(output, 1);
    append32(output, static_cast<std::uint32_t>(sample_rate));
    append32(output, static_cast<std::uint32_t>(sample_rate * 2));
    append16(output, 2);
    append16(output, 16);
    for (char value : std::string("data")) output.push_back(static_cast<std::byte>(value));
    append32(output, static_cast<std::uint32_t>(pcm.size()));
    output.insert(output.end(), pcm.begin(), pcm.end());
    return output;
}

/// <summary>
/// Incremental mono 128 kbit/s MP3 encoder. Call append for each block of
/// samples, then finish once for the frames LAME still holds.
/// </summary>
class Mp3Encoder
{
public:
    explicit Mp3Encoder(int sample_rate) : encoder_(lame_init(), lame_close)
    {
        ready_ = encoder_ && sample_rate > 0 &&
            lame_set_in_samplerate(encoder_.get(), sample_rate) >= 0 &&
            lame_set_num_channels(encoder_.get(), 1) >= 0 &&
            lame_set_brate(encoder_.get(), 128) >= 0 &&
            lame_set_quality(encoder_.get(), 2) >= 0 &&
            lame_init_params(encoder_.get()) >= 0;
    }

    foundation::Result<std::vector<std::byte>> append(const float* samples, std::size_t count)
    {
        if (!ready_) return failure("MP3 encoder initialization failed");
        std::vector<std::byte> output;
        for (std::size_t offset = 0; offset < count; offset += kBlockSamples)
        {
            const int size = static_cast<int>(std::min(kBlockSamples, count - offset));
            const int encoded = lame_encode_buffer_ieee_float(
                encoder_.get(), samples + offset, nullptr, size, buffer_.data(),
                static_cast<int>(buffer_.size()));
            if (encoded < 0) return failure("MP3 encoding failed");
            take(output, encoded);
        }
        return foundation::Ok(std::move(output));
    }

    foundation::Result<std::vector<std::byte>> finish()
    {
        if (!ready_) return failure("MP3 encoder initialization failed");
        const int flushed = lame_encode_flush(
            encoder_.get(), buffer_.data(), static_cast<int>(buffer_.size()));
        if (flushed < 0) return failure("MP3 encoding finalization failed");
        std::vector<std::byte> output;
        take(output, flushed);
        return foundation::Ok(std::move(output));
    }

private:
    static constexpr std::size_t kBlockSamples = 8192;

    static foundation::Result<std::vector<std::byte>> failure(const char* message)
    {
        return foundation::Err<std::vector<std::byte>>(foundation::ErrorCode::Internal, message);
    }

    void take(std::vector<std::byte>& output, int size) const
    {
        const auto* begin = reinterpret_cast<const std::byte*>(buffer_.data());
        output.insert(output.end(), begin, begin + size);
    }

    std::unique_ptr<lame_global_flags, decltype(&lame_close)> encoder_;
    std::array<unsigned char, 17440> buffer_{};
    bool ready_{false};
};

}
