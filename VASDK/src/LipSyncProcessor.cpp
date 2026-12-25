#include "VASDK/LipSyncProcessor.h"
#include "VASDK/AudioSIMD.h"
#include <spdlog/spdlog.h>

#include <algorithm>
#include <exception>

namespace va {
namespace pipeline {

LipSyncProcessor::LipSyncProcessor(std::shared_ptr<audio::LipSyncProvider> provider, const audio::AudioConfig& outputAudio)
    : _provider(std::move(provider)), _outputAudio(outputAudio) {}

bool LipSyncProcessor::shouldProcess(std::shared_ptr<transport::Frame> frame) const {
    return frame && (frame->getType() == transport::FrameType::SYNTHESIS ||
                     frame->getType() == transport::FrameType::SYNTHESIS_STATE ||
                     dynamic_cast<const transport::SynthesisIdleFrame*>(frame.get()) != nullptr ||
                     dynamic_cast<const transport::TurnReplacedFrame*>(frame.get()) != nullptr);
}

void LipSyncProcessor::processFrame(std::shared_ptr<transport::Frame> frame, FlowDirection direction) {
    if (direction == FlowDirection::UPSTREAM) {
        pushUpstream(frame);
        return;
    }
    if (frame->getType() == transport::FrameType::SYNTHESIS_STATE) {
        _cutOff = std::static_pointer_cast<transport::SynthesisStateFrame>(frame)->state == transport::SynthesisState::INTERRUPTED;
        closeMouth();
    } else if (auto replaced = dynamic_cast<const transport::TurnReplacedFrame*>(frame.get())) {
        if (replaced->playbackStopped) closeMouth();
    } else if (!_cutOff && !_failed) {
        try {
            if (auto idle = dynamic_cast<const transport::SynthesisIdleFrame*>(frame.get())) {
                finishSpeech(idle->playbackDelayMs);
            } else {
                const auto& speech = static_cast<const transport::SynthesisFrame&>(*frame);
                animate(toMono(speech.audioData), speech.playbackDelayMs);
            }
        } catch (const std::exception& error) {   // the reply is still heard
            _failed = true;
            spdlog::error("[LipSyncProcessor] {} failed, no more mouth movement: {}", getProviderName(), error.what());
            closeMouth();
        }
    }
    pushDownstream(frame);
}

// No audio follows for now: silence stands in for it, so the last sounds get their shapes too.
void LipSyncProcessor::finishSpeech(int64_t playbackDelayMs) {
    if (_samplesHeard == 0) return;
    const int silenceMs = _provider->latencyMs() + _provider->frameStepMs();
    animate(std::vector<float>(static_cast<size_t>(silenceMs) * static_cast<size_t>(_outputAudio.sampleRate) / 1000, 0.0f), playbackDelayMs);
    _provider->reset();   // the mouth stays: these shapes are still to be shown
    _samplesHeard = _stepsMade = 0;
}

void LipSyncProcessor::animate(const std::vector<float>& mono, int64_t playbackDelayMs) {
    if (mono.empty()) return;
    auto shapes = _provider->process(mono.data(), mono.size());
    const int step = _provider->frameStepMs();
    // The first shape's place in the reply against this audio's: earlier, when its step began in the audio before
    const int64_t audioAtMs = _samplesHeard * 1000 / _outputAudio.sampleRate;
    int64_t placeMs = _stepsMade * step - _provider->latencyMs();   // from where the speech began
    int64_t offsetMs = placeMs - audioAtMs;
    _samplesHeard += static_cast<int64_t>(mono.size());
    _stepsMade += static_cast<int64_t>(shapes.size());

    // Shapes whose time has passed are skipped, or every later one would be shown late too, and so are those
    // from before the speech began, when the speech ahead of it may still be moving the mouth
    int64_t delayMs = playbackDelayMs + offsetMs;
    size_t past = 0;
    while ((delayMs <= -step || placeMs <= -step) && past < shapes.size()) {
        ++past;
        delayMs += step;
        offsetMs += step;
        placeMs += step;
    }
    shapes.erase(shapes.begin(), shapes.begin() + static_cast<std::ptrdiff_t>(past));
    if (shapes.empty()) return;   // an empty frame would close the mouth

    auto lipSync = std::make_shared<transport::LipSyncFrame>();
    lipSync->shapes = std::move(shapes);
    lipSync->stepMs = step;
    lipSync->offsetMs = offsetMs;
    lipSync->delayMs = std::max<int64_t>(0, delayMs);
    _moving = true;
    emit(std::move(lipSync));
}

const std::vector<float>& LipSyncProcessor::toMono(const std::vector<char>& audio) {
    const int channels = _outputAudio.channels;
    const int frameBytes = _outputAudio.getSampleSizeInBytes();
    if (frameBytes <= 0 || _outputAudio.sampleRate <= 0) {
        _mono.clear();
        return _mono;
    }
    const size_t frames = audio.size() / static_cast<size_t>(frameBytes);
    const size_t count = frames * static_cast<size_t>(channels);
    _samples.resize(count);
    switch (_outputAudio.format) {
    case audio::AudioFormat::BYTE:
        AudioSIMD::convertByteToFloat(reinterpret_cast<const uint8_t*>(audio.data()), _samples.data(), count);
        break;
    case audio::AudioFormat::INT:
        AudioSIMD::convertInt32ToFloat(reinterpret_cast<const int32_t*>(audio.data()), _samples.data(), count);
        break;
    case audio::AudioFormat::FLOAT:
        std::copy_n(reinterpret_cast<const float*>(audio.data()), count, _samples.data());
        break;
    default:
        AudioSIMD::convertInt16ToFloat(reinterpret_cast<const int16_t*>(audio.data()), _samples.data(), count);
        break;
    }
    if (channels == 1) return _samples;
    _mono.assign(frames, 0.0f);
    for (size_t i = 0; i < count; ++i) _mono[i / static_cast<size_t>(channels)] += _samples[i] / static_cast<float>(channels);
    return _mono;
}

void LipSyncProcessor::closeMouth() {
    if (_provider) _provider->reset();
    _samplesHeard = _stepsMade = 0;
    if (!_moving) return;
    _moving = false;
    emit(std::make_shared<transport::LipSyncFrame>());
}

void LipSyncProcessor::emit(std::shared_ptr<transport::LipSyncFrame> frame) {
    frame->sourceId = getName();
    frame->provider = getProviderName();
    pushUpstream(frame);     // the event tap
    pushDownstream(frame);   // the transport, a browser's page
}

} // namespace pipeline
} // namespace va
