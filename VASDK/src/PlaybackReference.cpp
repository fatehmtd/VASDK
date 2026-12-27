#include "VASDK/PlaybackReference.h"
#include "MonoAudio.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace va {
namespace audio {

PlaybackReference::PlaybackReference(const AudioConfig& playback, const AudioConfig& microphone, const PlaybackReferenceOptions& options)
    : _playback(playback), _microphone(microphone), _options(options) {
    const size_t longestUnreadSamples = static_cast<size_t>(std::max(options.longestUnreadMs, 100)) * static_cast<size_t>(playback.sampleRate) / 1000;
    _longestUnreadBytes = longestUnreadSamples * static_cast<size_t>(playback.getSampleSizeInBytes());
    _resampler.reset(playback.sampleRate, microphone.sampleRate);
    _written.reserve(_longestUnreadBytes);
}

void PlaybackReference::write(const char* played, size_t bytes) {
    std::lock_guard<std::mutex> lock(_mutex);
    if (bytes > _longestUnreadBytes) {
        played += bytes - _longestUnreadBytes;
        bytes = _longestUnreadBytes;
    }
    if (_written.size() + bytes > _longestUnreadBytes)
        _written.erase(_written.begin(), _written.begin() + static_cast<std::ptrdiff_t>(_written.size() + bytes - _longestUnreadBytes));
    _written.insert(_written.end(), played, played + bytes);
}

size_t PlaybackReference::microphoneSamples(int milliseconds) const {
    return static_cast<size_t>(std::max(milliseconds, 0)) * static_cast<size_t>(_microphone.sampleRate) / 1000;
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
        if (_started) {
            _leastWaiting = static_cast<size_t>(-1);
            _samplesSinceCheck = 0;
        }
    }
    const size_t count = std::min(numSamples - silentFirst, _waiting.size());
    std::copy_n(_waiting.begin(), count, samples.begin() + static_cast<std::ptrdiff_t>(silentFirst));
    drop(count);
    _silentSinceCheck += numSamples - silentFirst - count;

    _leastWaiting = std::min(_leastWaiting, _waiting.size());
    _samplesSinceCheck += numSamples;
    if (_samplesSinceCheck >= microphoneSamples(_options.clockCheckMs)) {
        // What always waited was never needed to bridge the threads' timing: it is only late
        const size_t spare = microphoneSamples(_options.spareMs);
        const size_t late = _leastWaiting > 2 * spare ? _leastWaiting - spare : 0;
        drop(late);
        if (_started) measureClocks(late);
        _leastWaiting = _waiting.size();
        _samplesSinceCheck = 0;
        _silentSinceCheck = 0;
    }

    return std::make_shared<const std::vector<char>>(detail::fromMono(samples, _microphone));
}

void PlaybackReference::measureClocks(size_t dropped) {
    const double samplesPerMs = _microphone.sampleRate / 1000.0;
    // The least backlog had nothing been corrected: only the clocks, or a device that stalls, move it
    _corrected -= static_cast<int64_t>(_silentSinceCheck);
    const int64_t lead = static_cast<int64_t>(_leastWaiting) + _corrected;
    _corrected += static_cast<int64_t>(dropped);

    const size_t correction = dropped + _silentSinceCheck;
    if (correction > 0) {
        ++_corrections;
        spdlog::debug("[PlaybackReference] Lined up again: dropped {:.1f} ms, filled {:.1f} ms with silence",
                      dropped / samplesPerMs, _silentSinceCheck / samplesPerMs);
    }
    if (correction > microphoneSamples(_options.stallMs)) {
        if (_measuring)
            spdlog::info("[PlaybackReference] The speaker or the microphone stalled for about {:.0f} ms; measuring their clocks afresh",
                         correction / samplesPerMs);
        _measuring = false;
        _clockDifferencePpm.reset();
        return;
    }
    if (!_measuring) {
        _measuring = true;
        _firstLead = lead;
        _measuredSamples = _unreportedSamples = _corrections = 0;
        return;
    }
    _measuredSamples += _samplesSinceCheck;
    _unreportedSamples += _samplesSinceCheck;
    _clockDifferencePpm = 1e6 * static_cast<double>(lead - _firstLead) / static_cast<double>(_measuredSamples);
    if (_options.clockReportSeconds > 0 && _unreportedSamples >= static_cast<size_t>(_options.clockReportSeconds) * static_cast<size_t>(_microphone.sampleRate)) {
        _unreportedSamples = 0;
        spdlog::info("[PlaybackReference] The speaker's clock runs {:+.0f} ppm against the microphone's, over {:.0f} min ({} corrections)",
                     *_clockDifferencePpm, static_cast<double>(_measuredSamples) / _microphone.sampleRate / 60.0, _corrections);
    }
}

} // namespace audio
} // namespace va
