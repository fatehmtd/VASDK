// Fake transport and providers for VAEngine tests: no audio devices, no models.
#pragma once

#include <VASDK/AgentStateProcessor.h>
#include <VASDK/FrameProcessor.h>
#include <VASDK/GenericTranscriptionProvider.h>
#include <VASDK/GenericVoiceSynthesisProvider.h>
#include <VASDK/Pipeline.h>
#include <VASDK/Transport.h>
#include <VASDK/VAEngine.h>
#include <VASDK/VADProvider.h>
#include <VASDK/engine/ProviderRegistry.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fakes {

using namespace va;

class FakeTransport : public transport::AudioTransport {
public:
    std::string getName() const override { return "FakeTransport"; }
    std::string getDescription() const override { return "test"; }
    bool initialize() override { return true; }
    bool start() override { setState(transport::TransportState::CONNECTED); return true; }
    void stop() override { setState(transport::TransportState::DISCONNECTED); }
    void release() override {}
    bool sendFrame(std::shared_ptr<transport::Frame>) override { return true; }
    void setInputAudioConfig(const audio::AudioConfig& config) override { inputAudio = config; }
    void setOutputAudioConfig(const audio::AudioConfig& config) override { outputAudio = config; }
    audio::AudioConfig inputAudio{}, outputAudio{};
    void setFrameSize(size_t samples) override { frameSize = samples; }
    void setRingBuffer(std::shared_ptr<AudioRingBuffer> buffer) override { ringBuffer = buffer; }
    size_t frameSize = 0;
    std::shared_ptr<AudioRingBuffer> ringBuffer;
};

class FakeVad : public audio::VADProvider {
public:
    bool initialize(const audio::AudioConfig&, int) override { return true; }
    void release() override {}
    std::vector<VADResult> detectVoiceActivity(const char*, size_t, size_t) const override { return {}; }
};

class FakeStt : public audio::GenericTranscriptionProvider {
public:
    bool initializeTranscriptionProvider() override { return true; }
    void releaseTranscriptionProvider() override {}
    void setAudioConfiguration(const audio::AudioConfig& config) override { _config = config; }
    audio::AudioConfig getAudioConfiguration() const override { return _config; }
    size_t writeAudioData(const uint8_t*, size_t size) override { return size; }
    void setTranscriptionResultListener(audio::TranscriptionResultListener* listener) override { _listener = listener; }
    audio::TranscriptionResultListener* getTranscriptionResultListener() const override { return _listener; }
    bool startTranscriptionProvider() override { _running = true; return true; }
    void stopTranscriptionProvider() override { _running = false; }
    bool isTranscriptionProviderRunning() const override { return _running; }

private:
    audio::AudioConfig _config{};
    audio::TranscriptionResultListener* _listener = nullptr;
    bool _running = false;
};

// Scores a correct short answer low, and says so.
class UnsureStt : public FakeStt {
public:
    float minInterruptConfidence() const override { return 0.2f; }
};

// Records what it is asked to say; a worker plays 100 ms of audio per call, like a local TTS.
class FakeTts : public audio::GenericVoiceSynthesisProvider {
public:
    ~FakeTts() override { stopVoiceSynthesisProvider(); }
    bool synthesizeSpeech(const std::string& text) override {
        std::lock_guard<std::mutex> lock(_mutex);
        _received.push_back(text);
        _pending.push_back(text);
        _wake.notify_all();
        return true;
    }
    void cancelSynthesis() override { std::lock_guard<std::mutex> lock(_mutex); _pending.clear(); }
    bool startVoiceSynthesisProvider() override {
        _running = true;
        _worker = std::thread([this] { loop(); });
        return true;
    }
    void stopVoiceSynthesisProvider() override {
        { std::lock_guard<std::mutex> lock(_mutex); if (!_running) return; _running = false; }
        _wake.notify_all();
        if (_worker.joinable()) _worker.join();
    }
    bool isVoiceSynthesisProviderRunning() const override { return _running; }
    void setAudioConfiguration(const audio::AudioConfig& config) override { _config = config; }
    audio::AudioConfig getAudioConfiguration() const override { return _config; }
    void setVoiceSynthesisResultListener(audio::VoiceSynthesisResultListener* listener) override { _listener = listener; }
    audio::VoiceSynthesisResultListener* getVoiceSynthesisResultListener() const override { return _listener; }

    std::vector<std::string> said() { std::lock_guard<std::mutex> lock(_mutex); return _received; }

private:
    void loop() {
        std::unique_lock<std::mutex> lock(_mutex);
        while (true) {
            _wake.wait(lock, [this] { return !_running || !_pending.empty(); });
            if (!_running) return;
            _pending.clear();
            lock.unlock();
            std::vector<char> pcm(3200, 1);
            _listener->onSynthesisStarted();
            _listener->onAudioDataReceived(pcm.data(), pcm.size());
            _listener->onSynthesisCompleted();
            lock.lock();
        }
    }

    std::vector<std::string> _received;
    std::vector<std::string> _pending;
    audio::AudioConfig _config{};
    audio::VoiceSynthesisResultListener* _listener = nullptr;
    std::mutex _mutex;
    std::condition_variable _wake;
    std::atomic<bool> _running{false};
    std::thread _worker;
};

class Named : public pipeline::FrameProcessor {
public:
    explicit Named(std::string name) : _name(std::move(name)) {}
    std::string getName() const override { return _name; }
    void processFrame(std::shared_ptr<transport::Frame> frame, pipeline::FlowDirection direction) override {
        if (direction == pipeline::FlowDirection::DOWNSTREAM) pushDownstream(frame); else pushUpstream(frame);
    }

private:
    std::string _name;
};

// A registry with "fake" VAD, STT and TTS; every engine created from it shares `tts`.
inline engine::ProviderRegistry makeRegistry(std::shared_ptr<FakeTts> tts) {
    engine::ProviderRegistry registry;
    registry.add<audio::VADProvider>("fake", [](const engine::ProviderContext&) { return std::make_shared<FakeVad>(); });
    registry.add<audio::GenericTranscriptionProvider>("fake", [](const engine::ProviderContext&) {
        return std::make_shared<FakeStt>(); });
    registry.add<audio::GenericVoiceSynthesisProvider>("fake", [tts](const engine::ProviderContext&) { return tts; });
    return registry;
}

/** Whether "Tuesday.", heard with that confidence over a reply, interrupts it: the frames of a turn, a
 *  reply and the user over it, given to a running session's agent state. */
inline bool wordInterruptsReply(VAEngine& engine, float confidence) {
    using Turn = transport::TurnStateFrame;
    std::shared_ptr<pipeline::AgentStateProcessor> agentState;
    for (const auto& processor : engine.pipeline()->getProcessors())
        if (!agentState) agentState = std::dynamic_pointer_cast<pipeline::AgentStateProcessor>(processor);
    const auto turn = [&](Turn::TurnActor actor, Turn::TurnState state, Turn::TurnType type = Turn::TurnType::NORMAL) {
        auto frame = std::make_shared<Turn>();
        frame->actor = actor;
        frame->state = state;
        frame->type = type;
        agentState->processFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
    };
    turn(Turn::TurnActor::USER, Turn::TurnState::START);
    turn(Turn::TurnActor::USER, Turn::TurnState::END);
    turn(Turn::TurnActor::SYSTEM, Turn::TurnState::START);
    if (agentState->getState() != transport::AgentState::SPEAKING) throw std::logic_error("no reply to interrupt");
    turn(Turn::TurnActor::USER, Turn::TurnState::START, Turn::TurnType::INTERRUPT);
    turn(Turn::TurnActor::USER, Turn::TurnState::END);
    auto said = std::make_shared<transport::TranscriptionFrame>();
    said->isFinal = true;
    said->transcriptionResult.text = "Tuesday.";
    said->transcriptionResult.confidence = confidence;
    agentState->processFrame(said, pipeline::FlowDirection::DOWNSTREAM);
    const bool interrupted = agentState->getState() != transport::AgentState::SPEAKING;
    turn(Turn::TurnActor::SYSTEM, Turn::TurnState::END);
    return interrupted;
}

} // namespace fakes
