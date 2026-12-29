#pragma once

#include "AudioDSPProcessor.h"
#include "AudioRingBuffer.h"
#include "EchoCancellationProcessor.h"
#include "LipSyncProcessor.h"
#include "Pipeline.h"
#include "SpeakerIdentificationProcessor.h"
#include "TTSFrameProcessor.h"
#include "TranscriptionProcessor.h"
#include "TransportInputProcessor.h"
#include "TransportOutputProcessor.h"
#include "TriggerProcessor.h"
#include "TurnAssemblerProcessor.h"
#include "TurnDetectionProcessor.h"
#include "VADFrameProcessor.h"
#include "WakeWordProcessor.h"
#include "engine/EventTapProcessor.h"
#include "engine/RemoteControl.h"
#include "engine/Runtime.h"
#include "engine/Session.h"
#include "flow/DialogProcessor.h"
#include "llm/LLMProcessor.h"
#include "llm/ToolDispatchProcessor.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace va {
namespace engine {

/** Entry point for frames that come from the app rather than the microphone: say(), injectUserText(). */
class FrameInjector : public pipeline::FrameProcessor {
public:
    explicit FrameInjector(std::string name) : _name(std::move(name)) {}
    std::string getName() const override { return _name; }
    void processFrame(std::shared_ptr<transport::Frame> frame, pipeline::FlowDirection direction) override {
        if (direction == pipeline::FlowDirection::DOWNSTREAM) pushDownstream(frame);
        else pushUpstream(frame);
    }
    /** Thread-safe: queued, then pushed downstream on this processor's thread. */
    void inject(std::shared_ptr<transport::Frame> frame) { enqueueFrame(std::move(frame), pipeline::FlowDirection::DOWNSTREAM); }

private:
    std::string _name;
};

/** A session's stages and what they share. Made by Builder (SessionBuilder.cpp), used by Session. */
struct Session::State {
    class Builder;

    // First member, so it is destroyed last: the providers go back once no processor uses them.
    struct Lease {
        std::shared_ptr<Runtime> runtime;
        std::shared_ptr<Runtime::ProviderSet> providers;
        ~Lease() { if (runtime && providers) runtime->release(std::move(providers)); }
    } lease;
    Options options;
    std::string logTag;   // "[VAEngine]" or "[Session <id>]"
    std::shared_ptr<EventDispatcher> events = std::make_shared<EventDispatcher>();
    std::shared_ptr<AudioRingBuffer> ringBuffer;   // what the stages hear

    std::shared_ptr<pipeline::TransportInputProcessor> transportInput;
    std::shared_ptr<pipeline::EchoCancellationProcessor> echoCancellation;   // only with providers.echo_cancellation
    std::shared_ptr<pipeline::AudioDSPProcessor> audioProcessing;   // only with providers.audio_dsp
    std::shared_ptr<pipeline::TriggerProcessor> trigger;
    std::shared_ptr<pipeline::WakeWordProcessor> wakeWord;   // WAKE_WORD and HYBRID modes
    std::shared_ptr<pipeline::VADFrameProcessor> voiceActivity;
    std::shared_ptr<pipeline::TurnDetectionProcessor> turnDetection;
    std::shared_ptr<pipeline::TranscriptionFrameProcessor> transcription;
    std::shared_ptr<pipeline::SpeakerIdentificationProcessor> speakerIdentification;   // only with providers.speaker_embedding
    std::shared_ptr<pipeline::AgentStateProcessor> agentState;
    std::shared_ptr<pipeline::FrameProcessor> bargeInHandler;   // only with back-channel handling off
    std::shared_ptr<pipeline::TurnAssemblerProcessor> turnAssembler;
    std::shared_ptr<FrameInjector> userInput;
    std::shared_ptr<flow::DialogProcessor> dialog;   // only with Options::agent
    std::shared_ptr<llm::LLMTransport> languageModelTransport;
    bool languageModelFromProvider = false;   // providers.llm: it reads the system prompt from its config
    std::shared_ptr<llm::LLMProcessor> languageModel;
    std::shared_ptr<llm::ToolDispatchProcessor> tools = std::make_shared<llm::ToolDispatchProcessor>();
    std::shared_ptr<FrameInjector> speech;
    std::shared_ptr<EventTapProcessor> eventTap;
    std::shared_ptr<pipeline::TTSFrameProcessor> synthesis;
    std::shared_ptr<pipeline::LipSyncProcessor> lipSync;   // only with providers.lip_sync
    std::shared_ptr<pipeline::TransportOutputProcessor> transportOutput;

    std::map<Slot, std::vector<std::shared_ptr<pipeline::FrameProcessor>>> slots;   // the app's own processors
    std::shared_ptr<pipeline::Pipeline> pipeline;   // only while started

    // The agent's conversation after its last reply (FlowRuntime::snapshot). Guarded by snapshotMutex.
    mutable std::mutex snapshotMutex;
    vasdk::flow::ConversationSnapshot snapshot;

    // Network fallback: the local providers while the network is down. Guarded by fallbackMutex.
    std::shared_ptr<std::atomic<bool>> languageModelOffline = std::make_shared<std::atomic<bool>>(false);
    mutable std::mutex fallbackMutex;
    bool offline = false;
    bool fallbacksLoaded = false;

    /** The network, or a provider that needs it, is gone: the fallbacks take over, loaded first if needed. */
    void networkLost(const std::string& reason, bool dropLanguageModel);
    /** The config's own providers again. */
    void networkBack();
    /** Builds and starts the pipeline, its metrics bound to the app's reporter; false when it can't. */
    bool startPipeline();
    /** The processors in pipeline order, the app's own in their slots. */
    std::vector<std::shared_ptr<pipeline::FrameProcessor>> chain() const;

    std::unique_ptr<RemoteControl> remote;   // remote_control: watched and driven over HTTP
    // Last, so it's joined before anything it uses is destroyed.
    struct Loader {
        std::thread thread;
        ~Loader() { if (thread.joinable()) thread.join(); }
    } fallbackLoader;

private:
    /** To the fallback providers, or back. Under fallbackMutex, once the fallbacks are loaded. */
    void switchProviders(bool toFallbacks, const std::string& reason);
    /** Loads the fallbacks on a thread of their own, then switches to them if still offline. */
    void loadFallbacksThenSwitch(const std::string& reason);
    /** Tells the listeners and the log which provider took over. */
    void postProviderSwitched(const std::string& kind, const std::string& from, const std::string& to,
                              const std::string& reason) const;
};

} // namespace engine
} // namespace va
