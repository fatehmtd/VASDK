#include "VASDK/PlaybackReference.h"
#include "MonoAudio.h"

#include <algorithm>

namespace va {
namespace audio {

namespace {
constexpr size_t kLongestUnreadSeconds = 2;   // nobody reads: keep only the newest
constexpr size_t kCheckSeconds = 2;
constexpr size_t kSpareMs = 2;                // backlog kept for the threads' timing
} // namespace

PlaybackReference::PlaybackReference(const AudioConfig& playback, const AudioConfig& microphone)
    : _playback(playback), _microphone(microphone) {
    _resampler.reset(playback.sampleRate, microphone.sampleRate);
    _written.reserve(kLongestUnreadSeconds * playback.sampleRate * playback.getSampleSizeInBytes());
}

void PlaybackReference::write(const char* played, size_t bytes) {
    const size_t longest = kLongestUnreadSeconds * _playback.sampleRate * _playback.getSampleSizeInBytes();
    std::lock_guard<std::mutex> lock(_mutex);
    if (bytes > longest) {
        played += bytes - longest;
        bytes = longest;
    }
    if (_written.size() + bytes > longest)
        _written.erase(_written.begin(), _written.begin() + static_cast<std::ptrdiff_t>(_written.size() + bytes - longest));
    _written.insert(_written.end(), played, played + bytes);
}

void PlaybackReference::convertWritten() {
    _taken.clear();
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _taken.assign(_written.begin(), _written.end());   // a copy: _written keeps its memory for the device's thread
        _written.clear();
    }
    const auto& mono = detail::toMono(_taken.data(), _taken.size(), _playback, _interleaved, _mono);
    _resampled.clear();
    _resampler.process(mono.data(), mono.size(), _resampled);
    _waiting.insert(_waiting.end(), _resampled.begin(), _resampled.end());
}

std::shared_ptr<const std::vector<char>> PlaybackReference::read(size_t numSamples, size_t capturedSamples) {
    convertWritten();
    std::vector<float> samples(numSamples, 0.0f);
    auto drop = [this](size_t count) { _waiting.erase(_waiting.begin(), _waiting.begin() + static_cast<std::ptrdiff_t>(count)); };

    size_t silentFirst = 0;
    if (!_started) {
        // The newest played goes with the newest captured; what was captured before is silence
        capturedSamples = std::max(capturedSamples, numSamples);
        if (_waiting.size() > capturedSamples) drop(_waiting.size() - capturedSamples);
        silentFirst = std::min(numSamples, capturedSamples - _waiting.size());
        _started = silentFirst < numSamples;
    }
    const size_t count = std::min(numSamples - silentFirst, _waiting.size());
    std::copy_n(_waiting.begin(), count, samples.begin() + static_cast<std::ptrdiff_t>(silentFirst));
    drop(count);

    _leastWaiting = std::min(_leastWaiting, _waiting.size());
    _samplesSinceCheck += numSamples;
    if (_samplesSinceCheck >= kCheckSeconds * static_cast<size_t>(_microphone.sampleRate)) {
        // What always waited was never needed to bridge the threads' timing: it is only late
        const size_t spare = kSpareMs * static_cast<size_t>(_microphone.sampleRate) / 1000;
        if (_leastWaiting > 2 * spare) drop(_leastWaiting - spare);
        _leastWaiting = _waiting.size();
        _samplesSinceCheck = 0;
    }

    return std::make_shared<const std::vector<char>>(detail::fromMono(samples, _microphone));
}

} // namespace audio
} // namespace va
