#pragma once
#include <VASDK/GenericAudioSource.h>
#include <memory>
#include <chrono>

namespace va::thirdparty::audio {

/** Settings of MiniAudioSource; every field has a default. */
struct MiniAudioSourceOptions {
    /** Captured audio the source can hold before the oldest is overwritten, in seconds of the
     *  configured format. Several seconds absorb a stalled reader. */
    int bufferSeconds = 30;
};


/**
 * @brief The MiniAudioSource class
 *
 * Capture (microphone) audio source backed by miniaudio.
 * Captured frames are pushed from miniaudio's callback thread into a
 * thread-safe circular FIFO; readAudio() drains that FIFO on the caller's
 * thread.
 */
class MiniAudioSource : public va::audio::GenericAudioSource
{
public:
    explicit MiniAudioSource(MiniAudioSourceOptions options = {});
    ~MiniAudioSource() override;

    // GenericAudioSource interface
    bool isAudioSourceReady() const override;
    bool initializeAudioSource(const va::audio::AudioConfig &audioConfig) override;
    void releaseAudioSource() override;
    size_t getAvailableAudioSamples() const override;
    int  readAudio(char *buffer, int offset, int length) override;
    bool startAudioSource() override;
    void stopAudioSource() override;
    bool isAudioSourceStarted() const override;

    /**
     * @brief Block until audio data is available or the timeout expires.
     *
     * This replaces a fixed sleep_for() in the capture loop - the thread
     * wakes exactly when the audio device delivers new data, eliminating
     * the jitter and dropped-frame accumulation caused by sleep overshoot
     * under CPU load.
     *
     * @param timeoutMs  Maximum time to wait in milliseconds.
     * @return true if data is available (readAudio() will return > 0 samples),
     *         false if the timeout elapsed before data arrived.
     */
    bool waitForData(int timeoutMs) override;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace va::thirdparty::audio
