// MiniAudioSink on this machine's own speaker, at an amplitude nobody hears: what it reports as
// played (the echo cancellation's reference) and the fade of a cut-off reply. Skipped without an
// audio device.

#include <MiniAudio/MiniAudioSink.h>
#include "TestSupport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

using namespace std::chrono_literals;
using va::test::waitUntil;

namespace {

class MiniAudioSinkTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!_sink.initializeAudioSink({16000, va::audio::AudioFormat::SHORT, 1})) GTEST_SKIP() << "no audio device";
        ASSERT_TRUE(_sink.setReferenceCallback([this](const char* data, size_t bytes) {
            std::lock_guard<std::mutex> lock(_mutex);
            const size_t before = _played.size();
            _played.resize(before + bytes / sizeof(short));
            std::memcpy(_played.data() + before, data, bytes);
        }));
        if (!_sink.startAudioSink()) GTEST_SKIP() << "the audio device doesn't start";
    }
    void TearDown() override { _sink.releaseAudioSink(); }

    std::vector<short> played() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _played;
    }
    bool playsAnother(size_t samples) {
        const size_t wanted = played().size() + samples;
        return waitUntil([&] { return played().size() >= wanted; }, 5s);
    }
    void write(const std::vector<short>& speech) {
        ASSERT_EQ(_sink.writeAudio(reinterpret_cast<const char*>(speech.data()), 0, static_cast<int>(speech.size())),
                  static_cast<int>(speech.size()));
    }

    std::mutex _mutex;
    std::vector<short> _played;
    va::thirdparty::audio::MiniAudioSink _sink;   // last: its thread stops before the rest goes
};

std::vector<short> faintSpeech(size_t samples) {
    std::vector<short> speech(samples);
    for (size_t i = 0; i < samples; ++i) speech[i] = static_cast<short>(1 + i % 7);
    return speech;
}

TEST_F(MiniAudioSinkTest, ReportsSpeechAsPlayedAndTheSilenceAroundIt) {
    ASSERT_TRUE(playsAnother(1600)) << "silence counts: it keeps the reference in time";
    const std::vector<short> speech = faintSpeech(4800);
    write(speech);
    ASSERT_TRUE(waitUntil([&] { return _sink.getPendingAudioBytes() == 0; }, 5s));
    ASSERT_TRUE(playsAnother(1600));

    const std::vector<short> all = played();
    const auto first = std::find_if(all.begin(), all.end(), [](short sample) { return sample != 0; });
    ASSERT_GE(static_cast<size_t>(all.end() - first), speech.size());
    EXPECT_TRUE(std::equal(speech.begin(), speech.end(), first)) << "whole and in order";
    EXPECT_TRUE(std::all_of(first + static_cast<std::ptrdiff_t>(speech.size()), all.end(), [](short sample) { return sample == 0; }));
}

TEST_F(MiniAudioSinkTest, ReportsSilenceWhilePaused) {
    write(faintSpeech(32000));
    _sink.holdPlayback(va::transport::PendingPlaybackMode::Pause, true, 0.0f);
    ASSERT_TRUE(playsAnother(3200)) << "past the ramp down, and a block already on its way";
    const int waiting = _sink.getPendingAudioBytes();
    const size_t before = played().size();
    ASSERT_TRUE(playsAnother(1600));
    EXPECT_EQ(_sink.getPendingAudioBytes(), waiting);
    const std::vector<short> all = played();
    EXPECT_TRUE(std::all_of(all.begin() + static_cast<std::ptrdiff_t>(before), all.end(), [](short sample) { return sample == 0; }));
}

TEST_F(MiniAudioSinkTest, ASmallBufferMakesTheVoiceWait) {
    va::thirdparty::audio::MiniAudioSinkOptions options;
    options.bufferBytes = 8000;   // a quarter second
    va::thirdparty::audio::MiniAudioSink small(options);
    if (!small.initializeAudioSink({16000, va::audio::AudioFormat::SHORT, 1}) || !small.startAudioSink()) GTEST_SKIP() << "no second stream";
    const std::vector<short> speech = faintSpeech(16000);
    EXPECT_EQ(small.writeAudio(reinterpret_cast<const char*>(speech.data()), 0, 16000), 16000) << "all of it, as it plays";
    EXPECT_LE(small.getPendingAudioBytes(), 8000);
    small.releaseAudioSink();
}

TEST_F(MiniAudioSinkTest, FadesACutOffReplyWithinFiftyMilliseconds) {
    write(faintSpeech(32000));
    _sink.fadeAndFlush();
    EXPECT_LE(_sink.getPendingAudioBytes(), 1600) << "50 ms of the 2 s are left";
    EXPECT_TRUE(waitUntil([&] { return _sink.getPendingAudioBytes() == 0; }, 5s));
}

} // namespace
