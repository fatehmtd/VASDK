#pragma once

#include "FrameProcessor.h"
#include "LipSyncProvider.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace va {
namespace pipeline {

/**
 * @brief Mouth movement for the assistant's speech: a LipSyncFrame for each SynthesisFrame.
 *
 * Sits right before the output, so it hears what is played. Each LipSyncFrame goes downstream
 * ahead of the audio it belongs to (a transport that queues audio then knows when it plays), and
 * upstream, where the engine makes it a lip_sync event. When a reply ends, fails or is cut off,
 * an empty one closes the mouth and voids what was scheduled.
 *
 * The audio is never changed or held back: if the provider fails, the reply plays on without
 * mouth movement.
 */
class VASDK_EXPORT LipSyncProcessor : public FrameProcessor {
public:
    /** @param outputAudio The format of the SynthesisFrames' audio. */
    LipSyncProcessor(std::shared_ptr<audio::LipSyncProvider> provider, const audio::AudioConfig& outputAudio);

    std::string getName() const override { return "LipSyncProcessor"; }
    std::string getProviderName() const override { return _provider ? _provider->getName() : std::string(); }
    void processFrame(std::shared_ptr<transport::Frame> frame, FlowDirection direction) override;

protected:
    bool shouldProcess(std::shared_ptr<transport::Frame> frame) const override;

private:
    void animate(const std::vector<float>& mono, int64_t playbackDelayMs);
    void finishSpeech(int64_t playbackDelayMs);
    const std::vector<float>& toMono(const std::vector<char>& audio);
    void closeMouth();
    void emit(std::shared_ptr<transport::LipSyncFrame> frame);

    std::shared_ptr<audio::LipSyncProvider> _provider;
    audio::AudioConfig _outputAudio;
    std::vector<float> _samples;
    std::vector<float> _mono;
    int64_t _samplesHeard = 0;   // since the reply, or the speech after a gap in it, began
    int64_t _stepsMade = 0;      // mouth shapes of them
    bool _moving = false;        // shapes were sent since the mouth last closed
    bool _cutOff = false;        // interrupted: audio still queued behind it is stale
    bool _failed = false;
};

} // namespace pipeline
} // namespace va
