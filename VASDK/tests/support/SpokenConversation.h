// A whole conversation by voice, with real models and no devices, for an app's own test: a simulated
// speaker, room and microphone, a user who speaks with a TTS voice, and a fixture that waits for
// what the assistant says. The microphone hears the user and the assistant's own voice, delayed and
// reflected by the room. A real room and real devices are harder than this one.
// For tests that link VASDK (vasdk_test_support alone doesn't).
#pragma once

#include "TestSupport.h"

#include <VASDK/GenericAudioSink.h>
#include <VASDK/GenericAudioSource.h>
#include <VASDK/GenericVoiceSynthesisProvider.h>
#include <VASDK/PlaybackHoldEnvelope.h>
#include <VASDK/engine/ProviderRegistry.h>
#include <VASDK/engine/Session.h>
#include "vasdk/engine/events.pb.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace va::test {

// The speaker, the microphone and the room between them, in real time.
class SimulatedRoom : public va::audio::GenericAudioSink, public va::audio::GenericAudioSource {
public:
    static constexpr int sampleRate = 16000;
    static constexpr size_t blockSamples = sampleRate / 100;   // the devices' block, 10 ms
    static constexpr size_t frameSamples = sampleRate / 10;    // the pipeline's frame, 100 ms

    ~SimulatedRoom() override { stop(); }

    void userSays(const std::vector<short>& pcm) {
        std::lock_guard<std::mutex> lock(_mutex);
        if (userStartsAtMs >= 0)   // silence up to that place in a frame
            _user.insert(_user.end(), (frameSamples + userStartsAtMs * sampleRate / 1000 - _recorded % frameSamples) % frameSamples, short{0});
        _user.insert(_user.end(), pcm.begin(), pcm.end());
    }
    /// Where in the microphone's 100 ms frame the user starts to speak, in steps of 10 ms: it decides which
    /// short silences fill a frame and count as a pause. -1: wherever it falls. Set before userSays().
    int userStartsAtMs = -1;
    /// It spoke after `since`, and has been silent for `time`.
    bool assistantDone(std::chrono::steady_clock::time_point since, std::chrono::milliseconds time) {
        std::lock_guard<std::mutex> lock(_mutex);
        return _toPlay.empty() && _lastPlayed > since && std::chrono::steady_clock::now() - _lastPlayed > time;
    }
    /// From the user's last word to the first sound of the answer.
    int answerDelayMs() {
        std::lock_guard<std::mutex> lock(_mutex);
        return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(_answerStarted - _userStopped).count());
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
        return waitUntil([this] { return getAvailableAudioSamples() > 0; }, std::chrono::milliseconds(timeoutMs));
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
        auto next = std::chrono::steady_clock::now();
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
                    _lastPlayed = std::chrono::steady_clock::now();
                    if (_answerStarted <= _userStopped && _user.empty()) _answerStarted = _lastPlayed;
                }
                if (_reference) _reference(reinterpret_cast<const char*>(block.data()), block.size() * sizeof(short));
                _recorded += blockSamples;
                for (size_t i = 0; i < blockSamples; ++i, ++at) {
                    played[at % played.size()] = block[i];
                    float heard = 0;
                    for (size_t r = 0; r < std::size(reflections); ++r)
                        heard += strengths[r] * played[(at + played.size() - reflections[r]) % played.size()];
                    if (!_user.empty()) {
                        heard += _user.front();
                        _user.pop_front();
                        if (_user.empty()) _userStopped = std::chrono::steady_clock::now();
                    }
                    _captured.push_back(static_cast<short>(std::clamp(heard, -32768.0f, 32767.0f)));
                }
            }
            next += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(next);   // fixed wait: devices give and take a block every 10 ms
        }
    }

    mutable std::mutex _mutex;   // guards what follows, up to the thread
    std::deque<short> _toPlay, _user, _captured;
    size_t _recorded = 0;   // samples the microphone has taken since the start
    ReferenceCallback _reference;
    std::chrono::steady_clock::time_point _lastPlayed{}, _userStopped{}, _answerStarted{};
    va::audio::PlaybackHoldEnvelope _hold;
    std::atomic<bool> _running{false};
    std::thread _thread;
};

// The user's voice: a TTS whose audio is gathered until it's done.
class UserVoice : public va::audio::VoiceSynthesisResultListener {
public:
    explicit UserVoice(std::shared_ptr<va::audio::GenericVoiceSynthesisProvider> voice) : _voice(std::move(voice)) {
        _voice->setVoiceSynthesisResultListener(this);
    }
    ~UserVoice() override { _voice->stopVoiceSynthesisProvider(); }
    std::vector<short> say(const std::string& text) {
        _pcm.clear();
        _done = false;
        _voice->synthesizeSpeech(text);
        EXPECT_TRUE(waitUntil([this] { return _done.load(); }, std::chrono::seconds(60))) << "the user's voice: " << text;
        return _pcm;
    }
    void onSynthesisStarted() override {}
    void onSynthesisCompleted() override { _done = true; }
    void onSynthesisError(const std::string& error) override {
        ADD_FAILURE() << "the user's voice: " << error;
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

// A conversation in the simulated room. A test's SetUp calls giveUserVoice(), makes `session` (its
// transport: a LocalTransport on `room`), then calls start().
class SpokenConversation : public testing::Test {
protected:
    void TearDown() override {
        if (session) session->stop();
        for (const auto& line : log) std::printf("%s\n", line.c_str());
    }
    void giveUserVoice(const engine::ProviderRegistry& registry, const vasdk::engine::ProviderSpec& voice, const std::string& modelsDir) {
        const engine::ProviderContext context{modelsDir, {SimulatedRoom::sampleRate, audio::AudioFormat::SHORT, 1}, SimulatedRoom::sampleRate / 10, nullptr};
        std::string error;
        auto provider = registry.create<audio::GenericVoiceSynthesisProvider>(voice, context, &error);
        ASSERT_NE(provider, nullptr) << error;
        ASSERT_TRUE(provider->startVoiceSynthesisProvider());
        user = std::make_unique<UserVoice>(provider);
    }
    void start() {
        std::string error;
        session->addListener([this](const vasdk::engine::Event& event) { onEvent(event); });
        ASSERT_TRUE(session->start(&error)) << error;
    }

    void onEvent(const vasdk::engine::Event& event) {
        std::lock_guard<std::mutex> lock(mutex);
        if (event.has_transcript() && event.transcript().is_final()) {
            heard.push_back(event.transcript().text());
            log.push_back("  heard: " + heard.back());
        }
        if (event.has_agent_reply() && event.agent_reply().is_final()) {
            replies += event.agent_reply().text() + "\n";
            repliedAt = std::chrono::steady_clock::now();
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
    std::chrono::steady_clock::time_point lastReplyAt() {
        std::lock_guard<std::mutex> lock(mutex);
        return repliedAt;
    }
    /// The assistant says `words` and finishes speaking.
    testing::AssertionResult waitForReply(const std::string& words) {
        const bool said = waitUntil([&] { return replied(words) && room->assistantDone(lastReplyAt(), std::chrono::milliseconds(600)); },
                                    std::chrono::seconds(30));
        return said ? testing::AssertionSuccess() : testing::AssertionFailure() << "no \"" << words << "\"";
    }
    void say(const std::string& text) {
        const auto pcm = user->say(text);
        {
            std::lock_guard<std::mutex> lock(mutex);
            log.push_back("user: " + text);
        }
        room->userSays(pcm);
    }
    void logDelay() {
        std::lock_guard<std::mutex> lock(mutex);
        log.push_back("  answered after " + std::to_string(room->answerDelayMs()) + " ms");
    }

    std::shared_ptr<SimulatedRoom> room = std::make_shared<SimulatedRoom>();
    std::unique_ptr<UserVoice> user;
    std::mutex mutex;   // guards what follows
    std::vector<std::string> heard, log;
    std::string replies;
    std::chrono::steady_clock::time_point repliedAt{};
    int interruptions = 0;
    std::atomic<bool> ended{false};
    std::shared_ptr<va::engine::Session> session;   // last: it goes first, and its events with it
};

} // namespace va::test
