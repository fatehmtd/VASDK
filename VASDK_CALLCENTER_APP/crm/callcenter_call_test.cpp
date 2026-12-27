// A whole call by voice, with the app's own config (config/engine.txtpb): Silero, Cohere Transcribe,
// NeuTTS, LocalVQE and an LLM on llama.cpp, through the transport the app uses. The devices are simulated: the microphone
// hears the caller (NeuTTS in another voice) and the assistant's own voice from the speaker, delayed
// and reflected by the room. A real room and real devices are harder than this one.
// Skipped when a model isn't in the models folder.

#include "CallCenterTools.h"
#include "ProviderCatalog/ProviderCatalog.h"

#include <VASDK/GenericAudioSink.h>
#include <VASDK/GenericAudioSource.h>
#include <VASDK/GenericVoiceSynthesisProvider.h>
#include <VASDK/LocalTransport.h>
#include <VASDK/PlaybackHoldEnvelope.h>
#include <VASDK/engine/ProtoFileLoader.h>
#include <VASDK/engine/Runtime.h>
#include <VASDK/engine/Session.h>
#include <VASDK/flow/CompiledAgent.h>
#include <VASDK/flow/Expression.h>
#include "vasdk/engine/events.pb.h"
#include "vasdk/providers/options.pb.h"

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int sampleRate = 16000;
constexpr size_t blockSamples = sampleRate / 100;   // the devices' block, 10 ms

// The speaker, the microphone and the room between them, in real time.
class Room : public va::audio::GenericAudioSink, public va::audio::GenericAudioSource {
public:
    ~Room() override { stop(); }

    void callerSays(const std::vector<short>& pcm) {
        std::lock_guard<std::mutex> lock(_mutex);
        _caller.insert(_caller.end(), pcm.begin(), pcm.end());
    }
    /// It spoke after `since`, and has been silent for `time`.
    bool assistantDone(Clock::time_point since, std::chrono::milliseconds time) {
        std::lock_guard<std::mutex> lock(_mutex);
        return _toPlay.empty() && _lastPlayed > since && Clock::now() - _lastPlayed > time;
    }
    /// From the caller's last word to the first sound of the answer.
    int answerDelayMs() {
        std::lock_guard<std::mutex> lock(_mutex);
        return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(_answerStarted - _callerStopped).count());
    }

    // The speaker
    bool isAudioSinkReady() const override { return true; }
    bool initializeAudioSink(const va::audio::AudioConfig& config) override {
        va::audio::GenericAudioSink::_audioConfig = config;
        return config.sampleRate == sampleRate && config.format == va::audio::AudioFormat::SHORT && config.channels == 1;
    }
    void releaseAudioSink() override {}
    int writeAudio(const char* buffer, int offset, int length) override {
        const auto* samples = reinterpret_cast<const short*>(buffer) + offset;
        std::lock_guard<std::mutex> lock(_mutex);
        _toPlay.insert(_toPlay.end(), samples, samples + length);
        return length;
    }
    bool startAudioSink() override {
        if (!_running.exchange(true)) _thread = std::thread([this] { run(); });
        return true;
    }
    void stopAudioSink() override { stop(); }
    bool isAudioSinkStarted() const override { return _running; }
    int getPendingAudioBytes() const override {
        std::lock_guard<std::mutex> lock(_mutex);
        return static_cast<int>(_toPlay.size() * sizeof(short));
    }
    void flushAudio() override {
        std::lock_guard<std::mutex> lock(_mutex);
        _toPlay.clear();
    }
    void holdPlayback(va::transport::PendingPlaybackMode mode, bool held, float duckGainDecibels) override {
        _hold.setHold(mode, held, duckGainDecibels);
    }
    bool setReferenceCallback(ReferenceCallback callback) override {
        std::lock_guard<std::mutex> lock(_mutex);
        _reference = std::move(callback);
        return true;
    }

    // The microphone
    bool isAudioSourceReady() const override { return true; }
    bool initializeAudioSource(const va::audio::AudioConfig& config) override {
        va::audio::GenericAudioSource::_audioConfig = config;
        return config.sampleRate == sampleRate && config.format == va::audio::AudioFormat::SHORT && config.channels == 1;
    }
    void releaseAudioSource() override {}
    size_t getAvailableAudioSamples() const override {
        std::lock_guard<std::mutex> lock(_mutex);
        return _captured.size();
    }
    int readAudio(char* buffer, int offset, int length) override {
        auto* out = reinterpret_cast<short*>(buffer) + offset;
        std::lock_guard<std::mutex> lock(_mutex);
        if (_captured.size() < static_cast<size_t>(length)) return 0;   // whole frames only, as MiniAudioSource
        std::copy_n(_captured.begin(), length, out);
        _captured.erase(_captured.begin(), _captured.begin() + length);
        return length;
    }
    bool startAudioSource() override { return true; }
    void stopAudioSource() override {}
    bool isAudioSourceStarted() const override { return _running; }
    bool waitForData(int timeoutMs) override {
        return va::test::waitUntil([this] { return getAvailableAudioSamples() > 0; }, std::chrono::milliseconds(timeoutMs));
    }

private:
    void stop() {
        _running = false;
        if (_thread.joinable()) _thread.join();
    }
    void run() {
        constexpr size_t reflections[] = {960, 1130, 1410, 1890, 2600};   // samples after it's played: 60 ms and on
        constexpr float strengths[] = {0.5f, 0.18f, -0.12f, 0.08f, -0.05f};
        std::vector<short> played(4096, 0);   // what the speaker played last, the newest at _at - 1
        size_t at = 0;
        std::vector<short> block(blockSamples);
        auto next = Clock::now();
        while (_running) {
            {
                std::lock_guard<std::mutex> lock(_mutex);
                const size_t count = _hold.isPausedSilent() ? 0 : std::min(blockSamples, _toPlay.size());
                std::fill(block.begin(), block.end(), short{0});
                std::copy_n(_toPlay.begin(), count, block.begin());
                _toPlay.erase(_toPlay.begin(), _toPlay.begin() + static_cast<std::ptrdiff_t>(count));
                _hold.apply(block.data(), count, 1);
                const bool sounds = std::any_of(block.begin(), block.end(), [](short sample) { return std::abs(sample) > 200; });
                if (sounds) {
                    _lastPlayed = Clock::now();
                    if (_answerStarted <= _callerStopped && _caller.empty()) _answerStarted = _lastPlayed;
                }
                if (_reference) _reference(reinterpret_cast<const char*>(block.data()), block.size() * sizeof(short));
                for (size_t i = 0; i < blockSamples; ++i, ++at) {
                    played[at % played.size()] = block[i];
                    float heard = 0;
                    for (size_t r = 0; r < std::size(reflections); ++r)
                        heard += strengths[r] * played[(at + played.size() - reflections[r]) % played.size()];
                    if (!_caller.empty()) {
                        heard += _caller.front();
                        _caller.pop_front();
                        if (_caller.empty()) _callerStopped = Clock::now();
                    }
                    _captured.push_back(static_cast<short>(std::clamp(heard, -32768.0f, 32767.0f)));
                }
            }
            next += 10ms;
            std::this_thread::sleep_until(next);   // fixed wait: devices give and take a block every 10 ms
        }
    }

    mutable std::mutex _mutex;   // guards what follows, up to the thread
    std::deque<short> _toPlay, _caller, _captured;
    ReferenceCallback _reference;
    Clock::time_point _lastPlayed{}, _callerStopped{}, _answerStarted{};
    va::audio::PlaybackHoldEnvelope _hold;
    std::atomic<bool> _running{false};
    std::thread _thread;
};

// The caller's voice: a TTS whose audio is gathered until it's done.
class CallerVoice : public va::audio::VoiceSynthesisResultListener {
public:
    explicit CallerVoice(std::shared_ptr<va::audio::GenericVoiceSynthesisProvider> voice) : _voice(std::move(voice)) {
        _voice->setVoiceSynthesisResultListener(this);
    }
    ~CallerVoice() override { _voice->stopVoiceSynthesisProvider(); }
    std::vector<short> say(const std::string& text) {
        _pcm.clear();
        _done = false;
        _voice->synthesizeSpeech(text);
        EXPECT_TRUE(va::test::waitUntil([this] { return _done.load(); }, 60s)) << "the caller's voice: " << text;
        return _pcm;
    }
    void onSynthesisStarted() override {}
    void onSynthesisCompleted() override { _done = true; }
    void onSynthesisError(const std::string& error) override {
        ADD_FAILURE() << "the caller's voice: " << error;
        _done = true;
    }
    void onAudioDataReceived(const char* data, size_t size) override {
        const auto* samples = reinterpret_cast<const short*>(data);
        _pcm.insert(_pcm.end(), samples, samples + size / sizeof(short));
    }

private:
    std::shared_ptr<va::audio::GenericVoiceSynthesisProvider> _voice;
    std::vector<short> _pcm;   // the voice's thread's until _done
    std::atomic<bool> _done{false};
};

class CallCenterCall : public testing::Test {
protected:
    void SetUp() override {
        const auto models = va::test::modelsDirectory();
        if (models.empty()) GTEST_SKIP() << "no models folder given (--vasdk-models-dir)";
        for (const char* needed : {"silero_vad.onnx", "cohere_transcribe/mmproj-cohere-transcribe-2.0-nano-Q8_0.gguf",
                                   "neutts_mini/neutts-backbone-q8_0.gguf", "localvqe.gguf", "LFM2.5-1.2B-Instruct-Q4_K_M.gguf"})
            VA_REQUIRE_FILE(models / needed);

        std::string error;
        vasdk::engine::EngineConfig config, configured;   // the app's defaults, then its config over them
        config.mutable_turn_taking()->set_preset(vasdk::engine::TurnTaking::SNAPPY);
        config.mutable_turn_taking()->set_streaming_transcription(true);
        config.mutable_understanding()->set_chat_min_share(0);
        ASSERT_TRUE(va::engine::loadEngineConfig(CALLCENTER_APP_DIR "/config/engine.txtpb", configured, &error)) << error;
        config.MergeFrom(configured);
        va::engine::Runtime::Options options;
        options.modelsDir = models.string();
        options.frameSize = sampleRate / 8;
        va::engine::ProviderRegistry registry;
        va::thirdparty::registerAllProviders(registry);
        runtime = va::engine::Runtime::create(config, registry, options, &error);
        ASSERT_NE(runtime, nullptr) << error;

        vasdk::engine::ProviderSpec voice;
        voice.set_id("neutts");
        vasdk::providers::NeuttsOptions neutts;
        neutts.set_voice("oscar");   // the assistant is amelia
        ASSERT_TRUE(voice.mutable_options()->PackFrom(neutts));
        const va::engine::ProviderContext context{models.string(), options.inputAudio, options.frameSize, nullptr};
        auto provider = registry.create<va::audio::GenericVoiceSynthesisProvider>(voice, context, &error);
        ASSERT_NE(provider, nullptr) << error;
        ASSERT_TRUE(provider->startVoiceSynthesisProvider());
        caller = std::make_unique<CallerVoice>(provider);

        auto tools = std::make_shared<va::flow::FlowRegistry>();
        callcenter::registerTools(*tools);
        va::engine::Session::Options call;
        call.agent = va::flow::CompiledAgent::load(CALLCENTER_APP_DIR "/agents/callcenter/agent.txtpb", &error, nullptr, tools);
        ASSERT_NE(call.agent, nullptr) << error;
        room = std::make_shared<Room>();
        call.transport = std::make_shared<va::transport::LocalTransport>(room, room);
        session = runtime->createSession(call, &error);
        ASSERT_NE(session, nullptr) << error;
        const auto pipeline = session->describe();
        for (const char* provider : {"LocalVQE", "CohereTranscribe", "Neutts"})   // as asked, no fallback
            EXPECT_NE(pipeline.find(provider), std::string::npos) << provider << " isn't in " << pipeline;
        session->setSessionParam("caller", va::flow::stringValue("555-1234"));
        session->addListener([this](const vasdk::engine::Event& event) { onEvent(event); });
        ASSERT_TRUE(session->start(&error)) << error;
    }
    void TearDown() override {
        if (session) session->stop();
        for (const auto& line : log) std::printf("%s\n", line.c_str());
    }

    void onEvent(const vasdk::engine::Event& event) {
        std::lock_guard<std::mutex> lock(mutex);
        if (event.has_transcript() && event.transcript().is_final()) {
            heard.push_back(event.transcript().text());
            log.push_back("  heard: " + heard.back());
        }
        if (event.has_agent_reply() && event.agent_reply().is_final()) {
            replies += event.agent_reply().text() + "\n";
            repliedAt = Clock::now();
            log.push_back("  reply: " + event.agent_reply().text());
        }
        if (event.has_agent_state() && event.agent_state().transition() == "BARGE_IN_INTERRUPT") {
            ++interruptions;
            log.push_back("  (interrupted)");
        }
        if (event.has_error()) log.push_back("  error: " + event.error().ShortDebugString());
        if (event.has_session_ended()) ended = true;
    }
    bool replied(const std::string& words) {
        std::lock_guard<std::mutex> lock(mutex);
        return replies.find(words) != std::string::npos;
    }
    size_t replyCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return static_cast<size_t>(std::count(replies.begin(), replies.end(), '\n'));
    }
    Clock::time_point lastReplyAt() {
        std::lock_guard<std::mutex> lock(mutex);
        return repliedAt;
    }
    /// The assistant says `words` and finishes speaking.
    testing::AssertionResult waitForReply(const std::string& words) {
        const bool said = va::test::waitUntil([&] { return replied(words) && room->assistantDone(lastReplyAt(), 600ms); }, 30s);
        return said ? testing::AssertionSuccess() : testing::AssertionFailure() << "no \"" << words << "\"";
    }
    void say(const std::string& text) {
        const auto pcm = caller->say(text);
        {
            std::lock_guard<std::mutex> lock(mutex);
            log.push_back("caller: " + text);
        }
        room->callerSays(pcm);
    }
    void logDelay() {
        std::lock_guard<std::mutex> lock(mutex);
        log.push_back("  answered after " + std::to_string(room->answerDelayMs()) + " ms");
    }

    std::shared_ptr<va::engine::Runtime> runtime;
    std::shared_ptr<Room> room;
    std::unique_ptr<CallerVoice> caller;
    std::mutex mutex;   // guards what follows
    std::vector<std::string> heard, log;
    std::string replies;
    Clock::time_point repliedAt{};
    int interruptions = 0;
    std::atomic<bool> ended{false};
    std::shared_ptr<va::engine::Session> session;   // last: it goes first, and its events with it
};

TEST_F(CallCenterCall, SchedulesARepairOnOpenSpeakers) {
    ASSERT_TRUE(waitForReply("What do you need?"));
    struct Line { const char *said, *reply; };
    for (const Line& line : {Line{"I need to schedule a repair.", "make, model and year"},
                             Line{"A 2019 Toyota Camry.", "What day should we call you?"},
                             Line{"Next Tuesday.", "Shall I schedule it?"},
                             Line{"Yes, please.", "Is there anything else"}}) {
        say(line.said);
        ASSERT_TRUE(waitForReply(line.reply)) << "after \"" << line.said << "\"";
        logDelay();
    }
    say("No, that's all.");
    EXPECT_TRUE(va::test::waitUntil([this] { return ended.load(); }, 30s)) << "the agent ends the call";

    const auto callbacks = callcenter::scheduledCallbacks();
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_NE(callbacks[0].dump().find("camry"), std::string::npos) << callbacks[0].dump();
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(interruptions, 0) << "the assistant interrupted itself";
    EXPECT_EQ(heard.size(), 5u) << "the caller's five lines and nothing of the assistant's";
}

TEST_F(CallCenterCall, TheLlmAnswersWhatTheCallFlowDoesNot) {
    ASSERT_TRUE(waitForReply("What do you need?"));
    say("How are you doing today?");
    ASSERT_TRUE(va::test::waitUntil([this] { return replyCount() >= 2; }, 30s));
    EXPECT_FALSE(replied("Sorry, I can't help with that here.")) << "the agent's own answer, without an LLM";
    ASSERT_TRUE(waitForReply(""));
    say("I need to schedule a repair.");
    EXPECT_TRUE(waitForReply("make, model and year")) << "and the call flow goes on";
}

TEST_F(CallCenterCall, TheCallerInterruptsTheGreeting) {
    ASSERT_TRUE(va::test::waitUntil([this] { return replied("What do you need?"); }, 30s));
    const auto pcm = caller->say("I need to schedule a repair.");
    std::this_thread::sleep_for(4s);   // fixed wait: past mute_first_ms, into the rest of the greeting
    ASSERT_FALSE(room->assistantDone({}, 500ms)) << "the greeting is over already";
    room->callerSays(pcm);
    EXPECT_TRUE(waitForReply("make, model and year"));
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(interruptions, 1);
}

} // namespace
