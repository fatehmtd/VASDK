// Echo cancellation without a session: PlaybackReference pairs what the speaker played with what the
// microphone captured (gaps, other rates, clocks that drift), and EchoCancellationProcessor drives a
// fake engine through it: the echo goes, the user's voice stays, the engine rests while nothing
// plays without a jump in the audio, and a failure lets the microphone through.

#include <VASDK/AudioRingBuffer.h>
#include <VASDK/EchoCancellationProcessor.h>
#include <VASDK/Frame.h>
#include <VASDK/PlaybackReference.h>

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

using namespace va;
using audio::AudioFormat;

namespace {

constexpr audio::AudioConfig float16k{16000, AudioFormat::FLOAT, 1};
constexpr audio::AudioConfig short16k{16000, AudioFormat::SHORT, 1};

// A speaker that plays 1, 2, 3, ...: every sample tells when it was played (floats hold them exactly).
class CountingSpeaker {
public:
    explicit CountingSpeaker(audio::PlaybackReference& reference) : _reference(reference) {}
    void play(size_t samples) {
        std::vector<float> block(samples);
        for (auto& sample : block) sample = static_cast<float>(++_played);
        _reference.write(reinterpret_cast<const char*>(block.data()), block.size() * sizeof(float));
    }
    int64_t played() const { return _played; }

private:
    audio::PlaybackReference& _reference;
    int64_t _played = 0;
};

std::vector<float> read(audio::PlaybackReference& reference, size_t samples, size_t captured = 0) {
    const auto pcm = reference.read(samples, captured);
    std::vector<float> values(pcm->size() / sizeof(float));
    std::copy_n(reinterpret_cast<const float*>(pcm->data()), values.size(), values.data());
    return values;
}

std::vector<float> counting(int64_t from, size_t samples) {
    std::vector<float> values(samples);
    std::iota(values.begin(), values.end(), static_cast<float>(from));
    return values;
}

TEST(PlaybackReference, PairsTheNewestPlayedWithTheNewestCaptured) {
    audio::PlaybackReference reference(float16k, float16k);
    CountingSpeaker speaker(reference);
    speaker.play(5000);   // the speaker started long before the microphone
    EXPECT_EQ(read(reference, 1600), counting(3401, 1600));
    speaker.play(1600);
    EXPECT_EQ(read(reference, 1600), counting(5001, 1600)) << "then every sample once, in order";
}

TEST(PlaybackReference, SilenceForWhatWasCapturedBeforeTheSpeakerStarted) {
    audio::PlaybackReference reference(float16k, float16k);
    CountingSpeaker speaker(reference);
    EXPECT_EQ(read(reference, 1600), std::vector<float>(1600, 0.0f));
    speaker.play(600);
    auto expected = std::vector<float>(1000, 0.0f);
    const auto played = counting(1, 600);
    expected.insert(expected.end(), played.begin(), played.end());
    EXPECT_EQ(read(reference, 1600), expected);
}

TEST(PlaybackReference, SeveralFramesCapturedAtOnceKeepTheirPlace) {
    audio::PlaybackReference reference(float16k, float16k);
    CountingSpeaker speaker(reference);
    speaker.play(4800);
    for (int frame = 0; frame < 3; ++frame)
        EXPECT_EQ(read(reference, 1600, static_cast<size_t>(3 - frame) * 1600), counting(1 + frame * 1600, 1600)) << "frame " << frame;
}

TEST(PlaybackReference, SilenceWhileTheSpeakerIsLate) {
    audio::PlaybackReference reference(float16k, float16k);
    CountingSpeaker speaker(reference);
    speaker.play(1600);
    read(reference, 1600);
    speaker.play(1500);
    auto expected = counting(1601, 1500);
    expected.resize(1600, 0.0f);
    EXPECT_EQ(read(reference, 1600), expected);
    speaker.play(1700);
    EXPECT_EQ(read(reference, 1600), counting(3101, 1600)) << "nothing played is lost";
}

TEST(PlaybackReference, KeepsOnlyTheNewestWhenNobodyReads) {
    audio::PlaybackReference reference(float16k, float16k);
    CountingSpeaker speaker(reference);
    for (int second = 0; second < 10; ++second) speaker.play(16000);
    EXPECT_EQ(read(reference, 32000), counting(8 * 16000 + 1, 32000));
}

// How far behind the speaker the reference ends up when the two clocks differ: per 1600 captured
// samples the speaker plays `perFrame`, for ten minutes.
class PlaybackReferenceClockTest : public ::testing::TestWithParam<int> {};

TEST_P(PlaybackReferenceClockTest, DoesNotDriftApart) {
    audio::PlaybackReference reference(float16k, float16k);
    CountingSpeaker speaker(reference);
    int64_t furthestBehind = 0;
    for (int frame = 0; frame < 6000; ++frame) {
        speaker.play(static_cast<size_t>(GetParam()));
        const auto played = read(reference, 1600);
        const auto newest = static_cast<int64_t>(*std::max_element(played.begin(), played.end()));
        furthestBehind = std::max(furthestBehind, speaker.played() - newest);
    }
    EXPECT_LE(furthestBehind, 200) << "samples: 12 ms, however long it runs";
    ASSERT_TRUE(reference.clockDifferencePpm().has_value());
    EXPECT_NEAR(*reference.clockDifferencePpm(), (GetParam() - 1600) / 1600.0 * 1e6, 5.0);
}

INSTANTIATE_TEST_SUITE_P(Clocks, PlaybackReferenceClockTest, ::testing::Values(1599, 1600, 1601, 1603),
                         [](const auto& info) { return "SpeakerPlays" + std::to_string(info.param) + "Per1600"; });

TEST(PlaybackReference, AStalledSpeakerIsNotTakenForItsClock) {
    audio::PlaybackReference reference(float16k, float16k);
    CountingSpeaker speaker(reference);
    const auto run = [&](int frames, size_t perFrame) {
        for (int frame = 0; frame < frames; ++frame) {
            speaker.play(perFrame);
            read(reference, 1600);
        }
    };
    run(600, 1601);
    run(10, 0);   // a second without a sample
    run(600, 1601);
    ASSERT_TRUE(reference.clockDifferencePpm().has_value());
    EXPECT_NEAR(*reference.clockDifferencePpm(), 625.0, 20.0);
}

TEST(PlaybackReference, ItsOptionsReplaceTheDefaults) {
    audio::PlaybackReferenceOptions options;
    options.longestUnreadMs = 1000;
    options.clockCheckMs = 500;
    options.spareMs = 5;
    options.stallMs = 200;
    audio::PlaybackReference reference(float16k, float16k, options);
    CountingSpeaker speaker(reference);
    for (int second = 0; second < 3; ++second) speaker.play(16000);
    EXPECT_EQ(read(reference, 32000).back(), 48000.0f) << "the newest";
    speaker.play(16000 * 2);
    EXPECT_EQ(read(reference, 1600).front(), 64001.0f) << "one second kept, not two";
    // 900 ms wait now: after a whole half second of that, a check leaves 5 ms
    for (int frame = 0; frame < 10; ++frame) {
        speaker.play(1600);
        read(reference, 1600);
    }
    speaker.play(1600);
    const auto newest = static_cast<int64_t>(read(reference, 1600).back());
    EXPECT_EQ(speaker.played() - newest, 80);
}

TEST(PlaybackReference, GivesTheMicrophonesRateChannelsAndFormat) {
    const audio::AudioConfig speaker{48000, AudioFormat::FLOAT, 2};
    audio::PlaybackReference reference(speaker, {16000, AudioFormat::SHORT, 2});
    double before = 0.0, after = 0.0;
    int64_t at = 0;
    size_t samples = 0;
    for (int frame = 0; frame < 20; ++frame) {
        std::vector<float> block(4800 * 2);
        for (size_t i = 0; i < block.size(); i += 2) block[i] = block[i + 1] = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 440.0 * static_cast<double>(at++) / 48000.0));
        reference.write(reinterpret_cast<const char*>(block.data()), block.size() * sizeof(float));
        const auto pcm = reference.read(1600);
        ASSERT_EQ(pcm->size(), 1600u * 2 * sizeof(int16_t));
        if (frame < 2) continue;   // the resampler's own start
        const auto* values = reinterpret_cast<const int16_t*>(pcm->data());
        for (size_t i = 0; i < 3200; i += 2, ++samples) {
            EXPECT_EQ(values[i], values[i + 1]) << "the same in both channels";
            after += std::pow(values[i] / 32767.0, 2);
        }
    }
    before = 0.125;   // the mean square of a 0.5 sine
    EXPECT_NEAR(after / static_cast<double>(samples), before, 0.002);
}

TEST(PlaybackReference, SilenceStaysDigitalSilence) {
    for (const auto format : {AudioFormat::BYTE, AudioFormat::SHORT, AudioFormat::INT, AudioFormat::FLOAT}) {
        const audio::AudioConfig config{24000, format, 1};
        audio::PlaybackReference reference(config, {16000, format, 1});
        const char silent = format == AudioFormat::BYTE ? static_cast<char>(0x80) : 0;
        const std::vector<char> block(2400 * static_cast<size_t>(config.getSampleSizeInBytes()), silent);
        reference.write(block.data(), block.size());
        const auto pcm = reference.read(1600);
        EXPECT_TRUE(std::all_of(pcm->begin(), pcm->end(), [silent](char byte) { return byte == silent; })) << "format " << format;
    }
}

TEST(AudioRingBuffer, WriteAtFollowsAnotherBuffer) {
    AudioRingBuffer buffer(10, sizeof(int16_t));
    const std::vector<int16_t> samples{1, 2, 3, 4};
    const auto* data = reinterpret_cast<const char*>(samples.data());
    EXPECT_EQ(buffer.writeAt(0, data, 4), 4);
    EXPECT_EQ(buffer.writeAt(8, data, 4), 2) << "4 skipped, and around the end";
    std::vector<int16_t> all(10);
    ASSERT_EQ(buffer.readAbsolute(0, reinterpret_cast<char*>(all.data()), 0, 10), 10);
    EXPECT_EQ(all, (std::vector<int16_t>{3, 4, 3, 4, 0, 0, 0, 0, 1, 2}));
    EXPECT_EQ(buffer.getTotalSamplesWritten(), 12u);
    EXPECT_EQ(buffer.writeAt(10, data, 4), -1) << "outside the buffer";
}

// ---- The processor

constexpr size_t echoDelay = 480;   // 30 ms from the speaker to the microphone

// Takes out exactly half of what was played echoDelay earlier; its output is `latency` behind.
class FakeEchoCancellation : public audio::EchoCancellationProvider {
public:
    explicit FakeEchoCancellation(size_t latencySamples) : _latency(latencySamples) { reset(); }
    std::string getName() const override { return "fake"; }
    bool initialize(const audio::AudioConfig&) override { return true; }
    bool cancelEcho(const char* microphone, const char* played, char* output, size_t count) override {
        ++calls;
        if (fails) return false;
        const auto* heard = reinterpret_cast<const int16_t*>(microphone);
        const auto* spoken = reinterpret_cast<const int16_t*>(played);
        auto* out = reinterpret_cast<int16_t*>(output);
        for (size_t i = 0; i < count; ++i) {
            _played.push_back(spoken[i]);
            _cleaned.push_back(static_cast<int16_t>(heard[i] - _played[_played.size() - 1 - echoDelay] / 2));
            out[i] = _cleaned[_cleaned.size() - 1 - _latency];
        }
        return true;
    }
    size_t getLatencySamples() const override { return _latency; }
    void reset() override {
        ++resets;
        _played.assign(echoDelay, 0);
        _cleaned.assign(_latency, 0);
    }

    int calls = 0;
    int resets = -1;   // the constructor's own
    bool fails = false;

private:
    size_t _latency;
    std::vector<int16_t> _played, _cleaned;
};

// A room: what the user says plus the echo of what is played, given to the processor frame by frame.
class EchoCancellationTest : public ::testing::Test {
protected:
    void build(size_t latencySamples, size_t frameSamples, long capacity = 16000 * 30) {
        frame = frameSamples;
        engine = std::make_shared<FakeEchoCancellation>(latencySamples);
        raw = std::make_shared<AudioRingBuffer>(capacity, 2);
        clean = std::make_shared<AudioRingBuffer>(capacity, 2);
        start();
    }
    void start() {
        processor = std::make_shared<pipeline::EchoCancellationProcessor>(engine, short16k, options);
        processor->setRawAudioRingBuffer(raw);
        processor->setCleanAudioRingBuffer(clean);
        ASSERT_TRUE(processor->initialize());
    }

    enum class Reference { Attached, None };
    // `frames` more frames, the assistant playing or not; dropped: captured, but never processed.
    void run(int frames, bool playing, bool userSpeaks = true, Reference reference = Reference::Attached, bool dropped = false) {
        for (int i = 0; i < frames; ++i) {
            std::vector<int16_t> heard(frame), spoken(frame);
            for (size_t s = 0; s < frame; ++s, ++now) {
                spoken[s] = playing ? static_cast<int16_t>(6000 + 2 * (now * 37 % 2000)) : 0;
                playedSoFar.push_back(spoken[s]);
                const int16_t said = userSpeaks ? static_cast<int16_t>(1 + now * 13 % 5000) : 0;
                const int16_t echo = now >= echoDelay ? static_cast<int16_t>(playedSoFar[now - echoDelay] / 2) : int16_t{0};
                user.push_back(said);
                microphone.push_back(static_cast<int16_t>(said + echo));
                heard[s] = microphone.back();
            }
            auto audioFrame = std::make_shared<transport::AudioFrame>();
            audioFrame->numSamples = static_cast<uint32_t>(frame);
            audioFrame->sampleSizeInBytes = 2;
            audioFrame->ringbufferOffset = static_cast<uint64_t>(raw->getOffset());
            if (reference == Reference::Attached) {
                const auto* bytes = reinterpret_cast<const char*>(spoken.data());
                audioFrame->playedAudio = std::make_shared<const std::vector<char>>(bytes, bytes + frame * 2);
            }
            raw->write(reinterpret_cast<const char*>(heard.data()), 0, static_cast<int>(frame));
            if (dropped) {
                output.insert(output.end(), frame, 0);
                continue;
            }
            processor->processFrame(audioFrame, pipeline::FlowDirection::DOWNSTREAM);
            std::vector<int16_t> cleaned(frame);
            clean->readAbsolute(static_cast<long>(audioFrame->ringbufferOffset), reinterpret_cast<char*>(cleaned.data()), 0, static_cast<int>(frame));
            output.insert(output.end(), cleaned.begin(), cleaned.end());
        }
    }
    // The output from `from` on is `signal`, late by the engine's latency; the first sample that isn't, or -1.
    int64_t firstDifference(const std::vector<int16_t>& signal, size_t from = 0) const {
        const size_t latency = engine->getLatencySamples();
        for (size_t i = from; i < output.size(); ++i)
            if (output[i] != (i >= latency ? signal[i - latency] : 0)) return static_cast<int64_t>(i);
        return -1;
    }

    pipeline::EchoCancellationOptions options;
    size_t frame = 1600;
    size_t now = 0;
    std::vector<int16_t> playedSoFar, user, microphone, output;
    std::shared_ptr<FakeEchoCancellation> engine;
    std::shared_ptr<AudioRingBuffer> raw, clean;
    std::shared_ptr<pipeline::EchoCancellationProcessor> processor;
};

TEST_F(EchoCancellationTest, TakesTheEchoOutAndKeepsTheUser) {
    build(0, 1600, 16000);   // a one-second buffer: it wraps around
    run(50, true);
    EXPECT_NE(user, microphone) << "there was an echo";
    EXPECT_EQ(firstDifference(user), -1);
}

// The engine rests between replies and comes back: with the user talking all along, not a sample is
// lost, repeated or left with an echo.
struct Shape {
    size_t latency, frame;
};
class EchoCancellationRestTest : public EchoCancellationTest, public ::testing::WithParamInterface<Shape> {};

TEST_P(EchoCancellationRestTest, NothingJumpsWhenTheEngineRests) {
    build(GetParam().latency, GetParam().frame);
    const int second = static_cast<int>(16000 / frame);
    run(3 * second, false);
    const int beforeReply = engine->calls;
    EXPECT_LE(beforeReply, second) << "it rests after the first second of silence";
    run(2 * second, true);
    run(3 * second, false);
    const int afterReply = engine->calls;
    run(second, false);
    EXPECT_EQ(engine->calls, afterReply) << "it rests again after the reply";
    run(2 * second, true);
    EXPECT_GT(engine->calls, afterReply);
    EXPECT_EQ(firstDifference(user), -1);
}

INSTANTIATE_TEST_SUITE_P(Shapes, EchoCancellationRestTest,
                         ::testing::Values(Shape{0, 1600}, Shape{256, 1600}, Shape{500, 160}, Shape{4000, 1600}),
                         [](const auto& info) { return "Latency" + std::to_string(info.param.latency) + "Frame" + std::to_string(info.param.frame); });

TEST_F(EchoCancellationTest, RestsAsSoonAsItsOptionsSay) {
    options.restAfterMs = 0;
    options.warmUpMs = 0;
    build(0, 1600);
    run(5, false);
    EXPECT_EQ(engine->calls, 0) << "nothing played yet";
    run(5, true);
    EXPECT_EQ(engine->calls, 5) << "only while the speaker plays, and nothing before it";
}

TEST_F(EchoCancellationTest, MutesTheFirstOfWhatIsPlayedWhileItLearns) {
    options.muteFirstMs = 1000;
    build(0, 1600);   // frames of 100 ms
    const auto muted = [this](size_t from, size_t to) {
        return std::all_of(output.begin() + static_cast<std::ptrdiff_t>(from * frame), output.begin() + static_cast<std::ptrdiff_t>(to * frame),
                           [](int16_t sample) { return sample == 0; });
    };
    run(5, false);
    EXPECT_EQ(firstDifference(user), -1) << "the user is heard before the speaker plays";
    run(6, true);
    run(3, false);
    EXPECT_TRUE(muted(5, 12)) << "while it plays, and the frame after";
    EXPECT_EQ(firstDifference(user, 12 * frame), -1) << "the user is heard in a pause";
    run(10, true);
    EXPECT_TRUE(muted(14, 18)) << "up to a second played in all";
    EXPECT_EQ(firstDifference(user, 18 * frame), -1) << "then for good";
    EXPECT_EQ(engine->calls, 24) << "the engine hears everything meanwhile";
    start();
    const size_t again = output.size() / frame;
    run(2, true);
    EXPECT_TRUE(muted(again, again + 2)) << "another session learns again";
}

TEST_F(EchoCancellationTest, AnEngineThatFailsLetsTheMicrophoneThrough) {
    build(256, 1600);
    run(5, true);
    engine->fails = true;
    const size_t failedAt = output.size();
    run(10, true);
    const int calls = engine->calls;
    run(10, true);
    EXPECT_EQ(engine->calls, calls) << "it isn't tried again";
    EXPECT_EQ(firstDifference(microphone, failedAt + 256), -1);
}

TEST_F(EchoCancellationTest, WithoutAReferenceTheMicrophonePasses) {
    build(0, 1600);
    run(30, false, true, Reference::None);
    EXPECT_EQ(firstDifference(microphone), -1);
    EXPECT_LE(engine->calls, 10) << "nothing to do after the first second";
}

TEST_F(EchoCancellationTest, ALostFrameDoesNotShiftTheRest) {
    build(0, 1600);
    run(3, false);
    run(2, false, true, Reference::Attached, true);
    const size_t after = output.size();
    run(3, false);
    EXPECT_EQ(firstDifference(user, after), -1);
}

TEST_F(EchoCancellationTest, AnotherSessionStartsAfresh) {
    build(0, 1600);
    engine->fails = true;
    run(2, true);
    engine->fails = false;
    const int calls = engine->calls;
    EXPECT_EQ(engine->resets, 1);
    start();
    EXPECT_EQ(engine->resets, 2);
    run(2, true);
    EXPECT_EQ(engine->calls, calls + 2) << "a failure counts for one session";
}

TEST_F(EchoCancellationTest, NeedsAProviderAndBothBuffers) {
    pipeline::EchoCancellationProcessor withoutProvider(nullptr, short16k);
    EXPECT_FALSE(withoutProvider.initialize());
    pipeline::EchoCancellationProcessor withoutBuffers(std::make_shared<FakeEchoCancellation>(0), short16k);
    EXPECT_FALSE(withoutBuffers.initialize());
}

} // namespace
