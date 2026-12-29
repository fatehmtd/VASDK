#include "flow/DialogProcessor.h"

#include <google/protobuf/util/json_util.h>
#include <spdlog/spdlog.h>

namespace va {
namespace flow {

namespace {
// setConnected() from a transport thread, handled on the processor's own thread.
class ConnectionFrame : public transport::Frame {
public:
    explicit ConnectionFrame(bool connected) : connected(connected) {}
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<ConnectionFrame>(connected); }
    const bool connected;
};

// setSessionParam() from an app thread, applied on the processor's own thread.
class SessionParamFrame : public transport::Frame {
public:
    SessionParamFrame(std::string name, Value value) : name(std::move(name)), value(std::move(value)) {}
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<SessionParamFrame>(name, value); }
    const std::string name;
    const Value value;
};

// setEntityValues() from an app thread, applied on the processor's own thread.
class EntityValuesFrame : public transport::Frame {
public:
    EntityValuesFrame(std::string name, std::vector<vasdk::nlu::EntityValue> values)
        : name(std::move(name)), values(std::move(values)) {}
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<EntityValuesFrame>(name, values); }
    const std::string name;
    const std::vector<vasdk::nlu::EntityValue> values;
};

// restart() from an app thread, handled on the processor's own thread.
class RestartFrame : public transport::Frame {
public:
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<RestartFrame>(); }
};

// selectChoice() from an app thread, handled on the processor's own thread.
class ChoiceFrame : public transport::Frame {
public:
    explicit ChoiceFrame(int index) : index(index) {}
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<ChoiceFrame>(index); }
    const int index;
};

// After a question, the mic stays open past the no-input timer, so its reprompt is heard.
// shortcut: a fixed allowance for the reprompt to start playing; measure TTS start-up if it's too short.
constexpr int noInputReplyMarginMs = 2000;

// The no-input timer fired, handled on the processor's own thread.
class NoInputFrame : public transport::Frame {
public:
    explicit NoInputFrame(uint64_t generation) : generation(generation) {}
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<NoInputFrame>(generation); }
    const uint64_t generation;
};

// The inactivity timer fired, handled on the processor's own thread.
class InactivityFrame : public transport::Frame {
public:
    explicit InactivityFrame(uint64_t generation) : generation(generation) {}
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<InactivityFrame>(generation); }
    const uint64_t generation;
};

// A second has passed: time to check schedule and context_change triggers.
class TickFrame : public transport::Frame {
public:
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<TickFrame>(); }
};

// fireTrigger() from an app thread, decided on the processor's own.
class TriggerFrame : public transport::Frame {
public:
    TriggerFrame(std::string name, google::protobuf::Struct payload) : name(std::move(name)), payload(std::move(payload)) {}
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<TriggerFrame>(name, payload); }
    const std::string name;
    const google::protobuf::Struct payload;
};
} // namespace

// A reply from the conversation's thread, spoken on the processor's own.
class DialogProcessor::ReplyFrame : public transport::Frame {
public:
    transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
    std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<ReplyFrame>(*this); }
    Reply reply;
    int noInputMs = 0;
    bool filler = false;                       // said while a tool runs; the turn's reply follows
    std::shared_ptr<transport::Frame> turn;    // the user turn it answers
    bool mayPassOn = false;                    // not understood, and not private: an LLM may take it
    bool fromTrigger = false;                  // a trigger's; with nothing to say, it changes nothing
    uint64_t turnId = 0;                       // the UserTurnFrame::turnId it answers; 0: none
};

DialogProcessor::DialogProcessor(std::shared_ptr<const CompiledAgent> agent)
    : _conversation(agent), _beforeLastTurn(agent), _agent(agent) {
    prepare(_conversation);
    _inactivityTriggers = _conversation.inactivityTriggers();
    std::sort(_inactivityTriggers.begin(), _inactivityTriggers.end(),
              [](const auto& a, const auto& b) { return a.second < b.second; });
    for (const auto& trigger : agent->definition().triggers())
        _timedTriggers = _timedTriggers || trigger.source().has_schedule() || trigger.source().has_context_change();
}

void DialogProcessor::setChatMinShare(float share) {
    _chatMinShare = share;
    prepare(_conversation);
    prepare(_beforeLastTurn);
}

void DialogProcessor::prepare(FlowRuntime& conversation) {
    conversation.setChatMinShare(_chatMinShare);
    conversation.setContextSource(_contextSource);
    if (_toolCaller) conversation.setToolCaller(_toolCaller);
    if (_understandingProvider) conversation.setNlu(_understandingProvider);
    if (_embeddings) conversation.setEmbeddings(_embeddings);
    if (_entityExtractor) conversation.setEntityExtractor(_entityExtractor);
    conversation.setExactRules(_exactRules);
    if (_languageModel) conversation.setLlm(_languageModel);
    conversation.setLlmProfiles(_languageModelProfiles);
    conversation.setInterrupted([this] { return _givenUpBefore.load() > _answering; });
    conversation.setFillerSink([this](const Reply& sofar) {
        auto frame = std::make_shared<ReplyFrame>();
        frame->reply = sofar;
        frame->filler = true;
        frame->turnId = _answeringTurnId;
        enqueueFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
    });
}

bool DialogProcessor::shouldProcess(std::shared_ptr<transport::Frame> frame) const {
    const auto type = frame->getType();
    return type == transport::FrameType::USER_TURN || type == transport::FrameType::AGENT_STATE ||
           type == transport::FrameType::TRANSCRIPTION ||
           dynamic_cast<const ConnectionFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const SessionParamFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const EntityValuesFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const ChoiceFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const NoInputFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const ReplyFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const RestartFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const InactivityFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const TriggerFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const TickFrame*>(frame.get()) != nullptr ||
           dynamic_cast<const transport::TurnReplacedFrame*>(frame.get()) != nullptr;
}

bool DialogProcessor::initialize() {
    if (!FrameProcessor::initialize()) return false;
    if (getMetricsConfig().enabled && _collector) {
        auto counter = [this](metrics::CounterHandle& handle, const char* name, const char* help) {
            handle.initialize(_collector, metrics::MetricDescriptor{name, metrics::MetricType::Counter, help});
        };
        counter(_flowMetrics.turns, "flow_turns", "User turns the agent answered");
        counter(_flowMetrics.noMatch, "flow_no_match", "Turns no route understood");
        counter(_flowMetrics.noInput, "flow_no_input", "Questions met with silence");
        counter(_flowMetrics.maxReprompts, "flow_max_reprompts", "Too many misses in a row");
        counter(_flowMetrics.toolErrors, "flow_tool_errors", "call_tool failures");
        counter(_flowMetrics.clarify, "flow_clarify", "Did-you-mean questions");
        counter(_flowMetrics.pageChanges, "flow_page_changes", "Pages entered");
        counter(_flowMetrics.sessionsEnded, "flow_sessions_ended", "Conversations the agent ended");
        counter(_flowMetrics.passedToLlm, "flow_passed_to_llm", "Turns passed on to the LLM");
        counter(_flowMetrics.triggersSaid, "flow_triggers_said", "Triggers delivered");
        _flowMetrics.turnMs.initialize(_collector, metrics::MetricDescriptor{"flow_turn_ms", metrics::MetricType::Sampler,
                                                                            "Time to answer a user turn"});
    }
    return true;
}

void DialogProcessor::count(const Reply& reply) {
    if (reply.event == eventNoMatch) _flowMetrics.noMatch.increment();
    else if (reply.event == eventNoInput) _flowMetrics.noInput.increment();
    else if (reply.event == eventMaxReprompts) _flowMetrics.maxReprompts.increment();
    else if (reply.event == eventToolError) _flowMetrics.toolErrors.increment();
    else if (reply.event == eventClarify) _flowMetrics.clarify.increment();
    for (size_t i = 0; i < reply.pageChanges.size(); ++i) _flowMetrics.pageChanges.increment();
    for (const auto& trigger : reply.triggers)
        if (trigger.decision == vasdk::flow::STARTED) _flowMetrics.triggersSaid.increment();
    if (reply.endsSession) _flowMetrics.sessionsEnded.increment();
}

bool DialogProcessor::start() {
    {
        std::lock_guard<std::mutex> lock(_timerMutex);
        _timerStop = false;
    }
    {
        std::lock_guard<std::mutex> lock(_tasksMutex);
        _tasksStop = false;
    }
    _givenUpBefore = 0;
    _answering = _turnsSeen;
    if (!_timerThread.joinable()) _timerThread = std::thread(&DialogProcessor::noInputTimerLoop, this);
    if (!_conversationThread.joinable()) _conversationThread = std::thread(&DialogProcessor::conversationLoop, this);
    if (_timedTriggers) arm(_tick, 1000);
    return FrameProcessor::start();
}

void DialogProcessor::stop() {
    {
        std::lock_guard<std::mutex> lock(_timerMutex);
        _timerStop = true;
    }
    _timerChanged.notify_all();
    if (_timerThread.joinable()) _timerThread.join();
    {
        std::lock_guard<std::mutex> lock(_tasksMutex);
        _tasksStop = true;
    }
    _givenUpBefore = UINT64_MAX;   // a turn waiting for the LLM stops waiting
    _tasksChanged.notify_all();
    if (_conversationThread.joinable()) _conversationThread.join();
    FrameProcessor::stop();
}

void DialogProcessor::post(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(_tasksMutex);
        _tasks.push_back(std::move(task));
    }
    _tasksChanged.notify_one();
}

void DialogProcessor::conversationLoop() {
    std::unique_lock<std::mutex> lock(_tasksMutex);
    while (true) {
        _tasksChanged.wait(lock, [this] { return _tasksStop || !_tasks.empty(); });
        if (_tasksStop) return;   // what's left would be spoken after the pipeline stopped
        auto task = std::move(_tasks.front());
        _tasks.pop_front();
        lock.unlock();
        task();
        lock.lock();
    }
}

void DialogProcessor::deliver(Reply reply, std::shared_ptr<transport::Frame> turn, bool mayPassOn, bool fromTrigger) {
    if (reply.givenUp) return;   // the user went on while the LLM thought: nothing to say, nor to pass on
    count(reply);
    if (_observer) _observer(reply, _conversation);
    auto frame = std::make_shared<ReplyFrame>();
    frame->reply = std::move(reply);
    frame->noInputMs = _conversation.noInputMs();
    frame->turn = std::move(turn);
    frame->mayPassOn = mayPassOn;
    frame->fromTrigger = fromTrigger;
    if (auto user = std::dynamic_pointer_cast<transport::UserTurnFrame>(frame->turn)) frame->turnId = user->turnId;
    enqueueFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
}

void DialogProcessor::arm(Timer& timer, int milliseconds) {
    std::lock_guard<std::mutex> lock(_timerMutex);
    ++timer.generation;
    timer.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    _timerChanged.notify_all();
}

void DialogProcessor::disarm(Timer& timer) {
    std::lock_guard<std::mutex> lock(_timerMutex);
    if (!timer.deadline) return;
    ++timer.generation;
    timer.deadline.reset();
    _timerChanged.notify_all();
}

// After a reply has played: the next inactivity trigger, counted from now.
void DialogProcessor::armInactivity() {
    if (_nextInactivity < _inactivityTriggers.size()) arm(_inactivity, _inactivityTriggers[_nextInactivity].second);
}

void DialogProcessor::noInputTimerLoop() {
    std::unique_lock<std::mutex> lock(_timerMutex);
    while (!_timerStop) {
        const Timer* next = nullptr;
        for (const Timer* timer : {&_noInput, &_inactivity, &_tick})
            if (timer->deadline && (!next || *timer->deadline < *next->deadline)) next = timer;
        if (!next) {
            _timerChanged.wait(lock);
            continue;
        }
        const auto deadline = *next->deadline;
        const auto generation = next->generation;
        if (_timerChanged.wait_until(lock, deadline) != std::cv_status::timeout || generation != next->generation) continue;
        const bool noInput = next == &_noInput, tick = next == &_tick;
        (noInput ? _noInput : tick ? _tick : _inactivity).deadline.reset();
        lock.unlock();
        if (noInput) enqueueFrame(std::make_shared<NoInputFrame>(generation), pipeline::FlowDirection::DOWNSTREAM);
        else if (tick) enqueueFrame(std::make_shared<TickFrame>(), pipeline::FlowDirection::DOWNSTREAM);
        else enqueueFrame(std::make_shared<InactivityFrame>(generation), pipeline::FlowDirection::DOWNSTREAM);
        lock.lock();
    }
}

void DialogProcessor::fireTrigger(const std::string& name, const google::protobuf::Struct& payload) {
    enqueueFrame(std::make_shared<TriggerFrame>(name, payload), pipeline::FlowDirection::DOWNSTREAM);
}

std::optional<std::chrono::system_clock::time_point> DialogProcessor::nextScheduledTrigger() const {
    std::lock_guard<std::mutex> lock(_triggerStateMutex);
    return _nextScheduled;
}

std::string DialogProcessor::triggerState() const {
    std::lock_guard<std::mutex> lock(_triggerStateMutex);
    return _triggerState;
}

void DialogProcessor::restoreTriggerState(std::string json) {
    post([this, json = std::move(json)] {
        if (!_conversation.restoreTriggerState(json)) spdlog::warn("[Dialog] the trigger state isn't readable: ignored");
        _beforeLastTurn.restoreTriggerState(json);
        keepTriggerState();
    });
}

void DialogProcessor::keepTriggerState() {
    auto next = _conversation.nextScheduledTrigger();
    auto state = _conversation.triggerState();
    std::lock_guard<std::mutex> lock(_triggerStateMutex);
    _nextScheduled = next;
    _triggerState = std::move(state);
}

void DialogProcessor::setSessionParam(const std::string& name, const Value& value) {
    enqueueFrame(std::make_shared<SessionParamFrame>(name, value), pipeline::FlowDirection::DOWNSTREAM);
}

void DialogProcessor::setEntityValues(const std::string& name, std::vector<vasdk::nlu::EntityValue> values) {
    enqueueFrame(std::make_shared<EntityValuesFrame>(name, std::move(values)), pipeline::FlowDirection::DOWNSTREAM);
}

void DialogProcessor::selectChoice(int index) {
    enqueueFrame(std::make_shared<ChoiceFrame>(index), pipeline::FlowDirection::DOWNSTREAM);
}

void DialogProcessor::setContextSource(FlowRuntime::ContextSource source) {
    _contextSource = std::move(source);
    _conversation.setContextSource(_contextSource);
    _beforeLastTurn.setContextSource(_contextSource);
}

void DialogProcessor::setNlu(std::shared_ptr<const nlu::NluProvider> provider,
                             std::shared_ptr<const nlu::EmbeddingNluProvider> embeddings) {
    _understandingProvider = std::move(provider);
    _embeddings = std::move(embeddings);
    prepare(_conversation);
    prepare(_beforeLastTurn);
}

void DialogProcessor::setLlm(std::shared_ptr<const llm::Completion> completion) {
    _languageModel = std::move(completion);
    prepare(_conversation);
    prepare(_beforeLastTurn);
}

void DialogProcessor::setLlmProfiles(std::map<std::string, std::shared_ptr<const llm::Completion>> profiles) {
    _languageModelProfiles = std::move(profiles);
    prepare(_conversation);
    prepare(_beforeLastTurn);
}

void DialogProcessor::setToolCaller(ToolCaller caller) {
    _toolCaller = std::move(caller);
    _conversation.setToolCaller(_toolCaller);
    _beforeLastTurn.setToolCaller(_toolCaller);
}

void DialogProcessor::noteSaid(const std::string& text) {
    post([this, text] { _conversation.noteSaid(text); });
}

void DialogProcessor::restart() {
    enqueueFrame(std::make_shared<RestartFrame>(), pipeline::FlowDirection::DOWNSTREAM);
}

void DialogProcessor::setConnected(bool connected) {
    enqueueFrame(std::make_shared<ConnectionFrame>(connected), pipeline::FlowDirection::DOWNSTREAM);
}

void DialogProcessor::processFrame(std::shared_ptr<transport::Frame> frame, pipeline::FlowDirection direction) {
    if (direction != pipeline::FlowDirection::DOWNSTREAM) {
        pushUpstream(frame);
        return;
    }
    switch (frame->getType()) {
    case transport::FrameType::TRANSCRIPTION:
        if (_privateAnswer) std::static_pointer_cast<transport::TranscriptionFrame>(frame)->sensitive = true;
        pushDownstream(frame);
        break;
    case transport::FrameType::USER_TURN:
        takeUserTurn(std::static_pointer_cast<transport::UserTurnFrame>(frame));
        break;
    case transport::FrameType::AGENT_STATE:
        pushDownstream(frame);
        followAgentState(static_cast<const transport::AgentStateFrame&>(*frame));
        break;
    default:
        handleControlFrame(frame);
    }
}

// This processor's own frames: what another thread asked for, or a timer that fired.
void DialogProcessor::handleControlFrame(const std::shared_ptr<transport::Frame>& frame) {
    if (auto replaced = dynamic_cast<const transport::TurnReplacedFrame*>(frame.get())) {
        // Ahead of the stale turn's reply when it overtook its handling: that reply goes unsaid.
        _replacedTurns.push_back(replaced->turnId);
        if (_replacedTurns.size() > 16) _replacedTurns.pop_front();
        pushDownstream(frame);
    } else if (auto ready = std::dynamic_pointer_cast<ReplyFrame>(frame)) {
        takeReply(ready);
    } else if (auto noInput = dynamic_cast<const NoInputFrame*>(frame.get())) {
        if (isCurrent(_noInput, noInput->generation)) answerNoInput();
    } else if (auto inactivity = dynamic_cast<const InactivityFrame*>(frame.get())) {
        if (isCurrent(_inactivity, inactivity->generation)) fireNextInactivityTrigger();
    } else if (dynamic_cast<const TickFrame*>(frame.get())) {
        checkTimedTriggers();
    } else if (auto trigger = std::dynamic_pointer_cast<TriggerFrame>(frame)) {
        post([this, trigger, betweenTurns = betweenTurns()] {
            deliver(_conversation.fireTrigger(trigger->name, trigger->payload, betweenTurns), nullptr, false, true);
        });
    } else if (auto choice = dynamic_cast<const ChoiceFrame*>(frame.get())) {
        takeChoice(choice->index);
    } else if (auto param = std::dynamic_pointer_cast<SessionParamFrame>(frame)) {
        post([this, param] {
            std::string error;
            if (!_conversation.setSessionParam(param->name, param->value, &error)) spdlog::error("[Dialog] {}", error);
        });
    } else if (auto entityValues = std::dynamic_pointer_cast<EntityValuesFrame>(frame)) {
        post([this, entityValues] {
            std::string error;
            if (!_conversation.setEntityValues(entityValues->name, entityValues->values, &error)) spdlog::error("[Dialog] {}", error);
        });
    } else if (dynamic_cast<const RestartFrame*>(frame.get())) {
        startOver();
    } else if (auto connection = dynamic_cast<const ConnectionFrame*>(frame.get())) {
        changeConnection(connection->connected);
    }
}

// A reply is ready: said, unless its turn was replaced or it has to cut off the one playing first.
void DialogProcessor::takeReply(const std::shared_ptr<ReplyFrame>& ready) {
    if (ready->turnId != 0 &&
        std::find(_replacedTurns.begin(), _replacedTurns.end(), ready->turnId) != _replacedTurns.end()) {
        spdlog::info("[Dialog] turn {} was replaced: its reply is dropped", ready->turnId);
        return;
    }
    if (ready->filler) {
        speak(ready->reply, true, ready->turnId);
        return;
    }
    // A trigger queued or dropped: the conversation is where it was.
    if (ready->fromTrigger && ready->reply.text.empty() && !ready->reply.expectsReply && !ready->reply.endsSession) return;
    // An IMMEDIATE trigger while a reply plays: that reply is cut off, as by the cancel button,
    // and this one said once it is (TTS drops text that comes before the interrupt resolves).
    if (ready->reply.cutsIn && _replyPlaying && _interrupter && _agentState == transport::AgentState::SPEAKING) {
        spdlog::info("[Dialog] an immediate trigger cuts off the reply playing");
        _cutIn = ready;
        _interrupter();
        return;
    }
    sayReply(*ready);
}

// Speaks a reply, or passes its turn on to the LLM when that may answer it.
void DialogProcessor::sayReply(const ReplyFrame& ready) {
    _noInputMs = ready.noInputMs;
    const auto turn = std::dynamic_pointer_cast<transport::UserTurnFrame>(ready.turn);
    if (ready.mayPassOn && _passUnmatchedTurns) {
        _flowMetrics.passedToLlm.increment();
        // The LLM a route named answers it (llm_profile); otherwise the conversation's own.
        if (turn) turn->llmProfile = ready.reply.llmProfile;
        pushDownstream(ready.turn);
        return;
    }
    if (ready.reply.endsSession) _greetingPending = true;   // on the next activation or caller
    // What it answers, for the LLM to know of later turns; not an answer to a private question.
    speak(ready.reply, false, ready.turnId, turn && !_privateAnswer ? turn->text : std::string());
}

void DialogProcessor::takeUserTurn(const std::shared_ptr<transport::UserTurnFrame>& turn) {
    disarmNoInput();
    disarm(_inactivity);
    _nextInactivity = 0;
    _greetingPending = false;   // the user spoke first: their words are routed on the start page
    // A resumed turn: the one it replaces, if it's still waiting for the LLM, stops waiting.
    const uint64_t number = ++_turnsSeen;
    if (turn->replacesPrevious) _givenUpBefore = number;
    post([this, turn, privateAnswer = _privateAnswer, number] { answerTurn(turn, privateAnswer, number); });
}

// The turn's words. Resumed, the conversation goes back to before the previous turn and the whole
// is answered; but when that would only get the previous answer again and the new words ask for
// something else, they are answered on their own.
std::string DialogProcessor::wordsToAnswer(const transport::UserTurnFrame& turn) {
    if (!turn.replacesPrevious) return turn.text;
    std::string whole = turn.text;
    if (!_lastTurnText.empty() && turn.text.rfind(_lastTurnText + " ", 0) == 0) {
        const std::string added = turn.text.substr(_lastTurnText.size() + 1);
        whole = _lastAnswered + " " + added;
        const std::string addedIntent = _lastIntent.empty() ? std::string() : _conversation.intentByRules(added);
        if (!addedIntent.empty() && addedIntent != _lastIntent && _beforeLastTurn.intentByRules(whole) == _lastIntent) return added;
    }
    _conversation = _beforeLastTurn;
    return whole;
}

// On the conversation's thread.
void DialogProcessor::answerTurn(const std::shared_ptr<transport::UserTurnFrame>& turn, bool privateAnswer, uint64_t number) {
    _answering = number;
    _answeringTurnId = turn->turnId;
    const std::string words = wordsToAnswer(*turn);
    _beforeLastTurn = _conversation;
    const bool confirming = _conversation.awaitsConfirmation();
    const auto started = std::chrono::steady_clock::now();
    _conversation.setLlmHasConversation(_languageModelTookLastTurn && _passUnmatchedTurns);
    auto reply = _conversation.handleText(words);
    _lastTurnText = turn->text;
    _lastAnswered = words;
    _lastIntent = reply.intent;
    _flowMetrics.turns.increment();
    _flowMetrics.turnMs.observe(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    spdlog::info("[Dialog] \"{}\" → {} on {}/{}", privateAnswer ? maskValue(words) : redact(words, reply.sensitiveValues),
                 reply.matched ? "route " + reply.intent + (reply.toLlm ? " → LLM" : "") : "not understood",
                 _conversation.flowName(), _conversation.pageName());
    // Not understood, or a route that hands the turn to the LLM (target LLM). A private answer never goes
    // to one, nor does what isn't a yes or no to a read-back: it can't confirm, and may say it did.
    const bool mayPassOn = ((!reply.matched && !confirming) || reply.toLlm) && !privateAnswer;
    noteWhoAnswers(reply, mayPassOn && _passUnmatchedTurns);
    deliver(std::move(reply), turn, mayPassOn);
}

// Whether the LLM takes the turn (`passOn`) or the agent does, and with which profile. On the
// conversation's thread.
void DialogProcessor::noteWhoAnswers(Reply& reply, bool passOn) {
    // The LLM takes the turn: the agent's miss (its count, a no-match or max-reprompts handler) never happened.
    if (passOn) _conversation = _beforeLastTurn;
    // A route's llm_profile keeps the conversation with that LLM: a quiz's answers, nothing
    // understood, go to the profile that asked the question, until a route answers a turn.
    if (passOn && reply.toLlm) _languageModelProfile = reply.llmProfile;
    else if (!passOn && !reply.intent.empty()) _languageModelProfile.clear();
    if (passOn) reply.llmProfile = _languageModelProfile;
    // The LLM keeps the conversation until the agent takes a route ("You're welcome." doesn't).
    if (passOn || !reply.intent.empty()) _languageModelTookLastTurn = passOn;
}

void DialogProcessor::answerNoInput() {
    post([this] {
        _beforeLastTurn = _conversation;
        _conversation.setLlmHasConversation(_languageModelTookLastTurn && _passUnmatchedTurns);
        auto reply = _conversation.handleNoInput();
        spdlog::info("[Dialog] no input → {} on {}/{}", reply.event, _conversation.flowName(), _conversation.pageName());
        deliver(std::move(reply));
    });
}

void DialogProcessor::fireNextInactivityTrigger() {
    if (_nextInactivity >= _inactivityTriggers.size()) return;
    const std::string name = _inactivityTriggers[_nextInactivity++].first;
    post([this, name] { deliver(_conversation.fireTrigger(name), nullptr, false, true); });
}

// Each second: the schedule and context_change triggers that are due.
void DialogProcessor::checkTimedTriggers() {
    arm(_tick, 1000);
    post([this, betweenTurns = betweenTurns()] {
        auto reply = _conversation.checkTriggers(betweenTurns);
        keepTriggerState();
        if (!reply.triggers.empty()) deliver(std::move(reply), nullptr, false, true);
    });
}

void DialogProcessor::takeChoice(int index) {
    disarmNoInput();
    _greetingPending = false;
    post([this, index] {
        _beforeLastTurn = _conversation;
        auto reply = _conversation.selectChoice(index);
        spdlog::info("[Dialog] choice {} → {} on {}/{}", index, reply.matched ? "route " + reply.intent : "not understood",
                     _conversation.flowName(), _conversation.pageName());
        deliver(std::move(reply));
    });
}

void DialogProcessor::startOver() {
    disarmNoInput();
    giveUpTurns();
    post([this, number = _turnsSeen.load()] {
        _answering = number;
        _conversation = FlowRuntime(_agent);
        prepare(_conversation);
        _beforeLastTurn = _conversation;
    });
    _greetingPending = true;
    _privateAnswer = false;
    _awaitingAnswer = false;
    _cutIn.reset();
}

void DialogProcessor::changeConnection(bool connected) {
    if (connected == _connected) return;
    _connected = connected;
    if (!_connected) {
        // The caller left: whoever connects next starts a new conversation.
        spdlog::info("[Dialog] Disconnected - the next conversation starts over");
        startOver();
    }
    greetIfReady();
}

// Whether a fired timer still counts: false once it was armed again or disarmed.
bool DialogProcessor::isCurrent(const Timer& timer, uint64_t generation) {
    std::lock_guard<std::mutex> lock(_timerMutex);
    return generation == timer.generation;
}

// No reply playing or on its way, and the user isn't speaking.
bool DialogProcessor::betweenTurns() const {
    return !_replyPlaying && !_userSpeaking && _agentState != transport::AgentState::THINKING &&
           _agentState != transport::AgentState::SPEAKING;
}

// What the agent's state means for the conversation: timers, the greeting, replies that waited.
void DialogProcessor::followAgentState(const transport::AgentStateFrame& state) {
    _agentState = state.currentState;
    const bool replyEnded = state.transition == transport::AgentStateTransition::SYNTHESIS_COMPLETED;
    // The flow's reply played to its end, or the user cut it off.
    if (replyEnded) {
        _replyPlaying = false;
    } else if (state.transition == transport::AgentStateTransition::BARGE_IN_INTERRUPT && _replyPlaying) {
        _replyPlaying = false;
        post([this] { _conversation.replyInterrupted(); });
    }
    if (state.transition == transport::AgentStateTransition::USER_STARTED_SPEAKING) _userSpeaking = true;
    else if (state.currentState != transport::AgentState::LISTENING) _userSpeaking = false;
    if (replyEnded && !_greetingPending) {
        armInactivity();
        deliverQueuedTriggers();
    }
    waitForAnswer(state);
    // Activated (at start when always on, else by the wake word or button): greet if it's due.
    if (state.previousState == transport::AgentState::IDLE && state.currentState == transport::AgentState::LISTENING)
        greetIfReady();
    // The reply an IMMEDIATE trigger cut off has stopped (or played out first): the trigger's turn.
    if (_cutIn && (replyEnded || state.transition == transport::AgentStateTransition::INTERRUPT_RESOLVED)) {
        const auto cutIn = std::move(_cutIn);
        _cutIn.reset();
        disarmNoInput();
        disarm(_inactivity);
        sayReply(*cutIn);
    }
}

// The triggers that waited for the reply to end.
void DialogProcessor::deliverQueuedTriggers() {
    post([this] {
        auto reply = _conversation.deliverQueued();
        if (!reply.triggers.empty()) deliver(std::move(reply), nullptr, false, true);
    });
}

// A question has finished playing: wait for an answer. Anything else stops waiting.
void DialogProcessor::waitForAnswer(const transport::AgentStateFrame& state) {
    const bool listening = state.currentState == transport::AgentState::LISTENING;
    if (state.transition == transport::AgentStateTransition::SYNTHESIS_COMPLETED && listening && _awaitingAnswer) {
        if (_noInputMs > 0) armNoInput(_noInputMs);
    } else if (state.transition != transport::AgentStateTransition::FOLLOW_UP_WINDOW_CLOSED || !listening) {
        disarmNoInput();
    }
}

void DialogProcessor::greetIfReady() {
    if (!_greetingPending || !_connected || _agentState == transport::AgentState::IDLE) return;
    _greetingPending = false;
    if (!_resumeFrom.flow().empty()) {
        post([this, snapshot = std::move(_resumeFrom)] {
            bool resumed = false;
            auto reply = _conversation.resume(snapshot, &resumed);
            spdlog::info("[Dialog] {} on {}/{}", resumed ? "resumed" : "started over", _conversation.flowName(),
                         _conversation.pageName());
            deliver(std::move(reply));
        });
        _resumeFrom.Clear();
        return;
    }
    post([this] { deliver(_conversation.start()); });
}

void DialogProcessor::speak(const Reply& reply, bool filler, uint64_t turnId, const std::string& heard) {
    if (!filler) {
        _awaitingAnswer = reply.expectsReply;
        _privateAnswer = reply.expectsReply && reply.expectation.secure_entry();
    }
    if (reply.text.empty()) return;
    _replyPlaying = true;
    if (!filler) announceListening(reply);
    // A frame per part: a part that can't be interrupted, or has SSML, is spoken on its own.
    for (size_t i = 0; i < reply.segments.size(); ++i) {
        auto text = partOf(reply, i);
        text->turnId = turnId;
        if (text->isFinal && !filler) text->answers = heard;
        pushDownstream(text);
    }
}

// Tells the stages before this one how long to listen after the reply, and how.
void DialogProcessor::announceListening(const Reply& reply) {
    // How long the mic stays open after this reply: the agent's own setting, and at least until
    // the no-input reprompt of a question.
    auto window = std::make_shared<transport::FollowUpListenFrame>();
    window->listenMs = reply.followUpListenMs;
    if (const int noInputMs = reply.expectsReply ? _noInputMs : 0; noInputMs > 0)
        window->atLeastMs = noInputMs + noInputReplyMarginMs;
    pushUpstream(window);
    // How to listen for the answer; a reply that asks nothing resets it.
    auto policy = std::make_shared<transport::TurnPolicyFrame>();
    using TurnEnd = transport::TurnPolicyFrame::TurnEnd;
    const auto turnEnd = reply.expectsReply ? reply.expectation.turn_end() : vasdk::flow::Expectation::NORMAL;
    policy->turnEnd = turnEnd == vasdk::flow::Expectation::PATIENT ? TurnEnd::Patient
                    : turnEnd == vasdk::flow::Expectation::SNAPPY  ? TurnEnd::Snappy
                                                                    : TurnEnd::Normal;
    if (reply.expectsReply) policy->hints.assign(reply.expectation.hints().begin(), reply.expectation.hints().end());
    policy->privateAnswer = _privateAnswer;
    pushUpstream(policy);
}

// The reply's part at `index`, to be spoken; the last one carries the choices, UI and what's expected.
std::shared_ptr<transport::TextFrame> DialogProcessor::partOf(const Reply& reply, size_t index) const {
    const auto& segment = reply.segments[index];
    auto text = std::make_shared<transport::TextFrame>();
    text->text = index == 0 ? segment.text : " " + segment.text;   // listeners join the parts as they come
    text->ssml = segment.ssml;
    text->interruptible = segment.interruptible;
    if (segment.bargeInDecision)   // the same order: transport::BargeInDecisionMode
        text->bargeInDecision = static_cast<transport::BargeInDecisionMode>(*segment.bargeInDecision);
    text->voice = segment.voice;
    text->speed = segment.speed;
    text->language = _agent->languages().speaking().code();
    text->isFinal = index + 1 == reply.segments.size();
    text->sourceId = getName();
    text->sensitiveValues = reply.sensitiveValues;
    if (!text->isFinal) return text;
    text->isExpecting = reply.expectsReply;
    for (const auto& choice : reply.choices) text->choices.push_back({choice.label, choice.value});
    if (reply.ui.fields_size() > 0) (void)google::protobuf::util::MessageToJsonString(reply.ui, &text->uiJson);
    text->expectBytes = reply.expectation.SerializeAsString();
    return text;
}

} // namespace flow
} // namespace va
