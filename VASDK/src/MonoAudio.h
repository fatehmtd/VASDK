#pragma once

#include "VASDK/AudioSIMD.h"
#include "VASDK/CommonAudioUtils.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace va {
namespace audio {
namespace detail {

/// PCM in any format and channel count as mono in [-1, 1]. `samples` and `mono` are the caller's to
/// reuse; the result is one of them.
inline const std::vector<float>& toMono(const char* data, size_t bytes, const AudioConfig& format,
                                        std::vector<float>& samples, std::vector<float>& mono) {
    const int channels = format.channels;
    const int frameBytes = format.getSampleSizeInBytes();
    if (frameBytes <= 0 || format.sampleRate <= 0) {
        mono.clear();
        return mono;
    }
    const size_t frames = bytes / static_cast<size_t>(frameBytes);
    const size_t count = frames * static_cast<size_t>(channels);
    samples.resize(count);
    switch (format.format) {
    case AudioFormat::BYTE:
        AudioSIMD::convertByteToFloat(reinterpret_cast<const uint8_t*>(data), samples.data(), count);
        break;
    case AudioFormat::INT:
        AudioSIMD::convertInt32ToFloat(reinterpret_cast<const int32_t*>(data), samples.data(), count);
        break;
    case AudioFormat::FLOAT:
        std::copy_n(reinterpret_cast<const float*>(data), count, samples.data());
        break;
    default:
        AudioSIMD::convertInt16ToFloat(reinterpret_cast<const int16_t*>(data), samples.data(), count);
        break;
    }
    if (channels == 1) return samples;
    mono.assign(frames, 0.0f);
    for (size_t i = 0; i < count; ++i) mono[i / static_cast<size_t>(channels)] += samples[i] / static_cast<float>(channels);
    return mono;
}

/// Mono in [-1, 1] as PCM in `format`, the same in every channel.
inline std::vector<char> fromMono(const std::vector<float>& mono, const AudioConfig& format) {
    const size_t channels = static_cast<size_t>(std::max(1, format.channels));
    std::vector<float> samples(mono.size() * channels);
    for (size_t i = 0; i < samples.size(); ++i) samples[i] = mono[i / channels];
    std::vector<char> pcm(mono.size() * static_cast<size_t>(format.getSampleSizeInBytes()));
    switch (format.format) {
    case AudioFormat::BYTE:
        // Around 128, as toMono reads it (convertFloatToUint8's silence is 127)
        std::transform(samples.begin(), samples.end(), reinterpret_cast<uint8_t*>(pcm.data()),
                       [](float sample) { return static_cast<uint8_t>(128.0f + std::clamp(sample, -1.0f, 1.0f) * 127.0f); });
        break;
    case AudioFormat::INT:
        AudioSIMD::convertFloatToInt32(samples.data(), reinterpret_cast<int32_t*>(pcm.data()), samples.size());
        break;
    case AudioFormat::FLOAT:
        std::copy(samples.begin(), samples.end(), reinterpret_cast<float*>(pcm.data()));
        break;
    default:
        AudioSIMD::convertFloatToInt16(samples.data(), reinterpret_cast<int16_t*>(pcm.data()), samples.size());
        break;
    }
    return pcm;
}

} // namespace detail
} // namespace audio
} // namespace va
