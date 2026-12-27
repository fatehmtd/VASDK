#pragma once

#include "FrameProcessor.h"
#include "AudioRingBuffer.h"
#include "EchoCancellationProvider.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace va {
namespace pipeline {

/** Settings of EchoCancellationProcessor; every field has a default. */
struct EchoCancellationOptions {
    /** The engine rests once the speaker has been silent this long; longer than the room's echo. */
    int restAfterMs = 1000;
    /** Microphone audio from just before that the engine hears first when it is back from a rest. */
    int warmUpMs = 100;
    /** Later stages hear silence while the speaker plays its first this much, as the engine learns the
     *  room and lets echo through. The user isn't heard over it either. 0: never. */
    int muteFirstMs = 0;
};

/**
 * @brief Takes the assistant's own voice out of the microphone's audio, with any
 * EchoCancellationProvider.
 *
 * Sits right after the transport input, before any other processing: an engine has to hear the
 * microphone as it was. For each AudioFrame it reads the raw ring buffer, gives the engine the
 * microphone's audio with AudioFrame::playedAudio, and writes the result to the clean ring buffer
 * at the same offset. The frame goes on unchanged; later stages read the clean buffer.
 *
 * While the speaker has been silent for longer than restAfterMs (the start of a session excepted)
 * there is no echo, so the engine rests and the microphone passes untouched, behind by the engine's
 * latency so nothing jumps. When the assistant speaks again the engine first hears the audio just
 * before (warmUpMs). A frame without playedAudio counts as silence. An engine that fails is left out for the
 * rest of the session.
 */
class VASDK_EXPORT EchoCancellationProcessor : public FrameProcessor {
public:
    /** @param microphone The format of both ring buffers' audio. */
    EchoCancellationProcessor(std::shared_ptr<audio::EchoCancellationProvider> provider, const audio::AudioConfig& microphone,
                              const EchoCancellationOptions& options = {});

    std::string getName() const override { return "EchoCancellationProcessor"; }
    std::string getProviderName() const override { return _provider ? _provider->getName() : std::string(); }

    /** Resets the provider: it may have served an earlier session. */
    bool initialize() override;
    void processFrame(std::shared_ptr<transport::Frame> frame, FlowDirection direction) override;

    /** @brief The microphone's audio, as the transport writes it. */
    void setRawAudioRingBuffer(std::shared_ptr<AudioRingBuffer> buffer) { _rawBuffer = std::move(buffer); }
    /** @brief Receives the audio without the echo; the same capacity as the raw one. */
    void setCleanAudioRingBuffer(std::shared_ptr<AudioRingBuffer> buffer) { _cleanBuffer = std::move(buffer); }

protected:
    bool shouldProcess(std::shared_ptr<transport::Frame> frame) const override {
        return frame->getType() == transport::FrameType::AUDIO;
    }

private:
    char silentByte() const;
    bool isSilent(const std::vector<char>& pcm) const;
    void observeReduction(const char* microphone, const char* output, size_t bytes);

    std::shared_ptr<audio::EchoCancellationProvider> _provider;
    audio::AudioConfig _microphone;
    EchoCancellationOptions _options;
    std::shared_ptr<AudioRingBuffer> _rawBuffer;
    std::shared_ptr<AudioRingBuffer> _cleanBuffer;

    size_t _latencySamples = 0;
    size_t _historySamples = 0;      // microphone audio kept from before a frame: the latency at least
    std::vector<char> _recent;       // that history, then the current frame
    std::vector<char> _silence;
    std::vector<char> _output;
    size_t _silentSamples = 0;       // since the speaker last played
    size_t _playedSamples = 0;       // this session, in frames the speaker played in
    bool _engineActive = true;       // it hears the session's start, to know the room's noise
    bool _failed = false;

    std::vector<float> _samples, _mono;
    va::metrics::SamplerHandle _reduction;   // dB, while the speaker plays
};

} // namespace pipeline
} // namespace va
