#pragma once
#include <VASDK/GenericAudioSink.h>
#include <cstddef>
#include <memory>

namespace va::thirdparty::audio {

/** Settings of MiniAudioSink. */
struct MiniAudioSinkOptions {
    /** The FIFO between the pipeline and the device callback, in bytes (at least 4096): 8 MB holds
     *  about 95 s of 44.1 kHz 16-bit mono speech. When it is full, writeAudio() waits. */
    size_t bufferBytes = 8 * 1024 * 1024;
};

/**
 * @brief The MiniAudioSink class
 *
 * Playback audio sink backed by miniaudio.
 * writeAudio() pushes samples into a thread-safe circular FIFO; miniaudio's
 * callback thread drains it, filling with silence when the FIFO runs dry.
 */
class MiniAudioSink : public va::audio::GenericAudioSink
{
public:
    explicit MiniAudioSink(MiniAudioSinkOptions options = {});
    ~MiniAudioSink();

    // GenericAudioSink interface
    bool isAudioSinkReady() const override;
    bool initializeAudioSink(const va::audio::AudioConfig &audioConfig) override;
    void releaseAudioSink() override;
    int  writeAudio(const char *buffer, int offset, int length) override;
    bool startAudioSink() override;
    void stopAudioSink() override;
    bool isAudioSinkStarted() const override;
    int  getPendingAudioBytes() const override;
    void flushAudio() override;
    void fadeAndFlush() override;
    void holdPlayback(va::transport::PendingPlaybackMode pendingPlaybackMode, bool held,
                      float duckGainDecibels) override;

    void setPlaybackCallback(PlaybackCallback cb) override;
    bool setReferenceCallback(ReferenceCallback callback) override;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace va::thirdparty::audio
