#include "VASDK/EchoCancellationProcessor.h"
#include "MonoAudio.h"
#include <VASDK/profiling/CTrack.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace va {
namespace pipeline {

EchoCancellationProcessor::EchoCancellationProcessor(std::shared_ptr<audio::EchoCancellationProvider> provider,
                                                     const audio::AudioConfig& microphone, const EchoCancellationOptions& options)
    : _provider(std::move(provider)), _microphone(microphone), _options(options) {}

bool EchoCancellationProcessor::initialize() {
    if (!FrameProcessor::initialize()) return false;
    if (!_provider || !_rawBuffer || !_cleanBuffer || _microphone.getSampleSizeInBytes() <= 0) {
        spdlog::error("[EchoCancellationProcessor] A provider, both ring buffers and an audio format are needed");
        return false;
    }
    _provider->reset();
    _playedSamples = 0;
    _latencySamples = _provider->getLatencySamples();
    _historySamples = std::max(_latencySamples, static_cast<size_t>(std::max(_options.warmUpMs, 0)) * static_cast<size_t>(_microphone.sampleRate) / 1000);
    _recent.assign(_historySamples * _microphone.getSampleSizeInBytes(), silentByte());
    if (_baseMetrics.config.enabled && _collector) {
        _reduction.initialize(_collector, va::metrics::MetricDescriptor{
            "echo_cancellation_reduction_db", va::metrics::MetricType::Sampler,
            "Microphone level taken out while the speaker plays (dB)", _baseMetrics.config.processingWindow});
    }
    return true;
}

void EchoCancellationProcessor::processFrame(std::shared_ptr<transport::Frame> frame, FlowDirection direction) {
    VASDK_CTRACK_NAME("EchoCancellation::processFrame");
    if (direction != FlowDirection::DOWNSTREAM) {
        pushUpstream(frame);
        return;
    }
    auto audioFrame = std::dynamic_pointer_cast<transport::AudioFrame>(frame);
    if (!audioFrame || audioFrame->numSamples == 0) {
        pushDownstream(frame);
        return;
    }

    const size_t numSamples = audioFrame->numSamples;
    const size_t sampleBytes = static_cast<size_t>(_microphone.getSampleSizeInBytes());
    const size_t bytes = numSamples * sampleBytes;
    const size_t historyBytes = _historySamples * sampleBytes;
    const long offset = static_cast<long>(audioFrame->ringbufferOffset);

    _recent.resize(historyBytes + bytes);
    _output.resize(bytes);
    _silence.assign(std::max(historyBytes, bytes), silentByte());
    char* microphone = _recent.data() + historyBytes;
    if (_rawBuffer->readAbsolute(offset, microphone, 0, static_cast<int>(numSamples)) < 0) {
        spdlog::warn("[EchoCancellationProcessor] No audio at offset {}: silence instead", offset);
        std::memcpy(microphone, _silence.data(), bytes);
    }

    const auto& played = audioFrame->playedAudio;
    const bool playing = played && played->size() == bytes && !isSilent(*played);
    _silentSamples = playing ? 0 : _silentSamples + numSamples;
    if (playing) _playedSamples += numSamples;
    const size_t restAfter = static_cast<size_t>(std::max(_options.restAfterMs, 0)) * static_cast<size_t>(_microphone.sampleRate) / 1000;
    const bool active = !_failed && (playing || _silentSamples < restAfter);

    bool cancelled = false;
    if (active) {
        // Back from a rest: what it last heard is old, so it hears the time just before again
        bool ready = true;
        if (!_engineActive && _historySamples > 0) {
            std::vector<char> discarded(historyBytes);
            ready = _provider->cancelEcho(_recent.data(), _silence.data(), discarded.data(), _historySamples);
        }
        cancelled = ready && _provider->cancelEcho(microphone, playing ? played->data() : _silence.data(), _output.data(), numSamples);
        if (!cancelled) {
            _failed = true;
            spdlog::error("[EchoCancellationProcessor] {} failed: the microphone passes with its echo from now on", getProviderName());
        }
    }
    _engineActive = active;
    if (!cancelled) std::memcpy(_output.data(), microphone - _latencySamples * sampleBytes, bytes);
    if (cancelled && playing && _reduction) observeReduction(microphone, _output.data(), bytes);
    // Still learning the room: silence, in the frame after too, for the room's echo of the last one
    const size_t muteFirst = static_cast<size_t>(std::max(_options.muteFirstMs, 0)) * static_cast<size_t>(_microphone.sampleRate) / 1000;
    if (_playedSamples > 0 && _playedSamples <= muteFirst && _silentSamples <= numSamples)
        std::memcpy(_output.data(), _silence.data(), bytes);

    _cleanBuffer->writeAt(offset, _output.data(), static_cast<int>(numSamples));
    std::memmove(_recent.data(), _recent.data() + bytes, historyBytes);
    pushDownstream(frame);
}

char EchoCancellationProcessor::silentByte() const {
    return _microphone.format == audio::AudioFormat::BYTE ? static_cast<char>(0x80) : 0;
}

bool EchoCancellationProcessor::isSilent(const std::vector<char>& pcm) const {
    return std::all_of(pcm.begin(), pcm.end(), [silent = silentByte()](char byte) { return byte == silent; });
}

void EchoCancellationProcessor::observeReduction(const char* microphone, const char* output, size_t bytes) {
    auto energy = [&](const char* pcm) {
        const auto& mono = audio::detail::toMono(pcm, bytes, _microphone, _samples, _mono);
        return AudioSIMD::computeEnergy(mono.data(), mono.size()) + 1e-9f;
    };
    const float before = energy(microphone);
    _reduction.observe(10.0 * std::log10(before / energy(output)));
}

} // namespace pipeline
} // namespace va
