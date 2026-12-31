#include "SessionSettings.h"
#include "SessionState.h"

#include "context/ContextProvider.h"
#include "flow/ExamplePattern.h"
#include "llm/AnthropicTransport.h"
#include "llm/Completion.h"
#include "llm/LLMFirePolicy.h"
#include "llm/LlmBargeInClassifier.h"
#include "llm/OpenAITransport.h"
#include "llm/PromptTemplate.h"
#include "nlu/EmbeddingNluProvider.h"
#include "nlu/LlmEntityExtractor.h"
#include "nlu/LlmNluProvider.h"
#include "nlu/TaggerEntityExtractor.h"
#include "vasdk/engine/events.pb.h"

#include <google/protobuf/util/json_util.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>

namespace va {
namespace engine {

namespace {

using pipeline::FlowDirection;
using pipeline::FrameProcessor;
using CompletionPointer = std::shared_ptr<const llm::Completion>;

/**
 * On a hard barge-in, drops the audio the STT buffered while the assistant was talking, so the
 * echo doesn't poison the next final. Not with back-channel handling on: the overlap is decided
 * on the STT result, so the buffer must keep the whole segment.
 */
class BargeInHandler : public FrameProcessor {
public:
    explicit BargeInHandler(std::shared_ptr<pipeline::TranscriptionFrameProcessor> transcription)
        : _transcription(std::move(transcription)) {}
    std::string getName() const override { return "BargeInHandler"; }
    bool shouldProcess(std::shared_ptr<transport::Frame> frame) const override {
        return frame->getType() == transport::FrameType::AGENT_STATE;
    }
    void processFrame(std::shared_ptr<transport::Frame> frame, FlowDirection direction) override {
        if (direction == FlowDirection::DOWNSTREAM) {
            auto agentFrame = std::dynamic_pointer_cast<transport::AgentStateFrame>(frame);
            if (agentFrame && agentFrame->transition == transport::AgentStateTransition::BARGE_IN_INTERRUPT) {
                if (auto provider = _transcription->provider()) provider->clearAudioBuffer();
                spdlog::info("[BargeInHandler] Cleared transcription buffer");
            }
        }
        pushDownstream(frame);
    }

private:
    std::shared_ptr<pipeline::TranscriptionFrameProcessor> _transcription;   // its provider changes when the network drops
};

/**
 * The agent's LLM, off while the network is down, and for a while after a request fails, so each
 * turn doesn't wait out the timeout of an LLM that can't be reached.
 */
class GatedCompletion : public llm::Completion {
public:
    GatedCompletion(CompletionPointer inner, std::shared_ptr<std::atomic<bool>> offline, long long retryAfterMs)
        : _inner(std::move(inner)), _offline(std::move(offline)), _retryAfterMs(retryAfterMs), _failedAt(-retryAfterMs) {}
    std::optional<std::string> complete(const std::vector<llm::ConversationMessage>& messages) const override {
        return completeWithin(messages, 0);
    }
    /** A question given up at its time limit doesn't rest the LLM: it's slow, not unreachable. */
    std::optional<std::string> completeWithin(const std::vector<llm::ConversationMessage>& messages, int timeLimitMs) const override {
        using namespace std::chrono;
        const auto clock = [] { return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count(); };
        const auto now = clock();
        if (*_offline || now - _failedAt.load() < _retryAfterMs) return std::nullopt;
        auto reply = timeLimitMs > 0 ? _inner->completeWithin(messages, timeLimitMs) : _inner->complete(messages);
        if (!reply && (timeLimitMs <= 0 || clock() - now < timeLimitMs)) _failedAt = now;
        return reply;
    }

private:
    CompletionPointer _inner;
    std::shared_ptr<std::atomic<bool>> _offline;
    long long _retryAfterMs;
    mutable std::atomic<long long> _failedAt;
};

/** A callback that reads `target` without keeping it alive: `whenGone` once it's destroyed. */
template <typename Target, typename Result, typename Read>
std::function<Result()> readWhileAlive(const std::shared_ptr<Target>& target, Result whenGone, Read read) {
    return [target = std::weak_ptr<Target>(target), whenGone = std::move(whenGone), read]() -> Result {
        auto current = target.lock();
        return current ? read(*current) : whenGone;
    };
}

/** Whether the agent is in `state`; false once it's destroyed. */
std::function<bool()> agentIsIn(transport::AgentState state, const std::shared_ptr<pipeline::AgentStateProcessor>& agentState) {
    return readWhileAlive(agentState, false, [state](pipeline::AgentStateProcessor& agent) { return agent.getState() == state; });
}

/** Adds `next` to a transport's callback: what the app set there still runs, first. */
void runAfterwards(std::function<void()>& callback, std::function<void()> next) {
    callback = [previous = std::move(callback), next = std::move(next)] {
        if (previous) previous();
        next();
    };
}

CompletionPointer createCompletion(const llm::LLMConfig& settings, bool anthropic) {
    if (anthropic) return std::make_shared<llm::AnthropicCompletion>(settings);
    return std::make_shared<llm::OpenAICompletion>(settings);
}

// ---- The agent's replies, as events

void postTurn(EventDispatcher& events, const flow::Reply& reply, const flow::FlowRuntime& conversation) {
    vasdk::engine::Event event;
    auto* turn = event.mutable_agent_turn();
    turn->set_intent(reply.intent);
    turn->set_matched(reply.matched);
    turn->set_event(reply.event);
    turn->set_flow(conversation.flowName());
    turn->set_page(conversation.pageName());
    turn->set_mid_chat(reply.midChat);
    events.post(std::move(event));
}

void postTriggers(EventDispatcher& events, const flow::Reply& reply) {
    for (const auto& trigger : reply.triggers) {
        vasdk::engine::Event event;
        auto* fired = event.mutable_trigger_fired();
        fired->set_name(trigger.name);
        fired->set_decision(trigger.decision);
        fired->set_reason(trigger.reason);
        events.post(std::move(event));
    }
}

void postToolCall(EventDispatcher& events, const std::string& name, const std::string& argumentsJson, const std::string& resultJson) {
    vasdk::engine::Event event;
    auto* call = event.mutable_tool_call();
    call->set_name(name);
    call->set_arguments_json(argumentsJson);
    call->set_result_json(resultJson);
    events.post(std::move(event));
}

void postPageChanges(EventDispatcher& events, const flow::Reply& reply) {
    for (const auto& change : reply.pageChanges) {
        vasdk::engine::Event event;
        auto* changed = event.mutable_page_changed();
        changed->set_from_flow(change.fromFlow);
        changed->set_from_page(change.fromPage);
        changed->set_to_flow(change.toFlow);
        changed->set_to_page(change.toPage);
        changed->set_reason(change.reason);
        events.post(std::move(event));
    }
}

/** Everything one reply of the agent did, in the order it's told: turn, triggers, tools, pages, the end. */
void postReply(EventDispatcher& events, const flow::Reply& reply, const flow::FlowRuntime& conversation) {
    postTurn(events, reply, conversation);
    postTriggers(events, reply);
    for (const auto& call : reply.toolCalls)
        postToolCall(events, call.name, flow::redact(call.argumentsJson, reply.sensitiveValues),
                     flow::redact(call.resultJson, reply.sensitiveValues));
    postPageChanges(events, reply);
    if (!reply.endsSession) return;
    vasdk::engine::Event event;
    event.mutable_session_ended()->set_flow(conversation.flowName());
    event.mutable_session_ended()->set_page(conversation.pageName());
    events.post(std::move(event));
}

} // namespace

/**
 * Makes a session's State from the runtime's config and providers and the app's options: one
 * method a stage or connection, called once by build(), in its order.
 */
class Session::State::Builder {
public:
    Builder(std::shared_ptr<Runtime> runtime, Options options, std::string* error)
        : _runtime(std::move(runtime)), _options(std::move(options)), _error(error), _state(std::make_unique<State>()) {}

    /** nullptr, with the error set, without a transport or a provider set to spare, or when the LLM fails to load. */
    std::unique_ptr<State> build();

private:
    const vasdk::engine::EngineConfig& config() const { return _runtime->config(); }
    const Runtime::ProviderSet& providers() const { return *_state->lease.providers; }
    const std::string& logTag() const { return _state->logTag; }

    bool acquireProviders();
    void configureTransport();

    // Hearing the user
    void createInput();
    void createEchoCancellation();
    void createAudioProcessing();
    void createVoiceActivity();
    void createTurnDetection();
    void createTranscription();
    void createSpeakerIdentification();
    void createWakeWord();

    // Taking turns
    void resolveBackchannel();
    void createAgentState();
    void createBargeInHandler();
    void createBargeInClassifier();
    void createTurnAssembler();

    // Speaking
    void createSynthesis();
    void connectSynthesisToAgentState();
    void createOutput();
    void observeProviderErrors();
    void observeToolCalls();
    void observeWhatIsSaid();

    // The LLM
    bool createLanguageModelTransport();
    bool createProvidedLanguageModel();
    void createEndpointLanguageModel();
    void createLanguageModel();
    void connectLanguageModelTransport();
    void setConversationProfiles();
    void setFailureReplies();
    void createCompletions();
    void createProfileCompletions();
    CompletionPointer completionFor(const std::string& profileName, const char* setting) const;

    // The agent
    void createDialog();
    void createUnderstanding();
    std::shared_ptr<const nlu::EmbeddingNluProvider> createEmbeddings(const std::shared_ptr<const nlu::SentenceEncoder>& encoder) const;
    void precomputeKnowledge(const nlu::EmbeddingNluProvider& embeddings, const std::string& cacheFile) const;
    std::shared_ptr<const nlu::EntityExtractor> createEntityExtractor(const CompletionPointer& completion) const;
    std::shared_ptr<const nlu::EntityExtractor> trainEntityTagger(const std::shared_ptr<const nlu::SentenceEncoder>& encoder) const;
    void connectAppContext();
    void observeReplies();
    void observeConnection();

    std::shared_ptr<Runtime> _runtime;
    Options _options;
    std::string* _error;
    std::unique_ptr<State> _state;
    CompletionPointer _completion;   // what the side tasks ask (understanding, barge-in decisions); null without an LLM
    std::map<std::string, CompletionPointer> _profileCompletions;   // by llm_profiles name
};

std::unique_ptr<Session::State> Session::createState(std::shared_ptr<Runtime> runtime, Options options, std::string* error) {
    return State::Builder(std::move(runtime), std::move(options), error).build();
}

std::unique_ptr<Session::State> Session::State::Builder::build() {
    if (!acquireProviders()) return nullptr;
    configureTransport();
    resolveBackchannel();

    createInput();
    createEchoCancellation();
    createAudioProcessing();
    createVoiceActivity();
    createTurnDetection();
    createTranscription();
    createSpeakerIdentification();
    createAgentState();
    createWakeWord();
    createBargeInHandler();
    createSynthesis();
    connectSynthesisToAgentState();
    createOutput();
    observeProviderErrors();
    observeToolCalls();

    if (!createLanguageModelTransport()) return nullptr;
    createLanguageModel();
    createCompletions();
    createBargeInClassifier();
    createDialog();
    observeWhatIsSaid();
    createTurnAssembler();

    _state->options = std::move(_options);
    return std::move(_state);
}

/** One of the runtime's provider sets, given back when the state is destroyed. */
bool Session::State::Builder::acquireProviders() {
    if (!_options.transport) {
        if (_error) *_error = "Options::transport is required";
        return false;
    }
    _state->lease.providers = _runtime->acquire(_error);
    if (!_state->lease.providers) return false;
    _state->lease.runtime = _runtime;
    _state->logTag = _options.id.empty() ? "[VAEngine]" : "[Session " + _options.id + "]";
    _state->events->setSessionId(_options.id);
    _state->ringBuffer = providers().processedRingBuffer;   // the transport fills providers().ringBuffer
    return true;
}

void Session::State::Builder::configureTransport() {
    auto& transport = *_options.transport;
    transport.setInputAudioConfig(_runtime->options().inputAudio);
    transport.setOutputAudioConfig(_runtime->options().outputAudio);
    transport.setFrameSize(_runtime->options().frameSize);
    transport.setRingBuffer(providers().ringBuffer);
    if (_options.metricsReporter) transport.setMetricsConfig(_options.metricsConfig.transport);
}

// ---- Hearing the user

void Session::State::Builder::createInput() {
    _state->transportInput = std::make_shared<pipeline::TransportInputProcessor>();
    _state->transportInput->addTransport(_options.transport);
    _state->trigger = std::make_shared<pipeline::TriggerProcessor>();
    _state->userInput = std::make_shared<FrameInjector>("UserTextInput");
}

/** Takes the assistant's voice out of the microphone's audio: from the raw buffer to the echo-cancelled one. */
void Session::State::Builder::createEchoCancellation() {
    if (!providers().echoCancellation) return;
    const auto& settings = config().echo_cancellation();
    if (!_options.transport->enablePlaybackReference(playbackReferenceOptions(settings)))
        spdlog::warn("{} {} doesn't say what the speaker plays: no echo cancellation", logTag(), _options.transport->getName());
    _state->echoCancellation = std::make_shared<pipeline::EchoCancellationProcessor>(
        providers().echoCancellation, _runtime->options().inputAudio, echoCancellationOptions(settings));
    _state->echoCancellation->setRawAudioRingBuffer(providers().ringBuffer);
    _state->echoCancellation->setCleanAudioRingBuffer(providers().echoCancelledRingBuffer);
}

/** Noise suppression and the like: from the echo-cancelled buffer to the one the stages hear. */
void Session::State::Builder::createAudioProcessing() {
    if (!providers().audioDsp) return;
    _state->audioProcessing = std::make_shared<pipeline::AudioDSPProcessor>(providers().audioDsp);
    _state->audioProcessing->setRawAudioRingBuffer(providers().echoCancelledRingBuffer);
    _state->audioProcessing->setCleanAudioRingBuffer(providers().processedRingBuffer);
}

void Session::State::Builder::createVoiceActivity() {
    const auto& turnTaking = config().turn_taking();
    _state->voiceActivity = std::make_shared<pipeline::VADFrameProcessor>(providers().vad, voiceActivityLookbackFactor(turnTaking));
    _state->voiceActivity->setMinFrameSize(_runtime->options().frameSize);
    _state->voiceActivity->setConfig(voiceActivityConfig(turnTaking));
    _state->voiceActivity->setRingBuffer(_state->ringBuffer);
}

void Session::State::Builder::createTurnDetection() {
    const auto& turnTaking = config().turn_taking();
    _state->turnDetection = std::make_shared<pipeline::TurnDetectionProcessor>(providers().turn);
    if (turnTaking.has_min_pause_ms())
        _state->turnDetection->setMinPauseMs(static_cast<uint32_t>(std::max(0, turnTaking.min_pause_ms())));
}

void Session::State::Builder::createTranscription() {
    _state->transcription = std::make_shared<pipeline::TranscriptionFrameProcessor>(providers().stt);
    _state->transcription->configSilenceBehavior(false, false, 1000);
    _state->transcription->setStreamingMode(config().turn_taking().streaming_transcription());
    _state->transcription->setAudioDumpDirectory(config().diagnostics().stt_audio_dir());
    _state->transcription->setRingBuffer(_state->ringBuffer);
    _state->transcription->setNextProvider([lease = &_state->lease] { return lease->runtime->nextTranscription(*lease->providers); });
}

void Session::State::Builder::createSpeakerIdentification() {
    if (!providers().speakerEmbedding) return;
    const auto& settings = config().speaker_identification();
    _state->speakerIdentification = std::make_shared<pipeline::SpeakerIdentificationProcessor>(providers().speakerEmbedding);
    _state->speakerIdentification->setRingBuffer(_state->ringBuffer);
    if (settings.has_threshold()) _state->speakerIdentification->setThreshold(settings.threshold());
    if (settings.has_min_speech_seconds()) _state->speakerIdentification->setMinSpeechSeconds(settings.min_speech_seconds());
}

/** Listens for the wake word while the agent is idle. */
void Session::State::Builder::createWakeWord() {
    if (!providers().wakeWord) return;
    _state->wakeWord = std::make_shared<pipeline::WakeWordProcessor>(providers().wakeWord);
    _state->wakeWord->setRingBuffer(_state->ringBuffer);
    _state->wakeWord->setAgentIdle(agentIsIn(transport::AgentState::IDLE, _state->agentState));
}

// ---- Taking turns

/** The app's back-channel settings, under the config's, under the agent's own choice of who decides. */
void Session::State::Builder::resolveBackchannel() {
    applyBackchannel(config().turn_taking().backchannel(), _options.backchannel);
    if (_options.agent && _options.agent->definition().has_barge_in_decision())
        _options.backchannel.decisionMode =
            static_cast<transport::BargeInDecisionMode>(_options.agent->definition().barge_in_decision());
}

void Session::State::Builder::createAgentState() {
    const auto& activation = config().activation();
    const auto& turnTaking = config().turn_taking();
    _state->agentState = std::make_shared<pipeline::AgentStateProcessor>();
    _state->agentState->setAlwaysOn(activation.mode() == vasdk::engine::Activation::ALWAYS_ON);
    _state->agentState->setFollowUpListenMs(activation.follow_up().has_listen_ms() ? activation.follow_up().listen_ms() : 8000);
    // Back-channels and interruptions in the agent's languages, unless the config lists its own.
    if (_options.agent) _state->agentState->setLanguages(_options.agent->languages());
    _state->agentState->setBackchannelConfig(_options.backchannel);
    _state->agentState->setMinInterruptConfidenceProvider(readWhileAlive(
        _state->transcription, audio::GenericTranscriptionProvider::defaultMinInterruptConfidence,
        [](pipeline::TranscriptionFrameProcessor& transcription) {
            const auto provider = transcription.provider();
            return provider ? provider->minInterruptConfidence() : audio::GenericTranscriptionProvider::defaultMinInterruptConfidence;
        }));
    if (turnTaking.has_interrupt_timeout_ms())
        _state->agentState->setInterruptTimeoutMs(static_cast<uint32_t>(std::max(0, turnTaking.interrupt_timeout_ms())));
    _state->voiceActivity->setAgentSpeaking(agentIsIn(transport::AgentState::SPEAKING, _state->agentState));
}

/** For batch transcription only: streaming never clears the STT buffer on a barge-in. */
void Session::State::Builder::createBargeInHandler() {
    if (!_options.backchannel.enabled && !config().turn_taking().streaming_transcription())
        _state->bargeInHandler = std::make_shared<BargeInHandler>(_state->transcription);
}

/**
 * Barge-in decisions: a model told what the agent says and what the user said over it, asked when
 * barge_in_decision (the config's, the agent's, a page's or a part's) says so. Built whenever
 * there's an LLM, so a mode chosen later (set_backchannel, a page) finds it.
 */
void Session::State::Builder::createBargeInClassifier() {
    const auto& backchannel = config().turn_taking().backchannel();
    const auto& profileName = backchannel.barge_in_llm_profile().empty() ? config().understanding().llm_profile()
                                                                         : backchannel.barge_in_llm_profile();
    if (const auto completion = completionFor(profileName, "barge-in LLM profile"))
        _state->agentState->setBargeInClassifier(std::make_shared<llm::LlmBargeInClassifier>(
            completion, static_cast<int>(_options.backchannel.modelTimeoutMs)));
    else if (_options.backchannel.decisionMode != transport::BargeInDecisionMode::WordRulesOnly)
        spdlog::warn("{} barge_in_decision asks a model, but no LLM is configured: the word rules decide", logTag());
}

/** Joins what the user said into the turns that the agent and the LLM answer. */
void Session::State::Builder::createTurnAssembler() {
    if (!_state->languageModel && !_state->dialog) return;
    _state->turnAssembler = std::make_shared<pipeline::TurnAssemblerProcessor>();
    _state->turnAssembler->setFirePolicy(std::make_shared<llm::FinalOnlyFirePolicy>());
    // A caller who left takes their unsent words with them.
    runAfterwards(_options.transport->onDisconnected,
                  [turnAssembler = std::weak_ptr<pipeline::TurnAssemblerProcessor>(_state->turnAssembler)] {
                      if (auto processor = turnAssembler.lock()) processor->reset();
                  });
}

// ---- Speaking

void Session::State::Builder::createSynthesis() {
    _state->synthesis = std::make_shared<pipeline::TTSFrameProcessor>(providers().tts);
    _state->synthesis->setNextProvider([lease = &_state->lease] { return lease->runtime->nextSynthesis(*lease->providers); });
    if (_options.agent) _state->synthesis->setLanguage(_options.agent->languages().all().front());   // dates and numbers said in it
    _state->synthesis->setPlaybackFlush([transport = _options.transport] { transport->flushOutputAudio(); });
    _state->synthesis->setPlaybackHold(
        [transport = _options.transport](transport::PendingPlaybackMode mode, bool held, float duckGainDecibels) {
            transport->holdOutputAudio(mode, held, duckGainDecibels);
        });
    _state->synthesis->setPendingPlayback(_options.backchannel.pendingPlaybackMode, _options.backchannel.duckGainDecibels,
                                          _options.backchannel.duckDurationMs);
    if (providers().lipSync)
        _state->lipSync = std::make_shared<pipeline::LipSyncProcessor>(providers().lipSync, _runtime->options().outputAudio);
}

/** What AgentStateProcessor needs to judge speech over a reply: its words, and how much is still to play. */
void Session::State::Builder::connectSynthesisToAgentState() {
    using Synthesis = pipeline::TTSFrameProcessor;
    const auto& synthesis = _state->synthesis;
    auto& agentState = *_state->agentState;
    agentState.setPlaybackRemainingMsProvider(
        readWhileAlive(synthesis, -1, [](Synthesis& current) { return current.getRemainingReplyPlaybackMs(); }));
    agentState.setProtectedPlaybackMsProvider(
        readWhileAlive(synthesis, 0, [](Synthesis& current) { return current.getProtectedPlaybackMs(); }));
    agentState.setSpokenTextProvider(
        readWhileAlive(synthesis, std::string(), [](Synthesis& current) { return current.currentReplyText(); }));
    agentState.setMaskedReplyTextProvider(
        readWhileAlive(synthesis, std::string(), [](Synthesis& current) { return current.currentReplyText(true); }));
    agentState.setPlayingPartDecisionProvider(
        readWhileAlive(synthesis, std::optional<transport::BargeInDecisionMode>(),
                       [](Synthesis& current) { return current.getPlayingPartDecision(); }));
}

void Session::State::Builder::createOutput() {
    _state->speech = std::make_shared<FrameInjector>("SpeechInput");
    _state->eventTap = std::make_shared<EventTapProcessor>(_state->events);
    _state->transportOutput = std::make_shared<pipeline::TransportOutputProcessor>();
    _state->transportOutput->addTransport(_options.transport, _options.sendAllFramesToTransport
        ? std::nullopt : std::optional<transport::FrameType>(transport::FrameType::SYNTHESIS));
}

/** A cloud provider that fails (a lost connection): its fallback takes over between turns. */
void Session::State::Builder::observeProviderErrors() {
    _state->transcription->setOnProviderError(
        [state = _state.get()](const std::string& error) { state->networkLost("stt: " + error, false); });
    _state->synthesis->setOnProviderError(
        [state = _state.get()](const std::string& error) { state->networkLost("tts: " + error, false); });
}

/** The LLM's tool calls, as events: they don't reach the event tap, as their results go back upstream. */
void Session::State::Builder::observeToolCalls() {
    _state->tools->setResultObserver([events = std::weak_ptr<EventDispatcher>(_state->events)](
                                         const std::string& name, const std::string& argumentsJson, const std::string& resultJson) {
        if (auto dispatcher = events.lock()) postToolCall(*dispatcher, name, argumentsJson, resultJson);
    });
}

/**
 * Both the LLM and the agent's own LLM calls know everything the assistant said: the LLM's history
 * gets the agent's replies as they pass it (LLMProcessor), and here the rest.
 */
void Session::State::Builder::observeWhatIsSaid() {
    _state->eventTap->setSaidObserver([dialog = std::weak_ptr<flow::DialogProcessor>(_state->dialog),
                                       languageModel = std::weak_ptr<llm::LLMProcessor>(_state->languageModel),
                                       dialogName = _state->dialog ? _state->dialog->getName() : std::string(),
                                       languageModelName = _state->languageModel ? _state->languageModel->getName() : std::string()](
                                          const std::string& text, const std::string& source) {
        if (!dialogName.empty() && source == dialogName) return;   // its own: in its transcript, and passed the LLM on the way
        if (auto agent = dialog.lock()) agent->noteSaid(text);   // the LLM's answer, or the app's say()
        if (languageModelName.empty() || source != languageModelName)
            if (auto model = languageModel.lock()) model->noteSaid(text);   // the app's say(): after the LLM in the pipeline
    });
}

// ---- The LLM

/** The app's transport, else the config's providers.llm, else its llm endpoint; none of them: no LLM. */
bool Session::State::Builder::createLanguageModelTransport() {
    _state->languageModelTransport = _options.llmTransport;
    if (_state->languageModelTransport) return true;
    if (config().providers().has_llm()) return createProvidedLanguageModel();
    if (namesLanguageModel(config())) createEndpointLanguageModel();
    return true;
}

bool Session::State::Builder::createProvidedLanguageModel() {
    std::string reason;
    auto provided = _runtime->createLlm(&reason);
    if (!provided.transport) {
        if (_error) *_error = reason;
        return false;
    }
    _state->languageModelTransport = std::move(provided.transport);
    _state->languageModelFromProvider = true;
    _completion = std::move(provided.completion);
    auto settings = _state->languageModelTransport->getConfig();
    settings.systemPrompt = _options.systemPrompt;   // the tools' descriptions join it at start()
    _state->languageModelTransport->setConfig(settings);
    spdlog::info("{} LLM: provider {}", logTag(), config().providers().llm().id());
    return true;
}

void Session::State::Builder::createEndpointLanguageModel() {
    const auto settings = conversationConfig(config().llm(), _options.systemPrompt);
    if (isAnthropic(config().llm())) _state->languageModelTransport = std::make_shared<llm::AnthropicTransport>(settings);
    else _state->languageModelTransport = std::make_shared<llm::OpenAITransport>(settings);
    auto& transport = *_state->languageModelTransport;
    auto systemTemplate = llm::PromptTemplate::create(transport.getPromptChatFormat());
    systemTemplate->addSystem(settings.systemPrompt + "\n\n{tool_descriptions}");
    transport.setPromptTemplate(std::move(systemTemplate));
    transport.registerTemplateVar("tool_descriptions",
        [tools = _state->tools](llm::ChatFormat format) { return tools->renderToolDescriptions(format); });
    spdlog::info("{} LLM: {} ({})", logTag(), settings.endpoint, settings.model);
}

/** The conversation with the LLM: its history, tools and replies. */
void Session::State::Builder::createLanguageModel() {
    if (!_state->languageModelTransport) {
        if (!_options.agent) spdlog::info("{} No LLM or agent configured: the assistant only speaks say() text", logTag());
        return;
    }
    connectLanguageModelTransport();
    const auto& settings = config().llm();
    _state->languageModel = std::make_shared<llm::LLMProcessor>(_state->languageModelTransport);
    auto& languageModel = *_state->languageModel;
    languageModel.setHistoryEnabled(true);
    languageModel.setMaxHistoryLength(settings.history() > 0 ? settings.history() : 10);
    if (settings.speculative_firing())
        languageModel.setSpeculativeFiring(true, settings.speculative_min_words() > 0 ? settings.speculative_min_words() : 3);
    languageModel.setToolFillerPhrases({settings.tool_filler_phrases().begin(), settings.tool_filler_phrases().end()});
    if (settings.has_max_tool_call_depth()) languageModel.setMaxToolCallDepth(settings.max_tool_call_depth());
    setConversationProfiles();
    setFailureReplies();
    languageModel.setProcessPartialTranscriptions(false);
    languageModel.setConfidenceThreshold(0.07f);
    languageModel.setStreamSpeech(true);   // speak each sentence as the LLM streams it
    languageModel.setToolDispatcher(_state->tools);
}

void Session::State::Builder::connectLanguageModelTransport() {
    auto& transport = *_state->languageModelTransport;
    if (!_options.responseFormatInstruction.empty()) transport.setResponseFormatInstruction(_options.responseFormatInstruction);
    // {context} in the system prompt: the app's context as it is when each request is sent
    // (the car's speed, where it's going), not as it was when the session started.
    if (_options.context)
        transport.registerTemplateVar("context", [context = _options.context](llm::ChatFormat) { return context->getContext().dump(); });
    transport.onError = [logTag = logTag()](int code, const std::string& message) {
        spdlog::error("{} LLM error [{}]: {}", logTag, code, message);
    };
}

/** The llm_profiles the conversation may switch to, turn by turn: those of its API. */
void Session::State::Builder::setConversationProfiles() {
    std::map<std::string, llm::LLMConfig> profiles;
    for (const auto& profile : config().llm_profiles()) {
        if (profile.name().empty()) continue;
        if (isAnthropic(config().llm(), profile) != isAnthropic(config().llm())) {
            spdlog::info("{} LLM profile \"{}\": for the agent only (another API than llm's)", logTag(), profile.name());
            continue;
        }
        profiles[profile.name()] = profileConfig(config().llm(), profile, _state->languageModelTransport->getConfig());
    }
    if (!profiles.empty()) _state->languageModel->setProfiles(std::move(profiles));
}

/** What the user is told when the LLM fails, or when it can't be reached at all. */
void Session::State::Builder::setFailureReplies() {
    const auto& settings = config().llm();
    std::vector<std::string> failureReplies(settings.failure_replies().begin(), settings.failure_replies().end());
    if (failureReplies.empty()) failureReplies = {"Sorry, I couldn't get an answer just now. Could you ask me again?"};
    _state->languageModel->setFailureReplies(std::move(failureReplies));

    // The network down and the LLM elsewhere: the user is told, rather than left waiting for a
    // request that fails. An app's own transport (llama.cpp) and a server on this machine answer.
    if (_options.llmTransport || _state->languageModelFromProvider ||
        isOnThisMachine(_state->languageModelTransport->getConfig().endpoint))
        return;
    std::vector<std::string> offlineReplies(settings.offline_replies().begin(), settings.offline_replies().end());
    if (offlineReplies.empty())
        offlineReplies = {"I can't reach the internet right now, so I can't answer that. Please try again in a moment."};
    _state->languageModel->setOfflineReplies([offline = _state->languageModelOffline] { return offline->load(); },
                                             std::move(offlineReplies));
}

/** The LLM of the side tasks: the app's, else that of providers.llm, else the config's `llm`. */
void Session::State::Builder::createCompletions() {
    if (_options.llmCompletion) _completion = _options.llmCompletion;
    if (!_completion && namesLanguageModel(config()))
        _completion = createCompletion(completionConfig(config().llm()), isAnthropic(config().llm()));
    createProfileCompletions();
}

/** The llm_profiles, for the agent (what llm steps and generative pages name, and understanding's) and barge-in decisions. */
void Session::State::Builder::createProfileCompletions() {
    for (const auto& profile : config().llm_profiles()) {
        if (profile.name().empty()) continue;
        const bool anthropic = isAnthropic(config().llm(), profile);
        const auto settings = profileConfig(config().llm(), profile, completionConfig(config().llm()));
        if (settings.endpoint.empty() && !anthropic) {
            spdlog::warn("{} LLM profile \"{}\" has no endpoint: not used", logTag(), profile.name());
            continue;
        }
        _profileCompletions[profile.name()] = std::make_shared<GatedCompletion>(
            createCompletion(settings, anthropic), _state->languageModelOffline, retryAfterMilliseconds(config().llm()));
        spdlog::info("{} LLM profile \"{}\": {} ({})", logTag(), profile.name(), settings.endpoint, settings.model);
    }
}

/** The LLM profile that `setting` names, else the side tasks' LLM, with a rest of its own after a failure; null without one. */
CompletionPointer Session::State::Builder::completionFor(const std::string& profileName, const char* setting) const {
    if (!profileName.empty()) {
        if (const auto found = _profileCompletions.find(profileName); found != _profileCompletions.end()) return found->second;
        spdlog::warn("{} {} \"{}\" isn't in llm_profiles: llm is asked", logTag(), setting, profileName);
    }
    if (!_completion) return nullptr;
    return std::make_shared<GatedCompletion>(_completion, _state->languageModelOffline, retryAfterMilliseconds(config().llm()));
}

// ---- The agent

/** Answers turns from the agent's pages, before the LLM. */
void Session::State::Builder::createDialog() {
    if (!_options.agent) return;
    _state->dialog = std::make_shared<flow::DialogProcessor>(_options.agent);
    _state->dialog->setPassUnmatchedTurns(_state->languageModel != nullptr);
    _state->dialog->setToolCaller(flow::ToolRunner::caller(std::make_shared<flow::ToolRunner>(_options.agent, config().security())));
    createUnderstanding();
    connectAppContext();
    // An IMMEDIATE trigger cuts off the reply playing, as the cancel button does.
    _state->dialog->setInterrupter([state = _state.get()] {
        if (state->trigger) state->trigger->trigger(transport::TriggerType::BUTTON_PRESS);
    });
    observeReplies();
    observeConnection();
}

/** What a turn means: the agent's examples, then paraphrases by meaning, then an LLM. */
void Session::State::Builder::createUnderstanding() {
    const auto& settings = config().understanding();
    const auto encoder = _runtime->sentenceEncoder();
    const auto completion = completionFor(settings.llm_profile(), "understanding.llm_profile");
    // With an intent model, the rules match exactly: the model understands the rest.
    std::vector<std::shared_ptr<const nlu::NluProvider>> stages{encoder ? _options.agent->exactRules() : _options.agent->rules()};
    _state->dialog->setExactRules(encoder != nullptr);
    const auto embeddings = encoder ? createEmbeddings(encoder) : nullptr;
    if (embeddings) stages.push_back(embeddings);
    _state->dialog->setLlmProfiles(_profileCompletions);
    if (completion) {
        stages.push_back(std::make_shared<nlu::LlmNluProvider>(completion, _options.agent->definition().intents(),
                                                               intentTimeoutMilliseconds(config().llm())));
        _state->dialog->setLlm(completion);
    }
    if (const auto extractor = createEntityExtractor(completion)) {
        _state->dialog->setEntityExtractor(extractor);
        spdlog::info("{} entities found by {}", logTag(), extractor->name());
    }
    if (settings.has_chat_min_share()) _state->dialog->setChatMinShare(settings.chat_min_share());
    if (stages.size() > 1)
        _state->dialog->setNlu(std::make_shared<nlu::CascadeNluProvider>(
                                   std::move(stages), settings.has_min_confidence() ? settings.min_confidence() : 0.55f,
                                   settings.has_keyword_words() ? settings.keyword_words() : 6.0f),
                               embeddings);
}

/** Intents and knowledge questions by meaning. */
std::shared_ptr<const nlu::EmbeddingNluProvider> Session::State::Builder::createEmbeddings(
    const std::shared_ptr<const nlu::SentenceEncoder>& encoder) const {
    auto embeddings = std::make_shared<nlu::EmbeddingNluProvider>(encoder, _options.agent->definition().intents());
    if (const auto& cacheFile = config().providers().sentence_encoder_cache(); !cacheFile.empty())
        precomputeKnowledge(*embeddings, cacheFile);
    return embeddings;
}

/** Encodes the agent's knowledge questions now, but for those the cache file has, and keeps the new ones there. */
void Session::State::Builder::precomputeKnowledge(const nlu::EmbeddingNluProvider& embeddings, const std::string& cacheFile) const {
    std::filesystem::path cachePath(cacheFile);
    if (cachePath.is_relative() && !_runtime->options().modelsDir.empty())
        cachePath = std::filesystem::path(_runtime->options().modelsDir) / cachePath;
    std::vector<std::string> questions;
    for (const auto& entry : _options.agent->definition().knowledge())
        questions.insert(questions.end(), entry.questions().begin(), entry.questions().end());
    const size_t loaded = embeddings.loadCache(cachePath.string());
    const size_t encodedNow = embeddings.precompute(questions);
    std::string error;
    if (encodedNow > 0 && !embeddings.saveCache(cachePath.string(), &error))
        spdlog::warn("{} embedding cache: {}", logTag(), error);
    spdlog::info("{} embeddings: {} read from {}, {} encoded now", logTag(), loaded, cachePath.string(), encodedNow);
}

/** What finds the agent's entities: the runtime's model, or one of the session's own; null: by their words alone. */
std::shared_ptr<const nlu::EntityExtractor> Session::State::Builder::createEntityExtractor(const CompletionPointer& completion) const {
    const auto& entityModel = config().providers().entity_model().id();
    if (entityModel == "tagger") {
        if (const auto encoder = _runtime->sentenceEncoder()) {
            if (auto tagger = trainEntityTagger(encoder)) return tagger;
        } else {
            spdlog::warn("{} entity_model \"tagger\" needs a sentence_encoder: entities by their words alone", logTag());
        }
    } else if (entityModel == "llm") {
        if (completion) return std::make_shared<nlu::LlmEntityExtractor>(completion, intentTimeoutMilliseconds(config().llm()));
        spdlog::warn("{} entity_model \"llm\" needs an LLM: entities by their words alone", logTag());
    }
    return _runtime->entityExtractor();
}

/** A tagger trained on the agent's own examples; null when they aren't enough. */
std::shared_ptr<const nlu::EntityExtractor> Session::State::Builder::trainEntityTagger(
    const std::shared_ptr<const nlu::SentenceEncoder>& encoder) const {
    std::vector<std::string> examples;
    for (const auto& intent : _options.agent->definition().intents()) {   // at most 64 each: patterns spell many
        const auto some = flow::plainExamples({intent.examples().begin(), intent.examples().end()}, flow::mostEncodedExamples);
        examples.insert(examples.end(), some.begin(), some.end());
    }
    // shortcut: trained per session (about a second); share it across sessions if many start at once.
    auto tagger = std::make_shared<nlu::TaggerEntityExtractor>(encoder, _options.agent->entities().modelLabels(), examples);
    return tagger->trained() ? tagger : nullptr;
}

/** What the agent's $context.* references read. */
void Session::State::Builder::connectAppContext() {
    if (!_options.context) return;
    _state->dialog->setContextSource([context = _options.context] {
        google::protobuf::Struct fields;
        const auto json = context->getContext();
        if (json.is_object()) {
            const auto status = google::protobuf::util::JsonStringToMessage(json.dump(), &fields);
            if (!status.ok()) spdlog::warn("[Session] $context unreadable: {}", status.message());
        }
        return fields;
    });
}

/** After each reply: the conversation is saved (conversationSnapshot) and the listeners told. */
void Session::State::Builder::observeReplies() {
    _state->dialog->setReplyObserver([events = std::weak_ptr<EventDispatcher>(_state->events), state = _state.get()](
                                         const flow::Reply& reply, const flow::FlowRuntime& conversation) {
        {
            auto saved = conversation.snapshot();
            std::lock_guard<std::mutex> lock(state->snapshotMutex);
            state->snapshot = std::move(saved);
        }
        if (auto dispatcher = events.lock()) postReply(*dispatcher, reply, conversation);
    });
}

/** The greeting waits for someone to hear it: a browser peer, a phone call. */
void Session::State::Builder::observeConnection() {
    auto tellDialog = [dialog = std::weak_ptr<flow::DialogProcessor>(_state->dialog)](bool connected) {
        if (auto processor = dialog.lock()) processor->setConnected(connected);
    };
    runAfterwards(_options.transport->onConnected, [tellDialog] { tellDialog(true); });
    runAfterwards(_options.transport->onDisconnected, [tellDialog] { tellDialog(false); });
}

} // namespace engine
} // namespace va
