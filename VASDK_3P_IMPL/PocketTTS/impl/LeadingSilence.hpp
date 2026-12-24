#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace va::thirdparty::tts {

/// Drops the silence before the first word, of a random length (up to a second) with this model.
/// Audio goes through it chunk by chunk; what it returns is what to play.
class LeadingSilence {
public:
    static constexpr float kSpeechLevel = 0.01f;       // -40 dBFS; the model's silence peaks near 0.002
    static constexpr std::size_t kKeptSamples = 4800;  // 200 ms at 24 kHz before the first sound: a soft one stays whole

    std::vector<float> trim(std::vector<float> audio) {
        if (_spoken || audio.empty()) return audio;
        _held.insert(_held.end(), audio.begin(), audio.end());
        const auto sound = std::find_if(_held.begin(), _held.end(), [](float sample) { return std::fabs(sample) >= kSpeechLevel; });
        _spoken = sound != _held.end();
        const auto before = static_cast<std::size_t>(sound - _held.begin());
        _held.erase(_held.begin(), _held.begin() + static_cast<std::ptrdiff_t>(before - std::min(before, kKeptSamples)));
        if (!_spoken) return {};
        return std::move(_held);
    }
    bool spoken() const { return _spoken; }

private:
    std::vector<float> _held;   // the latest silence, while nothing was said
    bool _spoken = false;
};

} // namespace va::thirdparty::tts
