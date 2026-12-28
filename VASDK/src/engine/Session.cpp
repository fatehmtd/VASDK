#include "engine/Session.h"

#include "SessionSettings.h"
#include "SessionState.h"

#include "llm/PromptTemplate.h"
#include "metrics/MetricsBinder.h"
#include "metrics/MetricsReporter.h"
#include "vasdk/engine/events.pb.h"

#include <google/protobuf/util/json_util.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <optional>

namespace va {
namespace engine {

using pipeline::FrameProcessor;

// ---- State: the pipeline's order, and the fallback providers

std::vector<std::shared_ptr<FrameProcessor>> Session::State::chain() const {
    std::vector<std::shared_ptr<FrameProcessor>> processors;
    auto add = [&processors](std::initializer_list<std::shared_ptr<FrameProcessor>> stages) {
        for (const auto& stage : stages)
            if (stage) processors.push_back(stage);
    };
    auto addSlot = [&](Slot slot) {
        const auto found = slots.find(slot);
        if (found != slots.end()) processors.insert(processors.end(), found->second.begin(), found->second.end());
    };
    add({transportInput, echoCancellation, audioProcessing, trigger, wakeWord});
    addSlot(Slot::AfterInput);
    // Speaker identification after STT: embedding the whole utterance takes ~70 ms per second of speech
    add({voiceActivity, turnDetection, transcription, speakerIdentification});
    addSlot(Slot::AfterTranscription);
    add({agentState, bargeInHandler});
    if (turnAssembler) add({turnAssembler, userInput});
    add({dialog});
    if (languageModel) add({languageModel, tools});
    addSlot(Slot::BeforeSynthesis);
    add({speech, eventTap, synthesis});
    addSlot(Slot::BeforeOutput);
    add({lipSync, transportOutput});   // lip sync hears what is played
    return processors;
}

bool Session::State::startPipeline() {
    auto started = std::make_shared<pipeline::Pipeline>();
    for (const auto& processor : chain()) started->addProcessor(processor);
    if (const auto& reporter = options.metricsReporter) {
        metrics::MetricsBinder::bind(*started, options.metricsConfig, reporter);
        reporter->addTransport(options.transport);
    }
    if (!started->build() || !started->start()) {
        started->stop();
        return false;
    }
    pipeline = std::move(started);
    return true;
}

void Session::State::postProviderSwitched(const std::string& kind, const std::string& from, const std::string& to,
                                          const std::string& reason) const {
    vasdk::engine::Event event;
    auto* switched = event.mutable_provider_switched();
    switched->set_kind(kind);
    switched->set_from(from);
    switched->set_to(to);
    switched->set_reason(reason);
    events->post(std::move(event));
    spdlog::warn("{} {}: {} → {} ({})", logTag, kind, from, to, reason);
}

void Session::State::switchProviders(bool toFallbacks, const std::string& reason) {
    const auto& set = *lease.providers;
    if (set.sttFallback) {
        transcription->replaceProvider(toFallbacks ? set.sttFallback : set.stt);
        postProviderSwitched("stt", toFallbacks ? set.sttId : set.sttFallbackId, toFallbacks ? set.sttFallbackId : set.sttId, reason);
    }
    if (set.ttsFallback) {
        synthesis->replaceProvider(toFallbacks ? set.ttsFallback : set.tts);
        postProviderSwitched("tts", toFallbacks ? set.ttsId : set.ttsFallbackId, toFallbacks ? set.ttsFallbackId : set.ttsId, reason);
    }
}

void Session::State::networkLost(const std::string& reason, bool dropLanguageModel) {
    std::lock_guard<std::mutex> lock(fallbackMutex);
    if (dropLanguageModel && !languageModelOffline->exchange(true)) {
        if (dialog) dialog->setPassUnmatchedTurns(false);
        postProviderSwitched("llm", "on", "off", reason);
    }
    if (offline) return;
    offline = true;
    if (fallbacksLoaded) switchProviders(true, reason);
    else if (!fallbackLoader.thread.joinable()) loadFallbacksThenSwitch(reason);   // else loading: it switches when done
}

void Session::State::loadFallbacksThenSwitch(const std::string& reason) {
    fallbackLoader.thread = std::thread([this, reason] {
        std::string error;
        const bool loaded = lease.runtime->loadFallbacks(*lease.providers, &error);
        if (!loaded) spdlog::warn("{} no fallback provider to switch to: {}", logTag, error);
        std::lock_guard<std::mutex> lock(fallbackMutex);
        fallbacksLoaded = true;
        if (offline) switchProviders(true, reason);
    });
}

void Session::State::networkBack() {
    std::lock_guard<std::mutex> lock(fallbackMutex);
    if (languageModelOffline->exchange(false)) {
        if (dialog) dialog->setPassUnmatchedTurns(languageModel != nullptr);
        postProviderSwitched("llm", "off", "on", "network up");
    }
    if (!offline) return;
    offline = false;
    if (fallbacksLoaded) switchProviders(false, "network up");
}

// ---- Session

Session::Session(std::shared_ptr<Runtime> runtime, Options options, std::string* error)
    : _state(createState(std::move(runtime), std::move(options), error)) {}

Session::~Session() {
    if (_state) stop();
}

bool Session::addProcessor(Slot slot, std::shared_ptr<FrameProcessor> processor) {
    if (_state->pipeline || !processor) return false;
    _state->slots[slot].push_back(std::move(processor));
    return true;
}

void Session::registerTool(const llm::Tool& tool) { _state->tools->registerTool(tool); }

int Session::addListener(engine::EventListener listener) { return _state->events->addListener(std::move(listener)); }
void Session::removeListener(int id) { _state->events->removeListener(id); }

// A providers.llm transport (llama.cpp, the app's) reads its instructions from its config, not
// from a prompt template: the system prompt and the tools' descriptions go there, once the app's
// tools are registered. Where the tool prompt carries the whole response contract (formats
// with no tool-call tags, LFM2's tool tokens), a text-shaped format instruction after it
// contradicts it and small models stop calling tools: it's dropped.
void Session::promptProviderLlm() {
    auto& transport = *_state->languageModelTransport;
    const auto format = transport.getPromptChatFormat();
    const std::string tools = _state->tools->renderToolDescriptions(format);
    auto config = transport.getConfig();
    config.systemPrompt = tools.empty() ? _state->options.systemPrompt : _state->options.systemPrompt + "\n\n" + tools;
    transport.setConfig(config);
    const bool toolPromptOwnsContract = !tools.empty() && (llm::PromptTemplate::create(format)->toolCallTags().first.empty() ||
                                                           format == llm::ChatFormat::LFM2_5 || format == llm::ChatFormat::LFM2);
    if (toolPromptOwnsContract) transport.setResponseFormatInstruction({});
}

bool Session::start(std::string* error) {
    auto fail = [this, error](const std::string& message) {
        spdlog::error("{} {}", _state->logTag, message);
        if (error) *error = message;
        return false;
    };
    if (_state->pipeline) return fail("already started");
    auto& transport = *_state->options.transport;
    if (!transport.initialize() || !transport.start()) return fail("transport " + transport.getName() + " failed to start");
    if (_state->languageModelFromProvider) promptProviderLlm();
    if (_state->dialog) _state->dialog->setConnected(transport.isConnected());

    if (!_state->startPipeline()) {
        transport.stop();
        return fail("pipeline failed to start");
    }
    spdlog::info("{} Started: {}", _state->logTag, describe());
    if (const auto& remote = _state->lease.runtime->config().remote_control(); remote.enabled()) {
        std::string reason;
        _state->remote = RemoteControl::start(*this, remote, &reason);
        if (!_state->remote) {
            stop();
            return fail(reason);
        }
    }
    return true;
}

void Session::stop() {
    _state->remote.reset();
    if (!_state->pipeline) return;
    _state->pipeline->stop();
    _state->options.transport->stop();
    _state->pipeline.reset();
}

void Session::say(const std::string& text) {
    auto frame = std::make_shared<transport::TextFrame>();
    frame->text = text;
    frame->isFinal = true;
    _state->speech->inject(frame);
}

void Session::injectUserText(const std::string& text) {
    if (!_state->languageModel && !_state->dialog) {
        spdlog::warn("{} injectUserText ignored: no LLM or agent configured", _state->logTag);
        return;
    }
    // What a spoken turn reaches the LLM as: the final transcript (for listeners), then the turn.
    auto transcription = std::make_shared<transport::TranscriptionFrame>();
    transcription->isFinal = true;
    transcription->transcriptionResult.text = text;
    transcription->transcriptionResult.confidence = 1.0f;
    _state->userInput->inject(transcription);
    auto turn = std::make_shared<transport::UserTurnFrame>();
    turn->text = text;
    turn->confidence = 1.0f;
    _state->userInput->inject(turn);
}

void Session::selectChoice(int index) {
    if (!_state->dialog) {
        spdlog::warn("{} selectChoice ignored: no agent", _state->logTag);
        return;
    }
    _state->dialog->selectChoice(index);
}

void Session::interrupt() { _state->trigger->trigger(transport::TriggerType::BUTTON_PRESS); }

void Session::fireTrigger(const std::string& name, const google::protobuf::Struct& payload) {
    if (!_state->dialog) {
        spdlog::warn("{} fireTrigger(\"{}\") ignored: no agent", _state->logTag, name);
        return;
    }
    _state->dialog->fireTrigger(name, payload);
}

namespace {

/** enroll_speaker or add_speaker; false, with the error set, when the session knows no speakers. */
bool handleSpeakerCommand(Session& session, const vasdk::engine::Command& command, std::string* error) {
    const auto& given = command.add_speaker();
    const bool done = command.has_add_speaker()
        ? session.addSpeaker(given.speaker_id(), std::vector<float>(given.embedding().begin(), given.embedding().end()))
        : session.enrollSpeaker(command.enroll_speaker());
    if (!done && error) *error = "no speaker identification: the config names no providers.speaker_embedding, or no speaker id";
    return done;
}

} // namespace

bool Session::handle(const vasdk::engine::Command& command, std::string* error) {
    switch (command.kind_case()) {
    case vasdk::engine::Command::kInjectText: injectUserText(command.inject_text()); return true;
    case vasdk::engine::Command::kSelectChoice: selectChoice(command.select_choice()); return true;
    case vasdk::engine::Command::kFireTrigger: fireTrigger(command.fire_trigger().name(), command.fire_trigger().payload()); return true;
    case vasdk::engine::Command::kSay: say(command.say()); return true;
    case vasdk::engine::Command::kInterrupt: interrupt(); return true;
    case vasdk::engine::Command::kSetSessionParam:
        setSessionParam(command.set_session_param().name(), command.set_session_param().value());
        return true;
    case vasdk::engine::Command::kResetConversation: resetConversation(); return true;
    case vasdk::engine::Command::kPushToTalk: pushToTalk(command.push_to_talk()); return true;
    case vasdk::engine::Command::kFollowUpListenMs: setFollowUpListenMs(std::max(0, command.follow_up_listen_ms())); return true;
    case vasdk::engine::Command::kSetEntityValues:
        setEntityValues(command.set_entity_values().name(),
                        std::vector<vasdk::nlu::EntityValue>(command.set_entity_values().values().begin(),
                                                             command.set_entity_values().values().end()));
        return true;
    case vasdk::engine::Command::kSetBackchannel: {
        auto current = backchannel();
        applyBackchannel(command.set_backchannel(), current);
        setBackchannel(current);
        return true;
    }
    case vasdk::engine::Command::kEnrollSpeaker:
    case vasdk::engine::Command::kAddSpeaker: return handleSpeakerCommand(*this, command, error);
    case vasdk::engine::Command::KIND_NOT_SET: break;
    }
    if (error) *error = "an empty command";
    return false;
}

bool Session::enrollSpeaker(const std::string& speakerId) {
    if (!_state->speakerIdentification || speakerId.empty()) return false;
    _state->speakerIdentification->requestEnrollment(speakerId);
    return true;
}

bool Session::addSpeaker(const std::string& speakerId, std::vector<float> voicePrint) {
    if (!_state->speakerIdentification || speakerId.empty() || voicePrint.empty()) return false;
    _state->speakerIdentification->addSpeaker(speakerId, std::move(voicePrint));
    return true;
}

std::map<std::string, std::vector<float>> Session::speakers() const {
    return _state->speakerIdentification ? _state->speakerIdentification->getSpeakers() : std::map<std::string, std::vector<float>>();
}

void Session::resetConversation() {
    interrupt();
    if (_state->languageModel) _state->languageModel->clearHistory();
    if (_state->dialog) _state->dialog->restart();
    spdlog::info("{} Conversation started over", _state->logTag);
}

void Session::setBackchannel(const pipeline::BackchannelConfig& backchannel) {
    _state->agentState->setBackchannelConfig(backchannel);
    _state->synthesis->setPendingPlayback(backchannel.pendingPlaybackMode, backchannel.duckGainDecibels, backchannel.duckDurationMs);
}

pipeline::BackchannelConfig Session::backchannel() const { return _state->agentState->getBackchannelConfig(); }

void Session::pushToTalk(bool held) {
    _state->trigger->trigger(transport::TriggerType::PUSH_TO_TALK, held ? "down" : "up");
}

void Session::setFollowUpListenMs(int ms) { _state->agentState->setFollowUpListenMs(ms); }

void Session::setSessionParam(const std::string& name, const google::protobuf::Value& value) {
    if (!_state->dialog) {
        spdlog::warn("{} setSessionParam ignored: no agent", _state->logTag);
        return;
    }
    _state->dialog->setSessionParam(name, value);
}

void Session::setEntityValues(const std::string& name, const std::vector<vasdk::nlu::EntityValue>& values) {
    if (!_state->dialog) {
        spdlog::warn("{} setEntityValues ignored: no agent", _state->logTag);
        return;
    }
    _state->dialog->setEntityValues(name, values);
}

const std::string& Session::id() const { return _state->options.id; }
bool Session::hasLLM() const { return _state->languageModel != nullptr; }

void Session::setNetworkAvailable(bool available) {
    if (available) _state->networkBack();
    else _state->networkLost("network down", true);
}

vasdk::flow::ConversationSnapshot Session::conversationSnapshotMessage() const {
    std::lock_guard<std::mutex> lock(_state->snapshotMutex);
    return _state->snapshot;
}

// Its JSON form, with the proto's field names: {"flow", "page", "session", "form": {"goal", "slots"}}.
std::string Session::conversationSnapshot() const {
    const auto snapshot = conversationSnapshotMessage();
    if (snapshot.flow().empty()) return {};
    google::protobuf::json::PrintOptions options;
    options.preserve_proto_field_names = true;
    std::string json;
    (void)google::protobuf::util::MessageToJsonString(snapshot, &json, options);
    return json;
}

void Session::resumeConversation(const vasdk::flow::ConversationSnapshot& snapshot) {
    if (!_state->dialog) {
        spdlog::warn("{} resumeConversation: no agent", _state->logTag);
        return;
    }
    _state->dialog->setResumeFrom(snapshot);
}

void Session::resumeConversation(const std::string& snapshotJson) {
    vasdk::flow::ConversationSnapshot snapshot;
    google::protobuf::json::ParseOptions options;
    options.ignore_unknown_fields = true;
    if (!google::protobuf::util::JsonStringToMessage(snapshotJson, &snapshot, options).ok()) {
        spdlog::warn("{} resumeConversation: not a snapshot", _state->logTag);
        return;
    }
    resumeConversation(snapshot);
}

std::optional<std::chrono::system_clock::time_point> Session::nextScheduledTrigger() const {
    return _state->dialog ? _state->dialog->nextScheduledTrigger() : std::nullopt;
}

std::string Session::triggerState() const { return _state->dialog ? _state->dialog->triggerState() : std::string(); }

void Session::restoreTriggerState(const std::string& json) {
    if (_state->dialog && !json.empty()) _state->dialog->restoreTriggerState(json);
}

bool Session::usingFallbacks() const {
    std::lock_guard<std::mutex> lock(_state->fallbackMutex);
    return _state->offline;
}

std::string Session::describe() const {
    std::string description;
    for (const auto& processor : _state->chain()) {
        if (!description.empty()) description += " → ";
        description += processor->getName();
        const std::string provider = processor->getProviderName();
        if (!provider.empty()) description += " (" + provider + ")";
    }
    return description;
}

std::shared_ptr<AudioRingBuffer> Session::inputRingBuffer() const { return _state->ringBuffer; }
std::shared_ptr<llm::ToolDispatchProcessor> Session::toolDispatcher() const { return _state->tools; }
std::shared_ptr<llm::LLMTransport> Session::llmTransport() const { return _state->languageModelTransport; }
std::shared_ptr<pipeline::Pipeline> Session::pipeline() const { return _state->pipeline; }

} // namespace engine
} // namespace va
