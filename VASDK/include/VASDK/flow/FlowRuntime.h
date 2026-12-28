#pragma once

#include <VASDK/vasdk_export.h>
#include "CompiledAgent.h"
#include "Tools.h"
#include "../llm/Completion.h"
#include "../nlu/EmbeddingNluProvider.h"
#include "../nlu/EntityExtractor.h"
#include "vasdk/flow/page_types.pb.h"
#include "vasdk/flow/snapshot.pb.h"

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <memory>
#include <string>
#include <vector>

namespace va {
namespace flow {

struct PageChange {
    std::string fromFlow, fromPage;   // empty when the conversation starts
    std::string toFlow, toPage;
    std::string reason;               // "start", "restart", "route:<intent>", "goto", "return" (END_FLOW)
};

/** A part of a reply that is spoken differently from the parts around it. */
struct ReplySegment {
    std::string text;
    std::string ssml;              // for a voice that reads SSML; empty: speak text
    bool interruptible = true;     // false: the user can't talk over it
    std::string voice;             // another of the voice provider's voices; empty: its own
    float speed = 0;               // 0: the voice's usual pace; 1.2 faster, 0.8 slower
    // Who decides on speech over it: its Say's barge_in_decision, else its page's; unset: the session's.
    std::optional<vasdk::engine::Backchannel::BargeInDecision> bargeInDecision;
};

/** An answer offered with a question, for the app to show as a button. */
struct ReplyChoice {
    std::string label;
    std::string value;             // what the button sends back as the user's words
};

/** A tool a call_tool step called. */
struct ReplyToolCall {
    std::string name;
    std::string argumentsJson;
    std::string resultJson;        // {"error": "..."} when it failed
    bool ok = false;
};

/** What became of a trigger this turn: fired, delivered from the queue, or expired there. */
struct ReplyTrigger {
    std::string name;
    vasdk::flow::TriggerDecision decision = vasdk::flow::DECISION_UNSET;
    std::string reason;            // why it was dropped, expired or suppressed
};

/** What one turn produced. */
struct Reply {
    std::string text;              // what to say; empty when nothing is said
    std::vector<ReplySegment> segments;   // text in parts, joined with spaces; one part when all are alike
    std::vector<ReplyChoice> choices;     // the question's choices
    google::protobuf::Struct ui;          // what the reply's `ui` gave the app
    bool matched = true;           // false: no route understood the turn; text is the not-understood reply
    std::string intent;            // the matched route's intent
    std::string event;             // no-match, no-input or max-reprompts, when the turn raised one
    bool expectsReply = false;     // the reply asks a question
    vasdk::flow::Expectation expectation;   // what the user is expected to say next; mode NONE when nothing was asked
    std::optional<int> followUpListenMs;    // how long the mic stays open after it, by the agent; unset: the engine's setting
    bool endsSession = false;      // the conversation ended with this reply
    bool givenUp = false;          // the turn was given up while the LLM thought (setInterrupted): say nothing
    bool midChat = false;          // answered mid-chat with the LLM (setLlmHasConversation): the stricter rules applied
    bool toLlm = false;            // a route with target LLM: the session's LLM answers; text is the answer without one
    std::string llmProfile;        // with toLlm: the route's llm_profile, the LLM that answers ("": the config's llm)
    bool cutsIn = false;           // an IMMEDIATE trigger's: said over the reply playing, which is cut off
    std::vector<PageChange> pageChanges;
    std::vector<ReplyToolCall> toolCalls;
    std::vector<ReplyTrigger> triggers;
    // Values to mask wherever this reply or the user's words are shown or logged: those of the
    // sensitive slots and session params, as stored and as said (maskValue).
    std::vector<std::string> sensitiveValues;
};

/**
 * @brief Where one conversation is in an agent, and what each user turn does there.
 *
 * Not thread-safe: one per conversation, used from one thread. Copyable, so a turn can be
 * undone by restoring the copy taken before it.
 *
 * @code
 * va::flow::FlowRuntime conversation(agent);
 * conversation.start().text;               // "Hi, this is Acme Garage. Book, cancel, or hours?"
 * conversation.handleText("book please");  // routes on the start page, enters the next one
 * @endcode
 */
class VASDK_EXPORT FlowRuntime {
    friend class TurnContext;
public:
    explicit FlowRuntime(std::shared_ptr<const CompiledAgent> agent);

    /** Enters the start page and returns its greeting. Also starts over after an end. */
    Reply start();
    /** Words the assistant said that the agent didn't write (the LLM's answer, the app's say()):
     *  in the conversation its own LLM calls are given. */
    void noteSaid(const std::string& text) { remember(llm::MessageRole::ASSISTANT, text); }
    /**
     * Where the conversation is, to pick it up later (a caller who hangs up mid-form and calls
     * back): its flow and page, the form's filled slots and the session params. Sensitive slots and
     * params are left out, so it can be stored. Its flow is empty when not started, or ended.
     */
    vasdk::flow::ConversationSnapshot snapshot() const;
    /**
     * Starts the conversation where a snapshot left it, instead of start(): its session params
     * set, and its page entered with the form's saved slots already filled, so only the rest are
     * asked (and read back). The steps of a "resumed" handler on that page or an envelope run
     * first ("Welcome back."). A snapshot that doesn't fit the agent (a page it no longer has):
     * start(), and `resumed` false.
     */
    Reply resume(const vasdk::flow::ConversationSnapshot& snapshot, bool* resumed = nullptr);
    /**
     * Routes the user's words on the current page: the matched route's steps run, then the
     * conversation moves to its target. Not understood: "Sorry, I can't help with that here." and the
     * page's last question again. On a form page the words answer the form first (Page.form).
     * Before start(), or after the conversation ended, it starts over at the start page without
     * the greeting and routes the words there.
     */
    Reply handleText(const std::string& text);
    /**
     * The user said nothing after a question, for noInputMs(): the no-input handler runs (or
     * max-reprompts after too many misses in a row); without one, the question is asked again.
     */
    Reply handleNoInput();
    /** How long to wait for an answer before handleNoInput(), from the page's settings; 0: never. */
    int noInputMs() const;
    /**
     * The user cut the last reply off before its end. A read-back cut off isn't confirmed by a
     * plain "yes" in the next turn: it's read back again. Any other answer counts as usual.
     */
    void replyInterrupted() { _replyCut = true; }
    /**
     * The user tapped the last reply's choice at `index` (from 0): the same as saying its value.
     * Out of range, nothing happens: the reply is empty and not matched.
     */
    Reply selectChoice(int index);

    /** A form has been read back and waits for a yes. */
    bool awaitsConfirmation() const { return _form && _form->awaitingConfirmation; }
    /** The intent of the route the agent's rules alone would take for `text` now; "" for none.
     *  Nothing happens: no step runs, and no tool, model or LLM is asked. */
    std::string intentByRules(const std::string& text) const;

    bool started() const { return _position.valid(); }
    bool ended() const { return _ended; }
    std::string flowName() const;
    std::string pageName() const;

    /**
     * Sets a declared session param ($session.<name>). A number or boolean given for a STRING
     * param, or a numeric string for a NUMBER one, is converted; false, with `error` set, for an
     * undeclared name or a value that doesn't fit. Values stay for the whole conversation, also
     * after it ends and starts over.
     */
    bool setSessionParam(const std::string& name, const Value& value, std::string* error = nullptr);
    /** A session param's value; null when unset or undeclared. */
    Value sessionParam(const std::string& name) const;
    /**
     * Replaces a dynamic entity's values for this conversation (the times still free today, the
     * caller's cars). False, with `error` set, for an entity that isn't a dynamic list.
     */
    bool setEntityValues(const std::string& name, std::vector<vasdk::nlu::EntityValue> values,
                         std::string* error = nullptr);
    /** What $context.* reads, asked each time a reference needs it (it may change any time). */
    using ContextSource = std::function<google::protobuf::Struct()>;
    void setContextSource(ContextSource source) { _context = std::move(source); }
    /**
     * How call_tool steps call tools; default: a ToolRunner with the agent's tools and no HTTP
     * allowed (an engine's Session sets one from its config's security settings).
     */
    void setToolCaller(ToolCaller caller) { _toolCaller = std::move(caller); }
    /**
     * Called with what the turn has said so far, the filler included, just before a call_tool
     * runs, so the user hears it while waiting; the turn's reply then holds only what comes after.
     * Unset: the filler is part of the reply.
     */
    void setFillerSink(std::function<void(const Reply& sofar)> sink) { _fillerSink = std::move(sink); }
    /**
     * The LLM is asked on a thread of its own, and the turn waits for it. Past fillerAfterMs
     * without an answer, the filler sink is given what the turn has said so far and, for an `llm`
     * step or a generative page, one of its `filler` phrases ("Let me think."). Default 1000 ms.
     */
    void setLlmFillerAfterMs(int fillerAfterMs) { _languageModelFillerAfterMs = fillerAfterMs; }
    /**
     * Whether the turn being answered was given up (the user went on, the conversation stopped):
     * checked while the LLM thinks. Then the turn stops waiting for it, and its reply is marked
     * givenUp. Called on the conversation's thread. Unset: never given up.
     */
    void setInterrupted(std::function<bool()> interrupted) { _interrupted = std::move(interrupted); }
    /**
     * The app fires a trigger, by its app_event name or its own (agent.triggers): its condition,
     * the proactive policy and its delivery decide (Reply::triggers says what became of it). Said
     * now, it's in the reply; queued, it comes at the end of a later turn, or from
     * deliverQueued(). `betweenTurns`: no reply is playing and the user isn't speaking, so an
     * AFTER_TURN trigger needn't wait.
     */
    Reply fireTrigger(const std::string& name, const google::protobuf::Struct& payload = {}, bool betweenTurns = true);
    /** Queued triggers whose moment has come, between turns (a reply has just played): one is delivered, expired ones dropped. */
    Reply deliverQueued();
    /**
     * Fires the schedule triggers whose time has come and the context_change triggers whose
     * condition just changed, as fireTrigger does. Call it now and then (DialogProcessor: every
     * second, when the agent has them). `betweenTurns` as for fireTrigger.
     */
    Reply checkTriggers(bool betweenTurns = true);
    /** When the next schedule trigger is due, for an app that must wake up for it (Android's AlarmManager); none: nullopt. */
    std::optional<std::chrono::system_clock::time_point> nextScheduledTrigger() const;
    /** What the schedules and context conditions have seen, as JSON: save it to keep reminders across restarts. */
    std::string triggerState() const;
    /** Restores triggerState(); false for text it can't read. */
    bool restoreTriggerState(const std::string& json);
    /** The inactivity triggers: name and how long without a user turn before firing it. */
    std::vector<std::pair<std::string, int>> inactivityTriggers() const;
    /** What triggers read as now: their expiry, cooldown, hourly limit and quiet hours. Default: the system clock. */
    using Clock = std::function<std::chrono::system_clock::time_point()>;
    void setClock(Clock clock) { _clock = std::move(clock); }
    /**
     * What understands the user's intents: default, the agent's rules (its examples, fuzzy, with
     * entities and negation). A CascadeNluProvider adds stages: an on-device model, an LLM.
     */
    void setNlu(std::shared_ptr<const nlu::NluProvider> provider) { _understandingProvider = std::move(provider); }
    /** The LLM answered the last turn: an intent takes the next one only when it is enough of the words
     *  ("book a tire repair", not "help" in "I'm hard of hearing, help me out"); rules only, no LLM asked.
     *  So does an entity route's entity ("tire repair", not "tire repair" in a story about last year's).
     *  And a reply that would ask the page's question again ("You're welcome.", "Are you still there?") doesn't. */
    void setLlmHasConversation(bool has) { _languageModelHasConversation = has; }
    /* On a generative page the same holds: the page's LLM has the conversation. */
    /** Mid-chat, the share of the words an intent or an entity route's entity must account for. Default 0.25. */
    void setChatMinShare(float share) { _chatMinShare = share; }
    float chatMinShare() const { return _chatMinShare; }
    /** Answers knowledge questions by meaning with it, instead of by their words. */
    void setEmbeddings(std::shared_ptr<const nlu::EmbeddingNluProvider> embeddings) { _embeddings = std::move(embeddings); }
    /**
     * What finds where entities are said (the engine config's entity_model): with it, a list
     * entity's misspellings and sound-alikes count only inside the words it marks as that entity.
     */
    void setEntityExtractor(std::shared_ptr<const nlu::EntityExtractor> extractor) {
        _entityExtractor = std::move(extractor);
        _spans.reset();
    }
    /** The rules match intents exactly, no misspellings: an intent model (setNlu) understands the rest. */
    void setExactRules(bool exact) { _exactRules = exact; }
    /**
     * The LLM that `llm` steps and generative pages ask, and that reads form answers the slots
     * can't (only values their entity or type reads are kept). It reads the last turns, with
     * sensitive values masked; an answer to a sensitive slot never reaches it. Unset: those
     * steps run their `offline` steps, and generative pages answer as any page does.
     */
    void setLlm(std::shared_ptr<const llm::Completion> completion) { _languageModel = std::move(completion); }
    bool hasLlm() const { return _languageModel != nullptr; }
    /** The engine config's llm_profiles, by name: an `llm` step or a generative page that names a
     *  profile asks that one; an unknown name asks setLlm's, logged. */
    void setLlmProfiles(std::map<std::string, std::shared_ptr<const llm::Completion>> profiles) { _languageModelProfiles = std::move(profiles); }
    /** The current values of the sensitive slots and session params, as stored and as said. */
    std::vector<std::string> sensitiveValues() const;
    /** The value a reference resolves to now ($session.tier, $form.day, $nlu.entities.service, ...). */
    Value lookup(const Path& path) const { return resolve(path, false); }

    /** Pages entered in one turn before it stops (a goto loop). */
    static constexpr int maxTransitions = 8;
    /** Flows entered with "flow:<name>" and not yet ended; deeper, the place to return to isn't kept. */
    static constexpr size_t maxFlowDepth = 8;

private:
    // A trigger waiting for its moment, and one asked about first (ask_first) with the question it interrupted.
    using TimePoint = std::chrono::system_clock::time_point;
    struct QueuedTrigger {
        const vasdk::flow::Trigger* trigger = nullptr;
        google::protobuf::Struct payload;
        TimePoint firedAt;
        std::string dedupe;
    };
    struct Offer {
        QueuedTrigger trigger;
        std::string lastQuestion;
        std::vector<vasdk::flow::Choice> questionChoices;
        vasdk::flow::Expectation expectation;
    };
    struct Outcome {
        std::optional<CompiledAgent::PageRef> jump;
        bool ended = false;
        std::string reason = "goto";
        bool pushFlow = false;   // entering a flow: remember where to return
        bool endFlow = false;    // END_FLOW: return there
        bool halted = false;     // a failed tool: the steps after it and the route's target are skipped
        bool moves() const { return ended || endFlow || halted || jump.has_value(); }
    };
    // The current page's form: its values and where it is in asking for them.
    struct Form {
        Form();
        Form(const Form& other);
        Form& operator=(const Form& other);
        Form(Form&& other) noexcept;
        Form& operator=(Form&& other) noexcept;
        ~Form();
        const vasdk::goal::GoalDefinition* goal = nullptr;
        std::unique_ptr<goal::GoalState> state;
        std::string asking;                 // the slot just asked for
        bool awaitingConfirmation = false;  // the values were read back: yes or no?
        bool awaitingChange = false;        // "no": what to change?
        bool failed = false;                // more answers that didn't fit than max_reprompts
        int reprompts = 0;
    };
    using Texts = google::protobuf::RepeatedPtrField<std::string>;
    using Steps = google::protobuf::RepeatedPtrField<vasdk::flow::Step>;
    using Routes = google::protobuf::RepeatedPtrField<vasdk::flow::Route>;

    Value resolve(const Path& path, bool spoken) const;   // spoken: entity values as replies say them
    bool store(const std::string& key, const Value& value, std::string* error = nullptr);   // logged when error is null
    std::optional<std::string> readSlot(const vasdk::goal::Slot& slot, const std::string& text) const;
    Value resolveUnderstanding(const Path& path, const std::string& field, bool spoken) const;
    Value resolveTrigger(const Path& path, const std::string& field) const;
    Value resolveForm(const Path& path, const std::string& field, bool spoken) const;
    std::optional<std::string> spokenSlotValue(const vasdk::goal::Slot& slot, const Value& value) const;
    Outcome run(const Steps& steps, Reply& reply);
    Outcome runStep(const vasdk::flow::Step& step, Reply& reply);
    void runAsk(const vasdk::flow::Ask& ask, Reply& reply);
    Outcome runSet(const vasdk::flow::Set& set, Reply& reply);
    Outcome runSwitch(const vasdk::flow::Switch& choice, Reply& reply);
    Outcome runLlm(const vasdk::flow::Llm& step, Reply& reply);
    Outcome runCustom(const google::protobuf::Any& custom, Reply& reply);
    Outcome callTool(const vasdk::flow::CallTool& call, Reply& reply);
    ToolResult runTool(const vasdk::flow::CallTool& call, const nlohmann::json& arguments, Reply& reply);
    void sendToFillerSink(Reply& reply);
    // Bounded NUMBERs and ENUMs (SessionParam min, max, step, entity): their bounds now (expressions
    // are read when used), increase and decrease, $bounds, and the events they raise.
    struct NumberBounds {
        std::optional<double> min, max;
        double step = 1;
    };
    NumberBounds numberBounds(const vasdk::flow::SessionParam& param) const;
    std::vector<vasdk::nlu::EntityValue> enumValues(const vasdk::flow::SessionParam& param) const;
    std::optional<size_t> enumIndex(const vasdk::flow::SessionParam& param, const Value& value) const;
    Value boundsValue(const vasdk::flow::SessionParam& param, const Path& path) const;
    const vasdk::flow::SessionParam* sessionParamOf(const std::string& key) const;
    bool fitEnum(const vasdk::flow::SessionParam& param, Value& stored);
    bool fitBounds(const vasdk::flow::SessionParam& param, Value& stored);
    Outcome adjust(const vasdk::flow::Adjust& adjust, bool up, Reply& reply);
    Outcome adjustEnum(const vasdk::flow::SessionParam& param, std::optional<double> by, bool up, Reply& reply);
    Outcome adjustNumber(const vasdk::flow::SessionParam& param, std::optional<double> by, bool up, Reply& reply);
    Outcome raiseAtLimit(const vasdk::flow::SessionParam& param, bool up, const std::string& spokenValue, Reply& reply);
    Outcome refuseOutOfRange(const vasdk::flow::SessionParam& param, Reply& reply);
    Outcome raiseEvent(const char* event, const std::string& defaultText, Reply& reply);
    // What the LLM made of the turn: where it moves, how many form slots it filled, whether it spoke.
    struct LlmTurn {
        Outcome outcome;
        int filled = 0;
        bool said = false;
    };
    // What an `llm` step, a generative page or an unread form answer asks.
    struct LlmQuestion {
        std::string instructions;
        std::string profile;                     // the llm_profiles entry that answers; empty: setLlm's
        const Texts* allowedTargets = nullptr;   // where it may move the conversation
        bool speaks = true;                      // it may say a reply
        const Texts* filler = nullptr;           // said when it's slow
        const void* fillerKey = nullptr;         // whose filler it is, so its texts take turns (pick)
    };
    std::optional<LlmTurn> askLlm(const LlmQuestion& question, Reply& reply);
    std::vector<llm::ConversationMessage> llmMessages(const LlmQuestion& question) const;
    std::string describeSlotForLlm(const vasdk::goal::Slot& slot) const;
    int fillSlotsFromLlm(const nlohmann::json& slots);
    std::optional<std::string> waitForLlm(std::shared_ptr<const llm::Completion> languageModel, std::vector<llm::ConversationMessage> messages,
                                          const Texts* filler, const void* fillerKey, Reply& reply);
    // Runs `work` on a thread of its own while the turn waits; past `fillerAfterMs`, a filler is
    // heard meanwhile. False when the turn was given up first (only when `mayGiveUp`).
    bool waitWhile(std::function<void()> work, const Texts* filler, const void* fillerKey, int fillerAfterMs, bool mayGiveUp,
                   Reply& reply);
    std::shared_ptr<const llm::Completion> completionFor(const std::string& profile) const;
    const vasdk::flow::GenerativeParams* generativePage() const;
    bool privateTurn() const;
    bool chatting() const;   // mid-chat with an LLM: the session's (setLlmHasConversation), or on a generative page
    void remember(llm::MessageRole role, const std::string& text);
    const nlu::NluResult& understanding();
    void listenFor(Reply& reply) const;
    const vasdk::flow::Knowledge* knowledgeAnswering(const std::string& text, float atLeast = 0.6f) const;
    bool answerFromKnowledge(float atLeast, Reply& reply);
    TimePoint now() const;
    bool conversationActive() const { return started() && !_ended; }
    void enterStartQuietly(Reply& reply, const std::string& reason);
    bool quietHours(TimePoint when) const;
    // Why a trigger isn't delivered.
    struct Refusal {
        vasdk::flow::TriggerDecision decision;
        std::string reason;
    };
    std::optional<Refusal> refusalOf(QueuedTrigger& fired);
    bool reachedMostPerHour(TimePoint when);
    void arbitrate(const vasdk::flow::Trigger& trigger, const google::protobuf::Struct& payload, bool betweenTurns, Reply& reply);
    void deliver(const QueuedTrigger& queued, Reply& reply);
    void runTriggerAction(const vasdk::flow::Trigger& trigger, Reply& reply);
    bool deliverDue(Reply& reply);
    bool answerOffer(const std::string& text, Reply& reply);
    std::optional<TimePoint> dueAt(const vasdk::flow::Trigger& trigger, TimePoint since) const;
    const vasdk::flow::Route* matchRoute();
    bool asksFreeText() const;
    const vasdk::flow::Route* sureGlobalRoute() const;
    const vasdk::flow::Route* matchRoute(const Routes& routes, const Texts* intents);
    const vasdk::flow::Route* matchIntentRoute(const Routes& routes, const Texts* intents);
    const vasdk::flow::Route* matchEntityRoute(const Routes& routes);
    bool routeHolds(const vasdk::flow::Route& route);
    Outcome toTarget(const std::string& target, std::string reason) const;
    Outcome takeRoute(const vasdk::flow::Route& route, Reply& reply);
    const vasdk::flow::Handler* findHandler(const std::string& event) const;
    int maxReprompts() const;
    Outcome miss(const std::string& event, Reply& reply);
    Outcome runHandler(const vasdk::flow::Handler& handler, Reply& reply);
    void askAgain(Reply& reply);
    std::optional<CompiledAgent::PageRef> findPage(const std::string& flow, const std::string& page) const;
    void restoreValues(const vasdk::flow::ConversationSnapshot& snapshot);
    void clearConversation();
    void finishOpening(Reply& reply);
    const vasdk::flow::Trigger* openingTrigger();
    void openWith(const vasdk::flow::Trigger& trigger, Reply& reply);
    // A turn: the first of these that can answers it (true, or concluded).
    void takeTurn(const std::string& text, Reply& reply);
    bool answerFromEnvelopes(Reply& reply);
    bool answerFromPageType(Reply& reply);
    bool answerFromSureGlobalRoute(Reply& reply);
    void answerFromRoute(const vasdk::flow::Route& route, Reply& reply);
    void answerUnmatched(Reply& reply);
    bool answerFromLlm(bool form, Reply& reply);
    void conclude(Outcome outcome, Reply& reply);
    Outcome runGuard(const vasdk::flow::Guard& guard, Reply& reply);
    Outcome fromContext(const TurnContext& turn) const;
    Outcome answered(Outcome outcome, Reply& reply);
    void runAfterEnvelopes(Reply& reply);
    // The first guard of `where`'s envelopes, outermost first, whose condition doesn't hold;
    // nullptr when all hold. A guard doesn't apply in the flow it sends the user to.
    const vasdk::flow::Guard* failingGuard(CompiledAgent::PageRef where) const;
    void finish(Reply& reply);
    vasdk::flow::Expectation formExpectation() const;
    std::vector<ReplyChoice> slotChoices(const vasdk::goal::Slot& slot) const;
    const vasdk::goal::Slot* askedSlot() const;
    size_t digitCount(const std::string& text) const;
    std::optional<std::string> readAnswer(const vasdk::goal::Slot& slot, const std::string& text) const;
    void pushFrame();
    void returnFromFlow(Reply& reply);
    void follow(Outcome outcome, Reply& reply);
    std::string say(const vasdk::flow::Say& say, Reply& reply);
    void offerChoices(Reply& reply) const;
    std::string chosenValue(const std::string& text) const;
    std::string render(const std::string& text) const;
    std::string pick(const Texts& texts, const void* key);   // the next of the texts, rendered
    std::string sayOne(const Texts& texts, const void* key, Reply& reply);
    std::string ask(const Texts& texts, const void* key, const std::string& fallback, Reply& reply);
    bool formActive() const;
    bool saysSkip(const std::string& text) const;
    nlohmann::json readList(const vasdk::goal::Slot& slot, const std::string& text) const;
    bool setSlot(const std::string& name, const std::string& value);
    bool fillForm(const std::string& text);
    bool correctReadBack(const std::string& text);
    void answerReadBack(bool yes, const std::string& text);
    bool clearNamedSlot(const std::string& text);
    bool fillAskedSlot(const std::string& text);
    bool fillNamedValues(const std::string& text, bool overwrite);
    bool isUnmistakable(const vasdk::goal::Slot& slot, bool correction) const;
    void askSlot(const vasdk::goal::Slot& slot, Reply& reply);
    void repromptSlot(const vasdk::goal::Slot& slot, Reply& reply);
    Outcome advanceForm(Reply& reply);
    Outcome repromptForm(Reply& reply);
    Outcome conditionRoute(Reply& reply);
    PageChange changeTo(CompiledAgent::PageRef target, std::string reason) const;
    void moveTo(CompiledAgent::PageRef target, std::string reason, Reply& reply);
    Outcome enterPage(CompiledAgent::PageRef page, const std::string& reason, Reply& reply);
    void openForm(bool samePage);
    Outcome enterPageType(Reply& reply);
    void end(Reply& reply);
    bool holds(const std::string& condition) const;
    Value evaluate(const std::string& expression) const;

    /** The replies the engine says itself, in the agent's language. */
    const vasdk::nlu::Replies& replies() const { return _agent->languages().speaking().replies(); }
    std::shared_ptr<const CompiledAgent> _agent;
    CompiledAgent::PageRef _position;
    bool _ended = false;
    google::protobuf::Struct _session;      // declared params, with their defaults
    bool _refusedOutOfRange = false;         // the last setSessionParam refused a value (out_of_range REJECT)
    google::protobuf::Struct _pageLocals;   // cleared on entering a page
    std::string _inputText;                 // the user's words this turn
    std::string _intent;                    // the matched route's intent this turn
    std::optional<EntityMatch> _entity;     // the matched route's entity this turn ($entity)
    DynamicEntityValues _dynamicEntities;
    // The entity values read into slots, as they were found (entity + '\n' + value): how a code
    // entity's value is said and its attributes, which its value alone doesn't give back.
    mutable std::map<std::string, EntityMatch> _slotEntities;
    EntityMatch describeSlotValue(const std::string& entity, const Value& value) const;
    ContextSource _context;
    std::optional<Form> _form;              // set on a page with a form
    std::optional<std::pair<std::string, nlohmann::json>> _resumedSlots;   // resume(): a goal's saved slots, filled when its form opens
    // Where to return to on END_FLOW: the page that entered a flow, as it was.
    struct Frame {
        CompiledAgent::PageRef page;
        std::string lastQuestion;
        std::vector<vasdk::flow::Choice> questionChoices;
        vasdk::flow::Expectation expectation;
        std::optional<Form> form;
        google::protobuf::Struct pageLocals;
        bool reenter = false;   // entered from the start before its page ran: enter it on the way back
    };
    std::vector<Frame> _stack;
    int _misses = 0;                        // no-match and no-input in a row on this page
    std::string _lastQuestion;                              // repeated when an answer isn't understood
    std::vector<vasdk::flow::Choice> _questionChoices;      // its choices
    vasdk::flow::Expectation _expectation;                  // what the last question expects; cleared on entering a page
    std::vector<ReplyChoice> _choices;                      // the last reply's choices, for selectChoice
    bool _replyCut = false;                                 // the last reply was cut off (replyInterrupted)
    std::map<const void*, size_t> _sayCounts;               // which of a Say's (or prompt's) texts comes next
    ToolCaller _toolCaller;                                 // unset until the first call_tool: a ToolRunner
    // Triggers: queued ones, when each was last delivered, deliveries this hour, what $trigger
    // reads, and one asked about first (ask_first), with the question it interrupted.
    std::vector<QueuedTrigger> _queuedTriggers;
    std::map<std::string, TimePoint> _lastDelivered;
    std::deque<TimePoint> _deliveredThisHour;
    std::optional<std::pair<std::string, google::protobuf::Struct>> _trigger;   // $trigger.name, $trigger.payload
    std::optional<Offer> _offer;
    Clock _clock;
    std::map<std::string, TimePoint> _scheduleChecked;   // per schedule trigger: when it last fired, or was first seen
    std::map<std::string, bool> _contextHeld;            // per context_change trigger: whether its condition held
    std::shared_ptr<const nlu::NluProvider> _understandingProvider;
    std::shared_ptr<const nlu::EmbeddingNluProvider> _embeddings;
    std::shared_ptr<const nlu::EntityExtractor> _entityExtractor;
    mutable std::optional<std::pair<std::string, std::vector<nlu::EntitySpan>>> _spans;   // the last text's
    bool _exactRules = false;
    // Where the entity model finds entities in `text`; nullptr without one (every match counts).
    const std::vector<nlu::EntitySpan>* entitySpans(const std::string& text) const;
    std::shared_ptr<const nlu::RuleNluProvider> rules() const { return _exactRules ? _agent->exactRules() : _agent->rules(); }
    bool _languageModelHasConversation = false;
    float _chatMinShare = 0.25f;  // mid-chat, the share of the words an intent or a route's entity must account for
    std::optional<nlu::NluResult> _understood;   // this turn's, worked out when a route first needs it
    std::vector<std::string> _alternatives;      // intents tied for the best route this turn
    std::function<void(const Reply&)> _fillerSink;
    std::function<bool()> _interrupted;
    int _languageModelFillerAfterMs = 1000;
    std::shared_ptr<const llm::Completion> _languageModel;
    std::map<std::string, std::shared_ptr<const llm::Completion>> _languageModelProfiles;   // setLlmProfiles
    std::deque<llm::ConversationMessage> _transcript;   // the last turns, for the LLM
    static constexpr size_t transcriptSize = 12;
};

} // namespace flow
} // namespace va
