#pragma once

#include <VASDK/vasdk_export.h>
#include "CommonAudioUtils.h"
#include "PlaybackReferenceOptions.h"
#include "QueuedVoiceSynthesisProvider.h"   // StreamResampler

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace va {
namespace audio {

/**
 * @brief Pairs what the speaker played with what the microphone captured meanwhile, for echo
 * cancellation. A transport owns one: its sink's thread writes, its capture thread reads.
 *
 * Both devices run in real time, so samples are matched by count: the newest played with the newest
 * captured. The echo of a sample is then always heard after it, by the two devices' latency.
 *
 * - Too little written yet (the threads' timing, a slower speaker clock, a stopped speaker): the
 *   rest is silence.
 * - Audio that goes on waiting longer than the timing explains (a faster speaker clock, a capture
 *   thread that stalled) is dropped at each check (clockCheckMs), so the pairing doesn't drift.
 * - How far the two clocks differ is logged every clockReportSeconds, a stalled device when it happens, and each
 *   correction at debug level.
 */
class VASDK_EXPORT PlaybackReference {
public:
    /** @param playback The format write() gets. @param microphone The format read() gives. */
    PlaybackReference(const AudioConfig& playback, const AudioConfig& microphone, const PlaybackReferenceOptions& options = {});

    /** @brief What the speaker plays next, silence included. For the device's thread: it only copies. */
    void write(const char* played, size_t bytes);

    /**
     * @brief What was played during the next microphone samples, in the microphone's format.
     * @param numSamples        Microphone samples (per channel).
     * @param capturedSamples   Microphone samples captured and not read yet, these included, when
     *                          several frames are read in a row; used to line up the first one.
     */
    std::shared_ptr<const std::vector<char>> read(size_t numSamples, size_t capturedSamples = 0);

    /**
     * @brief How much faster the speaker's clock runs than the microphone's, in parts per million
     * (negative: slower), measured since the start or the last stall. Empty until measured. It
     * settles with time: a device block of 10 ms is up to 170 ppm after one minute, 17 after ten.
     * For the thread that calls read().
     */
    std::optional<double> clockDifferencePpm() const { return _clockDifferencePpm; }

private:
    void convertWritten();
    size_t microphoneSamples(int milliseconds) const;
    void measureClocks(size_t dropped);   // at each check, with what it dropped

    AudioConfig _playback;
    AudioConfig _microphone;
    PlaybackReferenceOptions _options;
    size_t _longestUnreadBytes;

    std::mutex _mutex;                // guards _written
    std::vector<char> _written;       // as played, not converted yet

    // The capture thread's
    std::vector<char> _taken;
    std::vector<float> _interleaved, _mono, _resampled;
    StreamResampler _resampler;
    std::deque<float> _waiting;       // mono, at the microphone's rate
    bool _started = false;
    size_t _leastWaiting = static_cast<size_t>(-1);   // the smallest backlog since the last check
    size_t _samplesSinceCheck = 0;
    size_t _silentSinceCheck = 0;     // filled in because the speaker's audio was late

    // The clocks' measurement
    bool _measuring = false;
    int64_t _corrected = 0;           // dropped minus filled in, since the start
    int64_t _firstLead = 0;
    size_t _measuredSamples = 0, _unreportedSamples = 0, _corrections = 0;
    std::optional<double> _clockDifferencePpm;
};

} // namespace audio
} // namespace va
