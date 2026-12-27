// LipSyncProcessor with a fake provider: the shapes go out before the audio they belong to, and
// upstream; the audio passes unchanged, whatever its format; each shape's delay follows the
// provider's latency and the audio still ahead; shapes whose time has passed are skipped; a reply
// that ends, fails, is interrupted or replaced closes the mouth once; audio still queued behind an
// interrupt moves nothing; a provider that throws ends the mouth movement, not the speech.

#include <VASDK/LipSyncProcessor.h>

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

using namespace va;
using transport::FrameType;
using transport::LipSyncFrame;
using transport::SynthesisState;
using va::test::waitUntil;

namespace {

constexpr int stepMilliseconds = 20;

// One shape per 20 ms at 16 kHz, its AA weight the step's number since the last reset.
class FakeLipSync : public audio::LipSyncProvider {
public:
    bool initialize(const audio::AudioConfig&) override { return true; }
    std::vector<audio::VisemeWeights> process(const float* samples, size_t count) override {
        if (throws) throw std::runtime_error("broken");
        heard.insert(heard.end(), samples, samples + count);
        _pending += count;
        std::vector<audio::VisemeWeights> shapes;
        for (; _pending >= 320; _pending -= 320) {
            audio::VisemeWeights shape{};
            shape[static_cast<size_t>(audio::Viseme::AA)] = static_cast<float>(_steps++);
            shapes.push_back(shape);
        }
        return shapes;
    }
    int frameStepMs() const override { return stepMilliseconds; }
    int latencyMs() const override { return latency; }
    void reset() override { _pending = 0; _steps = 0; ++resets; }

    std::vector<float> heard;
    int latency = 0;
    int resets = 0;
    bool throws = false;

private:
    size_t _pending = 0;
    int _steps = 0;
};

class Recorder : public pipeline::FrameProcessor {
public:
    std::string getName() const override { return "Recorder"; }
    void processFrame(std::shared_ptr<transport::Frame> frame, pipeline::FlowDirection) override {
        std::lock_guard<std::mutex> lock(_mutex);
        _frames.push_back(std::move(frame));
    }
    std::vector<std::shared_ptr<transport::Frame>> frames() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _frames;
    }

private:
    std::mutex _mutex;
    std::vector<std::shared_ptr<transport::Frame>> _frames;
};

class LipSyncTest : public ::testing::Test {
protected:
    void SetUp() override { build({16000, audio::AudioFormat::SHORT, 1}); }
    void TearDown() override { stop(); }

    void build(const audio::AudioConfig& config) {
        stop();
        provider = std::make_shared<FakeLipSync>();
        lipSync = std::make_shared<pipeline::LipSyncProcessor>(provider, config);
        before = std::make_shared<Recorder>();
        after = std::make_shared<Recorder>();
        before->setDownstream(lipSync);
        lipSync->setDownstream(after);
        for (auto& recorder : {before, after}) {
            ASSERT_TRUE(recorder->initialize());
            ASSERT_TRUE(recorder->start());
        }
    }
    void stop() {
        if (before) before->stop();
        if (after) after->stop();
    }

    std::shared_ptr<transport::SynthesisFrame> speak(size_t samples, int64_t playbackDelayMs = 0) {
        auto speech = std::make_shared<transport::SynthesisFrame>();
        speech->audioData.assign(samples * sizeof(int16_t), 1);
        speech->playbackDelayMs = playbackDelayMs;
        lipSync->processFrame(speech, pipeline::FlowDirection::DOWNSTREAM);
        return speech;
    }
    void state(SynthesisState value) {
        auto frame = std::make_shared<transport::SynthesisStateFrame>();
        frame->state = value;
        lipSync->processFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
    }
    // Everything that came out downstream, once `count` frames have.
    std::vector<std::shared_ptr<transport::Frame>> out(size_t count) {
        EXPECT_TRUE(waitUntil([&] { return after->frames().size() >= count; })) << after->frames().size() << " of " << count;
        return after->frames();
    }
    static std::shared_ptr<LipSyncFrame> mouth(const std::shared_ptr<transport::Frame>& frame) {
        return std::dynamic_pointer_cast<LipSyncFrame>(frame);
    }

    std::shared_ptr<FakeLipSync> provider;
    std::shared_ptr<pipeline::LipSyncProcessor> lipSync;
    std::shared_ptr<Recorder> before, after;
};

} // namespace

TEST_F(LipSyncTest, ShapesGoOutBeforeTheirAudioAndUpstream) {
    const auto speech = speak(1600, 70);
    const auto frames = out(2);
    const auto shapes = mouth(frames[0]);
    ASSERT_NE(shapes, nullptr) << "the shapes come first";
    EXPECT_EQ(shapes->provider, provider->getName());
    EXPECT_EQ(shapes->shapes.size(), 5u);
    EXPECT_EQ(shapes->stepMs, stepMilliseconds);
    EXPECT_EQ(shapes->offsetMs, 0);
    EXPECT_EQ(shapes->delayMs, 70);
    EXPECT_EQ(frames[1], speech) << "the audio itself passes on";
    EXPECT_EQ(speech->audioData, std::vector<char>(3200, 1)) << "unchanged";
    ASSERT_TRUE(waitUntil([&] { return !before->frames().empty(); }));
    EXPECT_EQ(before->frames()[0], frames[0]) << "the event tap gets it too";
}

TEST_F(LipSyncTest, AStepBegunInTheAudioBeforeIsDueEarlier) {
    speak(480, 100);   // 30 ms: one step, 10 ms left over
    speak(480, 130);
    const auto frames = out(4);
    const auto second = mouth(frames[2]);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->shapes.size(), 2u);
    EXPECT_EQ(second->offsetMs, -10);
    EXPECT_EQ(second->delayMs, 120) << "20 ms after the first shape";
}

TEST_F(LipSyncTest, LatencyMovesShapesEarlierAndSkipsThosePast) {
    provider->latency = 50;
    speak(1600, 0);      // due at -50, -30, -10, 10, 30 ms: the first two are over
    speak(1600, 100);
    const auto frames = out(4);
    const auto first = mouth(frames[0]), second = mouth(frames[2]);
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->shapes.size(), 3u);
    EXPECT_FLOAT_EQ(first->shapes[0][static_cast<size_t>(audio::Viseme::AA)], 2.0f);
    EXPECT_EQ(first->offsetMs, -10);
    EXPECT_EQ(first->delayMs, 0);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->shapes.size(), 5u);
    EXPECT_EQ(second->delayMs, 50);
}

// The provider needs 50 ms of audio after a sound: silence stands in for it when no more speech comes.
TEST_F(LipSyncTest, TheLastSoundsGetTheirShapes) {
    provider->latency = 50;
    const auto idle = [&](int64_t playbackDelayMs) {
        auto frame = std::make_shared<transport::SynthesisIdleFrame>();
        frame->playbackDelayMs = playbackDelayMs;
        lipSync->processFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
    };
    idle(0);              // nothing was said: nothing to finish
    speak(1600, 100);     // 100 ms, playing 100 to 200 ms from now
    idle(200);
    speak(1600, 300);     // the next sentence, after a gap
    const auto frames = out(7);
    ASSERT_EQ(frames.size(), 7u) << "idle, shapes, audio, last shapes, idle, shapes, audio";
    const auto first = mouth(frames[1]), last = mouth(frames[3]), next = mouth(frames[5]);
    ASSERT_TRUE(first && last && next);
    EXPECT_EQ(first->delayMs, 90) << "from 10 ms before the speech, not the silence ahead of that";
    EXPECT_EQ(first->shapes.size(), 3u);
    EXPECT_EQ(last->delayMs, 150) << "right after them";
    EXPECT_EQ(last->offsetMs, -50);
    EXPECT_EQ(last->shapes.size(), 3u) << "to the end of the speech";
    EXPECT_EQ(next->delayMs, 290);
    EXPECT_FLOAT_EQ(next->shapes[0][static_cast<size_t>(audio::Viseme::AA)], 2.0f) << "heard afresh";
}

TEST_F(LipSyncTest, TheEndOfAReplyClosesTheMouthOnce) {
    for (const auto end : {SynthesisState::COMPLETED, SynthesisState::INTERRUPTED, SynthesisState::ERROR}) {
        build({16000, audio::AudioFormat::SHORT, 1});
        state(SynthesisState::STARTED);
        speak(1600);
        state(end);
        state(SynthesisState::STARTED);
        const auto frames = out(6);
        ASSERT_EQ(frames.size(), 6u) << "started, shapes, audio, closed, ended, started";
        ASSERT_NE(mouth(frames[3]), nullptr) << toString(end);
        EXPECT_TRUE(mouth(frames[3])->shapes.empty()) << toString(end);
        speak(1600);
        EXPECT_FLOAT_EQ(mouth(out(8)[6])->shapes[0][static_cast<size_t>(audio::Viseme::AA)], 0.0f) << "the next reply starts afresh";
    }
}

TEST_F(LipSyncTest, AudioQueuedBehindAnInterruptMovesNothing) {
    state(SynthesisState::STARTED);
    speak(1600);
    state(SynthesisState::INTERRUPTED);
    speak(1600);   // was on its way
    const auto frames = out(6);
    EXPECT_EQ(frames.back()->getType(), FrameType::SYNTHESIS);
    EXPECT_EQ(frames.size(), 6u) << "no shapes for the stale audio";
}

TEST_F(LipSyncTest, AReplacedTurnClosesTheMouthOnlyIfItWasPlaying) {
    speak(1600);
    auto replaced = std::make_shared<transport::TurnReplacedFrame>();
    lipSync->processFrame(replaced, pipeline::FlowDirection::DOWNSTREAM);
    EXPECT_EQ(out(3)[2], replaced);
    replaced->playbackStopped = true;
    lipSync->processFrame(replaced, pipeline::FlowDirection::DOWNSTREAM);
    const auto closed = mouth(out(5)[3]);
    ASSERT_NE(closed, nullptr);
    EXPECT_TRUE(closed->shapes.empty());
}

TEST_F(LipSyncTest, AProviderThatThrowsDoesntStopTheSpeech) {
    speak(1600);
    provider->throws = true;
    const auto second = speak(1600);
    provider->throws = false;
    const auto third = speak(1600);
    const auto frames = out(5);
    ASSERT_EQ(frames.size(), 5u) << "shapes, audio, closed, audio, audio";
    ASSERT_NE(mouth(frames[2]), nullptr);
    EXPECT_TRUE(mouth(frames[2])->shapes.empty());
    EXPECT_EQ(frames[3], second);
    EXPECT_EQ(frames[4], third);
}

TEST_F(LipSyncTest, HearsMonoFloatWhateverTheFormat) {
    build({16000, audio::AudioFormat::FLOAT, 2});
    const std::vector<float> stereo{0.5f, 0.1f, -0.4f, -0.2f};
    auto speech = std::make_shared<transport::SynthesisFrame>();
    const auto* bytes = reinterpret_cast<const char*>(stereo.data());
    speech->audioData.assign(bytes, bytes + stereo.size() * sizeof(float));
    lipSync->processFrame(speech, pipeline::FlowDirection::DOWNSTREAM);
    ASSERT_EQ(provider->heard.size(), 2u);
    EXPECT_NEAR(provider->heard[0], 0.3f, 1e-6f);
    EXPECT_NEAR(provider->heard[1], -0.3f, 1e-6f);
}
