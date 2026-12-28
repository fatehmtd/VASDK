// Echo cancellation in a session, named by the engine config: a room whose microphone hears its
// speaker. Without it the assistant interrupts itself; with it the reply plays to its end and the
// user still interrupts it. Then the same through the C API, where the app plays the speech and
// says what its speaker plays.

#include "engine_test_fakes.h"

#include <VASDK/EchoCancellationProvider.h>
#include <VASDK/GenericAudioDSPProvider.h>
#include <VASDK/GenericAudioSink.h>
#include <VASDK/GenericAudioSource.h>
#include <VASDK/VAEngine.h>
#include <VASDK/c/vasdk.h>
#include "vasdk/engine/events.pb.h"

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace va;
using namespace std::chrono_literals;
using va::test::waitUntil;

namespace {

constexpr size_t blockSamples = 160;       // the devices' blocks: 10 ms at 16 kHz
constexpr size_t echoDelay = 480;   // the speaker's sound reaches the microphone 30 ms later, half as loud

int peakOf(const int16_t* pcm, size_t samples) {
    int peak = 0;
    for (size_t i = 0; i < samples; ++i) peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
    return peak;
}

// A speaker and a microphone in one room, on a clock of their own.
class Room {
public:
    ~Room() { stop(); }
    void start() {
        if (!_running.exchange(true)) _clock = std::thread([this] { run(); });
    }
    void stop() {
        _running = false;
        if (_clock.joinable()) _clock.join();
    }

    std::atomic<bool> userSpeaks{false};
    std::chrono::milliseconds lateStart{0};   // its clock's thread wakes this late, then catches up at once

    std::mutex mutex;   // guards what follows
    std::deque<int16_t> toPlay, heard;
    audio::GenericAudioSink::ReferenceCallback reference;

private:
    void run() {
        auto next = std::chrono::steady_clock::now();
        std::vector<int16_t> played(echoDelay, 0);
        size_t at = 0;
        std::this_thread::sleep_for(lateStart);   // fixed wait: a busy machine
        while (_running) {
            next += 10ms;
            std::this_thread::sleep_until(next);   // fixed wait: the devices' clock
            std::lock_guard<std::mutex> lock(mutex);
            std::vector<int16_t> block(blockSamples, 0);
            const size_t count = std::min(blockSamples, toPlay.size());
            std::copy_n(toPlay.begin(), count, block.begin());
            toPlay.erase(toPlay.begin(), toPlay.begin() + static_cast<long>(count));
            if (reference) reference(reinterpret_cast<const char*>(block.data()), block.size() * sizeof(int16_t));
            played.insert(played.end(), block.begin(), block.end());
            for (size_t i = 0; i < blockSamples; ++i, ++at) {
                const double user = userSpeaks ? 5000.0 * std::sin(2.0 * 3.14159265 * 300.0 * static_cast<double>(at) / 16000.0) : 0.0;
                heard.push_back(static_cast<int16_t>(user + played[at] / 2));
            }
        }
    }
    std::atomic<bool> _running{false};
    std::thread _clock;
};

class RoomMicrophone : public audio::GenericAudioSource {
public:
    explicit RoomMicrophone(std::shared_ptr<Room> room) : _room(std::move(room)) {}
    bool isAudioSourceReady() const override { return true; }
    bool initializeAudioSource(const audio::AudioConfig&) override { return true; }
    void releaseAudioSource() override {}
    size_t getAvailableAudioSamples() const override {
        std::lock_guard<std::mutex> lock(_room->mutex);
        return _room->heard.size();
    }
    int readAudio(char* buffer, int offset, int length) override {
        std::lock_guard<std::mutex> lock(_room->mutex);
        if (_room->heard.size() < static_cast<size_t>(length)) return 0;
        std::copy_n(_room->heard.begin(), length, reinterpret_cast<int16_t*>(buffer) + offset);
        _room->heard.erase(_room->heard.begin(), _room->heard.begin() + length);
        return length;
    }
    bool startAudioSource() override { _room->start(); return true; }
    void stopAudioSource() override { _room->stop(); }
    bool isAudioSourceStarted() const override { return true; }

private:
    std::shared_ptr<Room> _room;
};

class RoomSpeaker : public audio::GenericAudioSink {
public:
    explicit RoomSpeaker(std::shared_ptr<Room> room) : _room(std::move(room)) {}
    bool isAudioSinkReady() const override { return true; }
    bool initializeAudioSink(const audio::AudioConfig& config) override { _audioConfig = config; return true; }
    void releaseAudioSink() override {}
    int writeAudio(const char* buffer, int offset, int length) override {
        const auto* pcm = reinterpret_cast<const int16_t*>(buffer) + offset;
        std::lock_guard<std::mutex> lock(_room->mutex);
        _room->toPlay.insert(_room->toPlay.end(), pcm, pcm + length);
        return length;
    }
    bool startAudioSink() override { return true; }
    void stopAudioSink() override {}
    bool isAudioSinkStarted() const override { return true; }
    int getPendingAudioBytes() const override {
        std::lock_guard<std::mutex> lock(_room->mutex);
        return static_cast<int>(_room->toPlay.size() * sizeof(int16_t));
    }
    void flushAudio() override {
        std::lock_guard<std::mutex> lock(_room->mutex);
        _room->toPlay.clear();
    }
    bool setReferenceCallback(ReferenceCallback callback) override {
        std::lock_guard<std::mutex> lock(_room->mutex);
        _room->reference = std::move(callback);
        return true;
    }

private:
    std::shared_ptr<Room> _room;
};

class LoudnessVad : public fakes::FakeVad {
public:
    std::vector<VADResult> detectVoiceActivity(const char* buffer, size_t offset, size_t samples) const override {
        if (peakOf(reinterpret_cast<const int16_t*>(buffer) + offset, samples) < 1000) return {};
        return {{offset, samples, 1.0f}};
    }
};

// Says everything as two seconds of noise.
class NoiseVoice : public fakes::FakeTts {
public:
    bool synthesizeSpeech(const std::string&) override {
        std::mt19937 random(7);
        std::vector<int16_t> speech(2 * 16000);
        for (auto& sample : speech) sample = static_cast<int16_t>(static_cast<int>(random() % 16000) - 8000);
        auto* listener = getVoiceSynthesisResultListener();
        listener->onSynthesisStarted();
        listener->onAudioDataReceived(reinterpret_cast<const char*>(speech.data()), speech.size() * sizeof(int16_t));
        listener->onSynthesisCompleted();
        return true;
    }
};

// Finds the echo's delay and level in every piece by correlation, and subtracts it.
class CorrelatingCanceller : public audio::EchoCancellationProvider {
public:
    std::string getName() const override { return "correlating"; }
    bool initialize(const audio::AudioConfig&) override { return true; }
    bool cancelEcho(const char* microphone, const char* played, char* output, size_t count) override {
        const auto* heard = reinterpret_cast<const int16_t*>(microphone);
        const auto* spoken = reinterpret_cast<const int16_t*>(played);
        auto* out = reinterpret_cast<int16_t*>(output);
        _played.insert(_played.end(), spoken, spoken + count);
        const float* now = _played.data() + longestDelay;
        size_t delay = 0;
        double best = 0.0, gain = 0.0;
        for (size_t candidate = 0; candidate < longestDelay; ++candidate) {
            double match = 0.0, energy = 1.0;
            for (size_t i = 0; i < count; ++i) {
                const double reference = *(now + i - candidate);
                match += reference * heard[i];
                energy += reference * reference;
            }
            if (match > 0.0 && match * match / energy > best) {
                best = match * match / energy;
                delay = candidate;
                gain = match / energy;
            }
        }
        for (size_t i = 0; i < count; ++i) out[i] = static_cast<int16_t>(heard[i] - gain * *(now + i - delay));
        _played.erase(_played.begin(), _played.begin() + static_cast<long>(count));
        return true;
    }

private:
    static constexpr size_t longestDelay = 1200;
    std::vector<float> _played = std::vector<float>(longestDelay, 0.0f);
};

// Passes the audio on; keeps the loudest it heard.
class PeakDsp : public audio::GenericAudioDSPProvider {
public:
    explicit PeakDsp(std::shared_ptr<std::atomic<int>> peak) : _peak(std::move(peak)) {}
    std::string getName() const override { return "peak"; }
    bool initialize(const audio::AudioConfig&) override { return true; }
    void release() override {}
    size_t processAudio(const char* input, char* output, size_t samples) override {
        std::copy_n(input, samples * sizeof(int16_t), output);
        *_peak = std::max(_peak->load(), peakOf(reinterpret_cast<const int16_t*>(input), samples));
        return samples;
    }

private:
    std::shared_ptr<std::atomic<int>> _peak;
};

class EchoCancellationSessionTest : public ::testing::Test {
protected:
    void SetUp() override {
        registry.add<audio::VADProvider>("loudness", [](const engine::ProviderContext&) { return std::make_shared<LoudnessVad>(); });
        registry.add<audio::GenericTranscriptionProvider>("none", [](const engine::ProviderContext&) { return std::make_shared<fakes::FakeStt>(); });
        registry.add<audio::GenericVoiceSynthesisProvider>("noise", [](const engine::ProviderContext& context) {
            auto voice = std::make_shared<NoiseVoice>();
            voice->setAudioConfiguration(context.audio);   // how long its speech plays follows from it
            return voice;
        });
        registry.add<audio::GenericAudioSource>("room", [this](const engine::ProviderContext&) { return std::make_shared<RoomMicrophone>(room); });
        registry.add<audio::GenericAudioSink>("room", [this](const engine::ProviderContext&) { return std::make_shared<RoomSpeaker>(room); });
        registry.add<audio::EchoCancellationProvider>("correlating", [](const engine::ProviderContext&) { return std::make_shared<CorrelatingCanceller>(); });
        registry.add<audio::GenericAudioDSPProvider>("peak", [this](const engine::ProviderContext&) { return std::make_shared<PeakDsp>(dspPeak); });
        config.mutable_providers()->mutable_audio_input()->set_id("room");
        config.mutable_providers()->mutable_audio_output()->set_id("room");
        // Any speech over the assistant interrupts it, whatever the words
        config.mutable_turn_taking()->mutable_backchannel()->set_enabled(false);
    }
    void TearDown() override {
        if (session) session->stop();
    }
    void start(VAEngine::Options options = {}) {
        std::string error;
        session = VAEngine::create(config, registry, options, &error);
        ASSERT_NE(session, nullptr) << error;
        session->addListener([this](const vasdk::engine::Event& event) {
            if (event.has_user_speech() && event.user_speech().state() == vasdk::engine::UserSpeech::STARTED) ++speechStarts;
            if (event.has_agent_state() && event.agent_state().transition() == "BARGE_IN_INTERRUPT") ++interruptions;
            if (event.has_agent_state() && event.agent_state().transition() == "SYNTHESIS_COMPLETED") ++repliesFinished;
        });
        ASSERT_TRUE(session->start(&error)) << error;
    }

    std::shared_ptr<Room> room = std::make_shared<Room>();
    std::shared_ptr<std::atomic<int>> dspPeak = std::make_shared<std::atomic<int>>(0);
    std::atomic<int> speechStarts{0}, interruptions{0}, repliesFinished{0};
    engine::ProviderRegistry registry;
    vasdk::engine::EngineConfig config;
    std::unique_ptr<VAEngine> session;
};

TEST_F(EchoCancellationSessionTest, WithoutItTheAssistantInterruptsItself) {
    ASSERT_NO_FATAL_FAILURE(start());
    session->say("A long reply.");
    EXPECT_TRUE(waitUntil([&] { return interruptions > 0; }, 5s));
}

TEST_F(EchoCancellationSessionTest, OnlyTheUserInterruptsTheAssistant) {
    config.mutable_providers()->mutable_echo_cancellation()->set_id("correlating");
    config.mutable_providers()->mutable_audio_dsp()->set_id("peak");
    ASSERT_NO_FATAL_FAILURE(start());
    const auto pipeline = session->describe();
    const auto echo = pipeline.find("EchoCancellationProcessor (correlating)"), dsp = pipeline.find("AudioDSPProcessor (peak)");
    ASSERT_NE(echo, std::string::npos) << pipeline;
    EXPECT_LT(echo, dsp) << "the echo goes before anything else changes the audio: " << pipeline;

    session->say("A long reply.");
    EXPECT_TRUE(waitUntil([&] { return repliesFinished == 1; }, 10s)) << "the reply plays to its end";
    EXPECT_EQ(speechStarts, 0);
    EXPECT_EQ(interruptions, 0);

    session->say("Another long reply.");
    ASSERT_TRUE(waitUntil([&] {
        std::lock_guard<std::mutex> lock(room->mutex);
        return !room->toPlay.empty() && room->toPlay.size() < 28000;
    }, 5s)) << "it is being said";
    EXPECT_EQ(interruptions, 0);
    room->userSpeaks = true;
    EXPECT_TRUE(waitUntil([&] { return interruptions == 1; }, 5s)) << "the user is heard over it";
    EXPECT_GT(*dspPeak, 1000) << "the DSP reads what echo cancellation wrote";
}

// Keeps how it was asked to line the two up.
class ReferenceTransport : public fakes::FakeTransport {
public:
    bool enablePlaybackReference(const audio::PlaybackReferenceOptions& options) override {
        asked = options;
        return true;
    }
    audio::PlaybackReferenceOptions asked;
};

TEST_F(EchoCancellationSessionTest, TheConfigSetsHowTheReferenceIsLinedUp) {
    config.mutable_providers()->clear_audio_input();
    config.mutable_providers()->clear_audio_output();
    config.mutable_providers()->mutable_echo_cancellation()->set_id("correlating");
    auto* settings = config.mutable_echo_cancellation();
    settings->set_longest_unread_ms(3000);
    settings->set_clock_check_ms(1000);
    settings->set_spare_ms(4);
    settings->set_clock_report_seconds(0);
    auto transport = std::make_shared<ReferenceTransport>();
    VAEngine::Options options;
    options.transport = transport;
    ASSERT_NO_FATAL_FAILURE(start(options));
    EXPECT_EQ(transport->asked.longestUnreadMs, 3000);
    EXPECT_EQ(transport->asked.clockCheckMs, 1000);
    EXPECT_EQ(transport->asked.spareMs, 4);
    EXPECT_EQ(transport->asked.clockReportSeconds, 0);
    EXPECT_EQ(transport->asked.stallMs, audio::PlaybackReferenceOptions().stallMs) << "unset: the default";
}

TEST_F(EchoCancellationSessionTest, AMicrophoneReadLateIsStillLinedUp) {
    config.mutable_providers()->mutable_echo_cancellation()->set_id("correlating");
    room->lateStart = 300ms;   // several frames wait at the first read
    ASSERT_NO_FATAL_FAILURE(start());
    session->say("A long reply.");
    EXPECT_TRUE(waitUntil([&] { return repliesFinished == 1; }, 10s)) << "the reply plays to its end";
    EXPECT_EQ(speechStarts, 0);
    EXPECT_EQ(interruptions, 0);
}

TEST_F(EchoCancellationSessionTest, ATransportWithoutAReferenceStillWorks) {
    config.mutable_providers()->clear_audio_input();
    config.mutable_providers()->clear_audio_output();
    config.mutable_providers()->mutable_echo_cancellation()->set_id("correlating");
    VAEngine::Options options;
    options.transport = std::make_shared<fakes::FakeTransport>();
    ASSERT_NO_FATAL_FAILURE(start(options));
    EXPECT_NE(session->describe().find("EchoCancellationProcessor"), std::string::npos);
}

TEST_F(EchoCancellationSessionTest, AnEngineThatIsNotBuiltInFailsTheSession) {
    config.mutable_providers()->mutable_echo_cancellation()->set_id("nowhere");
    std::string error;
    EXPECT_EQ(VAEngine::create(config, registry, {}, &error), nullptr);
    EXPECT_NE(error.find("Echo cancellation"), std::string::npos) << error;
}

TEST_F(EchoCancellationSessionTest, NoneTurnsItOff) {
    config.mutable_providers()->mutable_echo_cancellation()->set_id("none");
    ASSERT_NO_FATAL_FAILURE(start());
    EXPECT_EQ(session->describe().find("EchoCancellationProcessor"), std::string::npos);
}

// ---- The C API: an engine written in C, and an app that plays the speech itself

struct App {
    std::atomic<int> resets{0};
    std::mutex mutex;   // guards what follows
    std::vector<short> cleaned;
};

void* makeInstance(vasdk_sink*, int, void* user) { return user; }
float neverSpeech(void*, const short*, size_t) { return 0.0f; }
void hearNothing(void*, const short*, size_t) {}
int sayNothing(void*, const char*) { return 1; }
int subtractHalf(void*, const short* microphone, const short* played, short* output, size_t samples) {
    for (size_t i = 0; i < samples; ++i) output[i] = static_cast<short>(microphone[i] - played[i] / 2);
    return 1;
}
void countReset(void* instance) { ++static_cast<App*>(instance)->resets; }
void keepCleaned(short* pcm, size_t samples, int, void* user) {
    auto& app = *static_cast<App*>(user);
    std::lock_guard<std::mutex> lock(app.mutex);
    app.cleaned.insert(app.cleaned.end(), pcm, pcm + samples);
}

TEST(EchoCancellationCApi, TheAppSaysWhatItsSpeakerPlays) {
    App app;
    vasdk_providers* providers = vasdk_providers_create();
    vasdk_providers_add_vad(providers, "app", makeInstance, nullptr, neverSpeech, &app);
    vasdk_providers_add_stt(providers, "app", makeInstance, nullptr, nullptr, hearNothing, nullptr, nullptr, &app);
    vasdk_providers_add_tts(providers, "app", makeInstance, nullptr, sayNothing, nullptr, &app);
    EXPECT_EQ(vasdk_providers_add_echo_cancellation(providers, "half", makeInstance, nullptr, nullptr, nullptr, 0, &app), 0) << "no callback";
    EXPECT_EQ(vasdk_providers_add_echo_cancellation(providers, "half", makeInstance, nullptr, subtractHalf, nullptr, -1, &app), 0);
    ASSERT_NE(vasdk_providers_add_echo_cancellation(providers, "half", makeInstance, nullptr, subtractHalf, countReset, 0, &app), 0);

    const std::string config = R"(providers { vad { id: "app" } stt { id: "app" } tts { id: "app" } echo_cancellation { id: "half" } })";
    char* error = nullptr;
    vasdk_runtime* runtime = vasdk_runtime_create_config(config.data(), config.size(), VASDK_FORMAT_TEXT, providers, nullptr, 0, &error);
    ASSERT_NE(runtime, nullptr) << (error ? error : "");
    for (int conversation = 1; conversation <= 2; ++conversation) {   // the second reuses the first's engine
        app.cleaned.clear();
        vasdk_session* session = vasdk_runtime_session_create(runtime, nullptr, nullptr, 0, VASDK_FORMAT_BINARY, &error);
        ASSERT_NE(session, nullptr) << (error ? error : "");
        ASSERT_NE(vasdk_session_add_audio_processor(session, VASDK_SLOT_AFTER_INPUT, keepCleaned, &app), 0);
        ASSERT_EQ(vasdk_session_start(session, &error), 1) << (error ? error : "");
        EXPECT_EQ(app.resets, conversation);

        std::vector<short> user;
        for (int block = 0; block < 300; ++block) {   // 3 s in the 10 ms blocks of an app's duplex device
            std::vector<short> played(blockSamples), heard(blockSamples);
            for (size_t i = 0; i < blockSamples; ++i) {
                played[i] = static_cast<short>((block * 160 + static_cast<int>(i)) * 7 % 9000);
                user.push_back(static_cast<short>(1 + (block * 160 + static_cast<int>(i)) * 3 % 500));
                heard[i] = static_cast<short>(user.back() + played[i] / 2);
            }
            vasdk_session_push_reference(session, played.data(), played.size());
            vasdk_session_push_audio(session, heard.data(), heard.size());
        }
        EXPECT_TRUE(waitUntil([&] { std::lock_guard<std::mutex> lock(app.mutex); return app.cleaned.size() >= user.size(); }, 5s));
        vasdk_session_free(session);
        ASSERT_EQ(app.cleaned.size(), user.size());
        int furthest = 0;
        for (size_t i = 0; i < user.size(); ++i) furthest = std::max(furthest, std::abs(app.cleaned[i] - user[i]));
        EXPECT_LE(furthest, 1) << "the user alone is left, to the rounding, in conversation " << conversation;
    }
    vasdk_runtime_free(runtime);
    vasdk_providers_free(providers);
}

} // namespace
