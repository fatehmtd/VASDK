#pragma once
#include "TypeName.h"

#include "CommonAudioUtils.h"
#include <cstddef>
#include <string>

namespace va {
namespace audio {

/**
 * @brief Abstract interface for echo cancellation: takes the assistant's own voice, as the speaker
 * played it, out of what the microphone heard.
 *
 * An implementation is only the algorithm. The transport pairs each microphone frame with what was
 * played meanwhile, and EchoCancellationProcessor owns the frames, the silence between replies and
 * failures. The echo reaches the microphone later than it is in `played`, by the devices' latency
 * and the room (tens to hundreds of milliseconds); finding that delay is the engine's work.
 * One instance per session, called from one thread.
 */
class EchoCancellationProvider {
public:
    virtual ~EchoCancellationProvider() = default;
    virtual std::string getName() const { return shortTypeName(typeid(*this)); }  ///< for logs and UIs

    /**
     * @brief Called once, before any audio.
     * @param microphone The format of all three buffers of cancelEcho().
     * @return false if the provider can't work with it.
     */
    virtual bool initialize(const AudioConfig& microphone) = 0;

    /**
     * @brief The next audio, in order, in pieces of any size.
     * @param microphone What the microphone heard.
     * @param played     What the speaker played during these samples, in the microphone's format.
     * @param output     Receives exactly numSamples samples, behind the input by getLatencySamples().
     * @param numSamples Number of samples in each buffer.
     * @return false when the engine failed: the processor then passes the microphone through.
     */
    virtual bool cancelEcho(const char* microphone, const char* played, char* output, size_t numSamples) = 0;

    /** @brief How many samples the output is behind the input; fixed once initialized. */
    virtual size_t getLatencySamples() const { return 0; }

    /** @brief Forgets the audio and the room so far: another session starts with this instance. */
    virtual void reset() {}
};

} // namespace audio
} // namespace va
