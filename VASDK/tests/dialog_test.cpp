// Scripted pages: an agent is checked when compiled (errors and warnings say where); keyword
// intents match whole phrases, the longest winning; the runtime moves between pages, repeats the
// question when not understood, stops goto loops and starts over after the end; test cases
// report what differs; DialogProcessor greets on the first listen, answers turns, undoes a resumed
// turn and passes unmatched ones to an LLM; a Session with an agent and no LLM answers by text.

#include "engine_test_fakes.h"

#include <VASDK/VAEngine.h>
#include <VASDK/context/ContextProvider.h>
#include <VASDK/engine/ProtoFileLoader.h>
#include <VASDK/flow/CompiledAgent.h>
#include <VASDK/flow/DialogProcessor.h>
#include <VASDK/flow/FlowRuntime.h>
#include <VASDK/flow/FlowTestRunner.h>
#include <VASDK/llm/Completion.h>
#include "vasdk/engine/events.pb.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>

using namespace va;
using namespace std::chrono_literals;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) { ++failures; std::fprintf(stderr, "FAIL %s\n", what); }
}
bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

template <class Message>
Message parse(const std::string& text) {
    Message message;
    std::string error;
    if (!engine::parseProto(text, engine::ProtoFormat::Text, message, &error))
        std::fprintf(stderr, "parse error: %s\n", error.c_str());
    return message;
}

const char* agentDefinition = R"(
  start_flow: "main"
  intents { name: "book"   examples: ["book", "appointment"] }
  intents { name: "cancel" examples: ["cancel", "cancel my appointment"] }
  intents { name: "yes"    examples: ["yes"] }
  intents { name: "again"  examples: ["again"] }
  flows {
    name: "main" start_page: "welcome"
    pages { name: "welcome"
            on_enter { ask { say { text: "Book or cancel?" } } }
            routes { intent: "book" target: "booking" }
            routes { intent: "cancel" steps { say { text: "Cancelled." } } target: "END_SESSION" }
            routes { intent: "again" target: "CURRENT_PAGE" } }
    pages { name: "booking"
            on_enter { say { text: "Booking." } }
            on_enter { goto { target: "confirm" } }
            on_enter { say { text: "never said" } } }
    pages { name: "confirm"
            on_enter { ask { say { text: "Confirm?" } } }
            routes { intent: "yes" steps { say { text: "Done." } } steps { end {} } } }
  }
)";

std::shared_ptr<const flow::CompiledAgent> compile(const std::string& text, std::string* error = nullptr,
                                                   std::vector<std::string>* warnings = nullptr) {
    return flow::CompiledAgent::compile(parse<vasdk::flow::Agent>(text), error, warnings);
}

class Recorder : public pipeline::FrameProcessor {
public:
    std::string getName() const override { return "Recorder"; }
    void processFrame(std::shared_ptr<transport::Frame> frame, pipeline::FlowDirection) override {
        std::lock_guard<std::mutex> lock(mutex);
        if (auto text = std::dynamic_pointer_cast<transport::TextFrame>(frame)) texts.push_back(*text);
        if (frame->getType() == transport::FrameType::USER_TURN) {
            ++turns;
            profiles.push_back(static_cast<const transport::UserTurnFrame&>(*frame).llmProfile);
        }
    }
    std::vector<transport::TextFrame> settled() {
        std::this_thread::sleep_for(50ms);
        std::lock_guard<std::mutex> lock(mutex);
        return texts;
    }
    std::mutex mutex;
    std::vector<transport::TextFrame> texts;
    std::vector<std::string> profiles;   // each passed turn's llmProfile
    int turns = 0;
};

std::shared_ptr<transport::UserTurnFrame> userTurn(const std::string& text, bool replacesPrevious = false) {
    auto turn = std::make_shared<transport::UserTurnFrame>();
    turn->text = text;
    turn->replacesPrevious = replacesPrevious;
    return turn;
}

// An LLM that takes `thinkMs` to answer "You said <the user's last words>.", and counts its calls.
struct SlowLlm : llm::Completion {
    int thinkMs = 1300;
    mutable std::atomic<int> calls{0};
    std::optional<std::string> complete(const std::vector<llm::ConversationMessage>& messages) const override {
        ++calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(thinkMs));
        std::string words;
        for (const auto& message : messages)
            if (message.role == llm::MessageRole::USER) words = message.content;
        return "{\"say\": \"You said " + words + ".\"}";
    }
};

struct EventRecorder {
    std::mutex mutex;
    std::vector<vasdk::engine::Event> events;
    engine::EventListener listener() {
        return [this](const vasdk::engine::Event& event) {
            std::lock_guard<std::mutex> lock(mutex);
            events.push_back(event);
        };
    }
    bool waitFor(const std::function<bool(const vasdk::engine::Event&)>& match) {
        for (int i = 0; i < 150; ++i) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (const auto& event : events) if (match(event)) return true;
            }
            std::this_thread::sleep_for(20ms);
        }
        return false;
    }
};

} // namespace

int main() {
    // Compile checks: every error, with where it is; warnings don't stop it.
    {
        std::string error;
        check(!compile(R"(
            start_flow: "main"
            intents { name: "book" examples: ["book"] }
            flows { name: "main" start_page: "welcome"
                    pages { name: "welcome" routes { intent: "bok" target: "nowhere" } }
                    pages { name: "welcome" } }
        )", &error), "a broken agent doesn't compile");
        check(contains(error, "flow \"main\" page \"welcome\" route 1: unknown intent \"bok\""), "unknown intent, located");
        check(contains(error, "route 1: unknown target \"nowhere\""), "unknown target, located");
        check(contains(error, "flow \"main\" page \"welcome\": is declared twice"), "duplicate page");
        check(!compile(R"(start_flow: "missing")", &error) && contains(error, "start_flow \"missing\""),
              "missing start flow");

        std::vector<std::string> warnings;
        check(compile(R"(
            start_flow: "main"
            intents { name: "book" examples: ["book"] }
            intents { name: "unused" examples: ["x"] }
            flows { name: "main" start_page: "a"
                    pages { name: "a" routes { intent: "book" target: "a" } }
                    pages { name: "orphan" routes { intent: "book" target: "a" } } }
        )", &error, &warnings) != nullptr, "warnings don't stop compiling");
        bool orphan = false, unused = false;
        for (const auto& warning : warnings) {
            orphan |= contains(warning, "page \"orphan\": is never reached");
            unused |= contains(warning, "intent \"unused\": is not used");
        }
        check(orphan && unused, "unreachable page and unused intent warned");
    }

    auto agent = compile(agentDefinition);
    check(agent != nullptr, "the test agent compiles");
    if (!agent) return 1;

    // Keyword intents: whole words, in order; the longest phrase wins between intents.
    {
        check(flow::splitWords("Book an Oil-Change, don't!") ==
                  std::vector<std::string>({"book", "an", "oil", "change", "don't"}), "words split");
        auto scoreOf = [&](const std::string& intent, const std::string& text) {
            nlu::NluRequest request;
            request.text = text;
            request.candidates = {intent};
            const auto understood = agent->rules()->understand(request);
            return understood.intents.empty() ? 0.0f : understood.intents[0].score;
        };
        check(scoreOf("cancel", "please cancel my appointment") == 3 && scoreOf("book", "please cancel my appointment") == 1,
              "longest example scores");
        check(scoreOf("book", "bookkeeping") == 0, "whole words only");
        flow::FlowRuntime conversation(agent);
        conversation.start();
        check(conversation.handleText("cancel my appointment").intent == "cancel", "longest phrase wins over route order");
    }

    // The runtime: greeting, goto (steps after it skipped), not understood, CURRENT_PAGE, end, start over.
    {
        flow::FlowRuntime conversation(agent);
        auto reply = conversation.start();
        check(reply.text == "Book or cancel?" && reply.expectsReply && conversation.pageName() == "welcome", "greeting");
        reply = conversation.handleText("um what");
        check(!reply.matched && reply.text == "Sorry, I can't help with that here. Book or cancel?", "not understood repeats the question");
        reply = conversation.handleText("again");
        check(reply.text == "Book or cancel?" && reply.pageChanges.size() == 1 &&
              reply.pageChanges[0].reason == "route:again", "CURRENT_PAGE enters the page again");
        reply = conversation.handleText("book");
        check(reply.text == "Booking. Confirm?" && conversation.pageName() == "confirm" &&
              reply.pageChanges.size() == 2 && reply.pageChanges[1].reason == "goto", "goto skips the steps after it");
        reply = conversation.handleText("yes");
        check(reply.text == "Done." && reply.endsSession && conversation.ended(), "end step");
        reply = conversation.handleText("book");
        check(conversation.pageName() == "confirm" && !reply.pageChanges.empty() && reply.pageChanges.front().reason == "restart",
              "after the end, the next turn starts over at the start page");

        auto loop = compile(R"(
            start_flow: "main"
            flows { name: "main" start_page: "a"
                    pages { name: "a" on_enter { say { text: "a" } } on_enter { goto { target: "b" } } }
                    pages { name: "b" on_enter { goto { target: "a" } } } }
        )");
        flow::FlowRuntime looping(loop);
        check(looping.start().pageChanges.size() == flow::FlowRuntime::maxTransitions, "a goto loop stops");
    }

    // Conditions and stored values: checked at load, then set/branch/switch, route conditions,
    // page locals, $context and typed session params.
    {
        std::string error;
        check(!compile(R"(
            start_flow: "main"
            session_params { name: "tier" }
            session_params { name: "count" type: NUMBER default { string_value: "x" } }
            intents { name: "go" examples: ["go"] }
            flows { name: "main" start_page: "a"
                    pages { name: "a"
                            on_enter { say { text: "Hi $session.nmae" } }
                            on_enter { set { key: "$input.text" value: "1" } }
                            on_enter { branch { if: "$session.tier = gold" } }
                            routes { condition: "$user.vip" target: "a" } } }
        )", &error), "bad expressions don't compile");
        check(contains(error, "session param \"count\": default doesn't fit its type NUMBER"), "default type checked");
        check(contains(error, "on_enter step 1: $session.nmae: no session param \"nmae\" is declared"), "template reference checked");
        check(contains(error, "step 2: set key \"$input.text\" must be $session.<name>, $page.locals.<name> or $form.<slot>"), "set key checked");
        check(contains(error, "step 3 branch if: \"$session.tier = gold\": column 17: unknown word 'gold'"), "parse error located");
        check(contains(error, "route 1 condition: unknown reference $user.vip"), "unknown root");

        auto stateful = compile(R"agent(
            start_flow: "main"
            session_params { name: "tier"   type: STRING default { string_value: "standard" } }
            session_params { name: "visits" type: NUMBER default { number_value: 0 } }
            intents { name: "go" examples: ["go"] }
            intents { name: "any" examples: ["any"] }
            flows { name: "main" start_page: "a"
                    pages { name: "a"
                            on_enter { set { key: "$session.visits" value: "$session.visits" } }
                            on_enter { set { key: "$page.locals.note" value: "'local'" } }
                            on_enter { switch { on: "$session.tier"
                                                cases { value: "gold" steps { say { text: "Gold." } } }
                                                default { say { text: "Hello, $session.tier." } } } }
                            routes { intent: "go" condition: "$context.open = true" steps { say { text: "Open: $page.locals.note." } } target: "b" }
                            routes { intent: "go" steps { say { text: "Closed." } } }
                            routes { condition: "$input.text : 'gold'" steps { set { key: "$session.tier" value: "'gold'" } } target: "CURRENT_PAGE" } }
                    pages { name: "b"
                            on_enter { branch { if: "exists($page.locals.note)" then { say { text: "kept" } } else { say { text: "Locals cleared." } } } }
                            on_enter { branch { if: "$nlu.intent = 'go'" then { goto { target: "a" } } } }
                            on_enter { say { text: "never said" } } } }
        )agent", &error);
        check(stateful != nullptr, "the stateful agent compiles");
        if (stateful) {
            flow::FlowRuntime conversation(stateful);
            bool open = false;
            conversation.setContextSource([&open] {
                google::protobuf::Struct context;
                (*context.mutable_fields())["open"] = flow::boolValue(open);
                return context;
            });
            check(conversation.start().text == "Hello, standard.", "switch default with a template");
            check(conversation.handleText("go").text == "Closed.", "a route whose condition fails is skipped");
            open = true;
            auto reply = conversation.handleText("go");
            check(reply.text == "Open: local. Locals cleared. Hello, standard." && conversation.pageName() == "a",
                  "condition from $context; locals cleared on a new page; branch with a goto");
            reply = conversation.handleText("make me gold please");
            check(!reply.intent.size() && reply.text == "Gold." && flow::toText(conversation.sessionParam("tier")) == "gold",
                  "a condition-only route when no intent matched, and set");
            check(!conversation.setSessionParam("visits", flow::stringValue("many"), &error) &&
                      contains(error, "doesn't fit session param \"visits\" (NUMBER)"), "a wrong type is refused");
            check(conversation.setSessionParam("visits", flow::stringValue("3")) &&
                      conversation.sessionParam("visits").number_value() == 3, "a numeric string fits NUMBER");
            check(!conversation.setSessionParam("nope", flow::stringValue("x"), &error), "undeclared params are refused");
        }
    }

    // Test cases report what differs.
    {
        auto result = flow::runFlowTest(agent, parse<vasdk::flow::FlowTestCase>(R"(
            name: "mismatch"
            turns { expect { page: "welcome" said_contains: "book" } }
            turns { user: "book" expect { page: "welcome" ends_session: true } }
        )"));
        check(result.failures.size() == 2 &&
                  contains(result.failures[0], "turn 2 \"book\": page is \"confirm\", expected \"welcome\"") &&
                  contains(result.failures[1], "ends_session is false"), "failures say what and where");
    }

    // DialogProcessor: greets on the first IDLE → LISTENING, answers turns, undoes a resumed one.
    {
        auto dialog = std::make_shared<flow::DialogProcessor>(agent);
        auto recorder = std::make_shared<Recorder>();
        std::vector<std::string> pages;
        dialog->setReplyObserver([&pages](const flow::Reply& reply, const flow::FlowRuntime&) {
            for (const auto& change : reply.pageChanges) pages.push_back(change.toPage);
        });
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        auto listening = std::make_shared<transport::AgentStateFrame>();
        listening->previousState = transport::AgentState::IDLE;
        listening->currentState = transport::AgentState::LISTENING;
        dialog->processFrame(listening, pipeline::FlowDirection::DOWNSTREAM);
        dialog->processFrame(listening, pipeline::FlowDirection::DOWNSTREAM);   // greets once
        dialog->processFrame(userTurn("book"), pipeline::FlowDirection::DOWNSTREAM);
        dialog->processFrame(userTurn("book cancel my appointment", true), pipeline::FlowDirection::DOWNSTREAM);
        const auto texts = recorder->settled();
        check(texts.size() == 3 && texts[0].text == "Book or cancel?" && texts[0].isExpecting, "greeting spoken once");
        check(texts.size() == 3 && texts[1].text == "Booking. Confirm?", "turn answered");
        check(texts.size() == 3 && texts[2].text == "Cancelled.", "resumed turn routed from where the first began");
        check(pages == std::vector<std::string>({"welcome", "booking", "confirm"}), "observer sees page changes");
        check(recorder->turns == 0, "answered turns don't go on");
        dialog->stop();
        recorder->stop();
    }
    // The cancel overtook the replaced turn's handling: that turn's reply goes unsaid, and the
    // replacing turn's reply carries its turn id.
    {
        auto dialog = std::make_shared<flow::DialogProcessor>(agent);
        auto recorder = std::make_shared<Recorder>();
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        auto listening = std::make_shared<transport::AgentStateFrame>();
        listening->previousState = transport::AgentState::IDLE;
        listening->currentState = transport::AgentState::LISTENING;
        dialog->processFrame(listening, pipeline::FlowDirection::DOWNSTREAM);
        auto replaced = std::make_shared<transport::TurnReplacedFrame>();
        replaced->turnId = 3;
        dialog->processFrame(replaced, pipeline::FlowDirection::DOWNSTREAM);
        auto stale = userTurn("book");
        stale->turnId = 3;
        dialog->processFrame(stale, pipeline::FlowDirection::DOWNSTREAM);
        auto merged = userTurn("book cancel my appointment", true);
        merged->turnId = 4;
        dialog->processFrame(merged, pipeline::FlowDirection::DOWNSTREAM);
        const auto texts = recorder->settled();
        check(texts.size() == 2 && texts[1].text == "Cancelled.", "[replaced] the replaced turn's reply is dropped");
        check(texts.size() == 2 && texts[0].turnId == 0 && texts[1].turnId == 4, "[replaced] replies carry their turn id");
        dialog->stop();
        recorder->stop();
    }
    {
        // No-input: silence once a question has played raises no-input; speech cancels the wait.
        auto silentAgent = compile(R"agent(
            start_flow: "main"
            envelopes: ["standard"]
            envelope_defs { name: "standard" handlers { event: "no-input" steps { say { text: "Still there?" } } }
                            settings { no_input_ms: 150 } }
            flows { name: "main" start_page: "welcome"
                    pages { name: "welcome" on_enter { ask { say { text: "How can I help?" } } } } }
        )agent");
        check(silentAgent != nullptr, "the no-input agent compiles");
        auto dialog = std::make_shared<flow::DialogProcessor>(silentAgent);
        auto recorder = std::make_shared<Recorder>();
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        auto state = [&](transport::AgentState previous, transport::AgentState current, transport::AgentStateTransition why) {
            auto frame = std::make_shared<transport::AgentStateFrame>();
            frame->previousState = previous;
            frame->currentState = current;
            frame->transition = why;
            dialog->processFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
        };
        using transport::AgentState;
        using transport::AgentStateTransition;
        state(AgentState::IDLE, AgentState::LISTENING, AgentStateTransition::PIPELINE_START);   // greets
        recorder->settled();   // the greeting is spoken before it can finish playing
        state(AgentState::SPEAKING, AgentState::LISTENING, AgentStateTransition::SYNTHESIS_COMPLETED);
        std::this_thread::sleep_for(300ms);
        auto texts = recorder->settled();
        check(texts.size() == 2 && texts[1].text == "Still there? How can I help?" && texts[1].isExpecting,
              "silence after the question played: no-input");
        state(AgentState::SPEAKING, AgentState::LISTENING, AgentStateTransition::SYNTHESIS_COMPLETED);
        state(AgentState::LISTENING, AgentState::LISTENING, AgentStateTransition::USER_STARTED_SPEAKING);
        std::this_thread::sleep_for(300ms);
        check(recorder->settled().size() == 2, "the user starting to speak cancels it");
        dialog->stop();
        recorder->stop();
    }
    {
        // Nobody connected yet (a browser peer, a call): the greeting waits for them; when they
        // leave, the next one gets a new conversation and its own greeting.
        auto dialog = std::make_shared<flow::DialogProcessor>(agent);
        auto recorder = std::make_shared<Recorder>();
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        dialog->setConnected(false);
        std::this_thread::sleep_for(30ms);   // setConnected is handled on the dialog's thread
        auto listening = std::make_shared<transport::AgentStateFrame>();
        listening->previousState = transport::AgentState::IDLE;
        listening->currentState = transport::AgentState::LISTENING;
        dialog->processFrame(listening, pipeline::FlowDirection::DOWNSTREAM);
        check(recorder->settled().empty(), "no greeting while nobody is connected");
        dialog->setConnected(true);
        check(recorder->settled().size() == 1, "greeting when someone connects");
        dialog->processFrame(userTurn("book"), pipeline::FlowDirection::DOWNSTREAM);
        dialog->setConnected(false);
        dialog->setConnected(true);
        const auto texts = recorder->settled();
        check(texts.size() == 3 && texts[2].text == "Book or cancel?", "the next caller starts over with a greeting");
        dialog->stop();
        recorder->stop();
    }
    {
        auto dialog = std::make_shared<flow::DialogProcessor>(agent);
        auto recorder = std::make_shared<Recorder>();
        dialog->setPassUnmatchedTurns(true);
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        dialog->processFrame(userTurn("what's the weather"), pipeline::FlowDirection::DOWNSTREAM);
        check(recorder->settled().empty() && recorder->turns == 1, "with an LLM, a turn not understood goes on to it");
        dialog->stop();
        recorder->stop();
    }
    // A form read back waits for a yes: other words don't go to the LLM, which would say it's done.
    {
        auto form = compile(R"(
          start_flow: "main"
          intents { name: "book" examples: ["book"] }
          goals { name: "booking" require_confirmation: true confirm: "Book it for $form.day?"
                  slots { name: "day" values: ["monday", "tuesday"] type: ENUM prompt: "Which day?" } }
          flows { name: "main" start_page: "welcome"
            pages { name: "welcome" routes { intent: "book" target: "booking" } }
            pages { name: "booking" form { goal: "booking" }
                    routes { condition: "$form.confirmed" steps { say { text: "Booked." } } } } }
        )");
        check(form != nullptr, "the form agent compiles");
        auto dialog = std::make_shared<flow::DialogProcessor>(form);
        auto recorder = std::make_shared<Recorder>();
        dialog->setPassUnmatchedTurns(true);
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        for (const char* words : {"book", "monday", "oh the name is solid snake", "yes"})
            dialog->processFrame(userTurn(words), pipeline::FlowDirection::DOWNSTREAM);
        const auto texts = recorder->settled();
        check(recorder->turns == 0, "[confirm] nothing goes to the LLM at a read-back");
        check(texts.size() == 4 && contains(texts[1].text, "Book it for monday?") && contains(texts[2].text, "Book it for monday?") &&
                  texts[3].text == "Booked.", "[confirm] the question is asked again, and a yes still counts");
        dialog->stop();
        recorder->stop();
    }
    // Resumed with another request, when the whole would only get the same answer again.
    {
        auto helpful = compile(R"(
          start_flow: "main"
          intents { name: "help" examples: ["what can you do"] }
          intents { name: "repair" examples: ["repair"] }
          flows { name: "main" start_page: "welcome"
            pages { name: "welcome" routes { intent: "help" steps { say { text: "Repairs." } } }
                                    routes { intent: "repair" steps { say { text: "Which car?" } } } } }
        )");
        auto dialog = std::make_shared<flow::DialogProcessor>(helpful);
        auto recorder = std::make_shared<Recorder>();
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        dialog->processFrame(userTurn("what can you do for me"), pipeline::FlowDirection::DOWNSTREAM);
        dialog->processFrame(userTurn("what can you do for me today", true), pipeline::FlowDirection::DOWNSTREAM);
        dialog->processFrame(userTurn("what can you do for me today let's do a repair please", true), pipeline::FlowDirection::DOWNSTREAM);
        const auto texts = recorder->settled();
        check(texts.size() == 3 && texts[1].text == "Repairs." && texts[2].text == "Which car?",
              "[resumed] more of the same is answered whole, another request on its own");
        dialog->stop();
        recorder->stop();
    }
    // Turns the LLM takes aren't the agent's misses: no max-reprompts handoff behind the LLM's back.
    {
        auto patient = compile(R"(
          start_flow: "main"
          intents { name: "book" examples: ["book"] }
          flows { name: "main" start_page: "welcome"
            pages { name: "welcome" routes { intent: "book" steps { say { text: "Booking." } } }
                    handlers { event: "max-reprompts" steps { say { text: "Transferring." } } target: "transfer" } }
            pages { name: "transfer" on_enter { ask { say { text: "Hold on." } } } } }
        )");
        auto dialog = std::make_shared<flow::DialogProcessor>(patient);
        auto recorder = std::make_shared<Recorder>();
        dialog->setPassUnmatchedTurns(true);
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        for (const char* words : {"what's the weather", "in tokyo", "and in kyoto", "and osaka", "can you book that trip for me please"})
            dialog->processFrame(userTurn(words), pipeline::FlowDirection::DOWNSTREAM);
        dialog->processFrame(userTurn("book"), pipeline::FlowDirection::DOWNSTREAM);
        const auto texts = recorder->settled();
        check(recorder->turns == 5 && texts.size() == 1 && texts[0].text == "Booking.",
              "five turns to the LLM (\"book\" in a sentence to it stays with it), then \"book\" brings the agent back");
        dialog->stop();
        recorder->stop();
    }

    // Envelopes compete: the best match wins, not the first envelope with any. "stop navigation" is
    // the navigation's though music's envelope comes first and its "stop" is in the words; on a tie
    // the first envelope's.
    {
        auto competing = compile(R"(
          start_flow: "main"
          intents { name: "pause" examples: ["stop", "pause"] }
          intents { name: "stop_navigation" examples: ["stop navigation", "stop the directions"] }
          intents { name: "help" examples: ["help"] }
          envelopes: ["music", "navigation"]
          envelope_defs { name: "music" routes { intent: "pause" steps { say { text: "Paused." } } }
                                        routes { intent: "help" steps { say { text: "Music help." } } } }
          envelope_defs { name: "navigation" routes { intent: "stop_navigation" steps { say { text: "Directions off." } } }
                                             routes { intent: "help" steps { say { text: "Navigation help." } } } }
          flows { name: "main" start_page: "welcome"
            pages { name: "welcome" } }
        )");
        flow::FlowRuntime conversation(competing);
        conversation.start();
        check(conversation.handleText("stop navigation").text == "Directions off.", "the longer match, in the later envelope");
        check(conversation.handleText("stop").text == "Paused.", "the only match");
        check(conversation.handleText("help").text == "Music help.", "a tie: the first envelope's");
    }

    // A route with target LLM: the agent understood the words, and hands them to the LLM. With one, the
    // turn goes on to it and the route's steps aren't said; without one, they're the answer. The
    // conversation stays on the page either way.
    {
        auto handing = compile(R"(
          start_flow: "main"
          intents { name: "story" examples: ["tell me a story"] }
          intents { name: "book" examples: ["book"] }
          flows { name: "main" start_page: "welcome"
            pages { name: "welcome"
                    routes { intent: "story" steps { say { text: "Stories need the internet." } } target: "LLM" }
                    routes { intent: "book" steps { say { text: "Booking." } } } } }
        )");
        flow::FlowRuntime offline(handing);
        offline.start();
        const auto reply = offline.handleText("tell me a story");
        check(reply.toLlm && reply.matched && reply.text == "Stories need the internet." && offline.pageName() == "welcome",
              ("without an LLM, the route's steps answer: " + reply.text).c_str());

        auto dialog = std::make_shared<flow::DialogProcessor>(handing);
        auto recorder = std::make_shared<Recorder>();
        dialog->setPassUnmatchedTurns(true);
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        dialog->processFrame(userTurn("tell me a story"), pipeline::FlowDirection::DOWNSTREAM);
        check(recorder->settled().empty() && recorder->turns == 1, "with an LLM, the turn goes on to it, and nothing is said here");
        dialog->processFrame(userTurn("book"), pipeline::FlowDirection::DOWNSTREAM);
        const auto texts = recorder->settled();
        check(texts.size() == 1 && texts[0].text == "Booking.", "and the agent's own routes still answer");
        dialog->stop();
        recorder->stop();
    }

    // A route's llm_profile goes with the turn to the LLM, and stays with the turns nothing understood
    // (a quiz's answers) until a route answers one.
    {
        auto tiers = compile(R"(
          start_flow: "main"
          intents { name: "trivia" examples: ["quiz me"] }
          intents { name: "joke" examples: ["tell me a joke"] }
          intents { name: "book" examples: ["book"] }
          flows { name: "main" start_page: "welcome"
            pages { name: "welcome"
                    routes { intent: "trivia" target: "LLM" llm_profile: "smart" }
                    routes { intent: "joke" target: "LLM" }
                    routes { intent: "book" steps { say { text: "Booking." } } } } }
        )");
        auto dialog = std::make_shared<flow::DialogProcessor>(tiers);
        auto recorder = std::make_shared<Recorder>();
        dialog->setPassUnmatchedTurns(true);
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        for (const char* words : {"quiz me", "Paris", "Jupiter", "book", "what's the weather", "quiz me", "tell me a joke", "ha ha"})
            dialog->processFrame(userTurn(words), pipeline::FlowDirection::DOWNSTREAM);
        recorder->settled();
        const std::vector<std::string> expected{"smart", "smart", "smart", "", "smart", "", ""};
        check(recorder->profiles == expected,
              "the quiz's profile answers its answers; a route the agent answers ends it; a route without one is the default's");
        dialog->stop();
        recorder->stop();
    }

    // A session with an agent and no LLM: greets at start (always on), answers typed text, reports pages.
    {
        EventRecorder events;   // outlives the engine, whose event thread calls it
        auto tts = std::make_shared<fakes::FakeTts>();
        VAEngine::Options options;
        options.transport = std::make_shared<fakes::FakeTransport>();
        options.agent = agent;
        std::string error;
        auto engine = VAEngine::create(vasdk::engine::EngineConfig{}, fakes::makeRegistry(tts), options, &error);
        if (!engine) { std::fprintf(stderr, "  %s\n", error.c_str()); return 1; }
        engine->addListener(events.listener());
        check(contains(engine->describe(), "TurnAssembler → UserTextInput → Dialog → SpeechInput"),
              "dialog sits after turn assembly, with no LLM after it");
        check(engine->start(&error), "engine with an agent starts");
        check(events.waitFor([](const auto& event) {
            return event.has_agent_reply() && event.agent_reply().text() == "Book or cancel?";
        }), "greeting spoken at start");
        engine->injectUserText("cancel");
        check(events.waitFor([](const auto& event) {
            return event.has_agent_reply() && event.agent_reply().text() == "Cancelled.";
        }), "typed text answered by the agent");
        check(events.waitFor([](const auto& event) {
            return event.has_session_ended() && event.session_ended().page() == "welcome";
        }), "session_ended reported");
        check(events.waitFor([](const auto& event) {
            return event.has_page_changed() && event.page_changed().to_page() == "welcome" &&
                   event.page_changed().reason() == "start";
        }), "page_changed reported");
        engine->stop();
    }

    // A session's app data: $context from a ContextProvider, $session from setSessionParam.
    {
        auto valuesAgent = compile(R"(
            start_flow: "main"
            session_params { name: "tier" type: STRING default { string_value: "standard" } }
            intents { name: "status" examples: ["status"] }
            flows { name: "main" start_page: "a"
                    pages { name: "a"
                            on_enter { say { text: "Hi." } }
                            routes { intent: "status" steps { say { text: "$session.tier, battery $context.system.battery." } } } } }
        )");
        EventRecorder events;
        auto context = std::make_shared<va::context::ContextProvider>();
        context->setValue("system", nlohmann::json{{"battery", 15}});
        VAEngine::Options options;
        options.transport = std::make_shared<fakes::FakeTransport>();
        options.agent = valuesAgent;
        options.context = context;
        std::string error;
        auto engine = VAEngine::create(vasdk::engine::EngineConfig{}, fakes::makeRegistry(std::make_shared<fakes::FakeTts>()),
                                       options, &error);
        if (!engine) { std::fprintf(stderr, "  %s\n", error.c_str()); return 1; }
        engine->addListener(events.listener());
        check(engine->start(&error), "engine with app data starts");
        engine->setSessionParam("tier", flow::stringValue("gold"));
        engine->injectUserText("status");
        check(events.waitFor([](const auto& event) {
            return event.has_agent_reply() && event.agent_reply().text() == "gold, battery 15.";
        }), "the reply reads the app's session param and context");
        engine->stop();
    }

    {
        // Triggers in a pipeline: one fired while a reply plays waits for it to end; silence after
        // a reply fires the inactivity trigger.
        auto triggerAgent = compile(R"agent(
            start_flow: "main"
            triggers { name: "car_ready" source { app_event {} } action { say { text: "Your car is ready." } } }
            triggers { name: "nudge" source { inactivity { after_ms: 150 } } action { say { text: "Still there?" } } }
            flows { name: "main" start_page: "welcome"
                    pages { name: "welcome" on_enter { ask { say { text: "How can I help?" } } } } }
        )agent");
        check(triggerAgent != nullptr, "the trigger agent compiles");
        auto dialog = std::make_shared<flow::DialogProcessor>(triggerAgent);
        auto recorder = std::make_shared<Recorder>();
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        auto state = [&](transport::AgentState previous, transport::AgentState current, transport::AgentStateTransition why) {
            auto frame = std::make_shared<transport::AgentStateFrame>();
            frame->previousState = previous;
            frame->currentState = current;
            frame->transition = why;
            dialog->processFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
        };
        using transport::AgentState;
        using transport::AgentStateTransition;
        state(AgentState::IDLE, AgentState::LISTENING, AgentStateTransition::PIPELINE_START);   // greets
        recorder->settled();
        state(AgentState::LISTENING, AgentState::SPEAKING, AgentStateTransition::SYNTHESIS_STARTED);
        dialog->fireTrigger("car_ready");
        check(recorder->settled().size() == 1, "fired while the greeting plays: it waits");
        state(AgentState::SPEAKING, AgentState::LISTENING, AgentStateTransition::SYNTHESIS_COMPLETED);
        auto texts = recorder->settled();
        check(texts.size() == 2 && texts[1].text == "Your car is ready. How can I help?", "said once the greeting has played");
        state(AgentState::SPEAKING, AgentState::LISTENING, AgentStateTransition::SYNTHESIS_COMPLETED);
        std::this_thread::sleep_for(300ms);
        texts = recorder->settled();
        check(texts.size() == 3 && texts[2].text == "Still there? How can I help?", "silence after a reply: the inactivity trigger");
        dialog->stop();
        recorder->stop();
    }
    {
        // IMMEDIATE: the reply playing is cut off (the interrupter, as the cancel button), and the
        // trigger is said once the interrupt resolves, not after the reply would have ended.
        auto alarmAgent = compile(R"agent(
            start_flow: "main"
            triggers { name: "alarm" source { app_event {} } action { say { text: "Smoke alarm!" } }
                       delivery { interrupt: IMMEDIATE priority: CRITICAL } }
            flows { name: "main" start_page: "welcome"
                    pages { name: "welcome" on_enter { ask { say { text: "How can I help?" } } } } }
        )agent");
        auto dialog = std::make_shared<flow::DialogProcessor>(alarmAgent);
        auto recorder = std::make_shared<Recorder>();
        std::atomic<int> interrupts{0};
        dialog->setInterrupter([&] { ++interrupts; });
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        auto state = [&](transport::AgentState previous, transport::AgentState current, transport::AgentStateTransition why) {
            auto frame = std::make_shared<transport::AgentStateFrame>();
            frame->previousState = previous;
            frame->currentState = current;
            frame->transition = why;
            dialog->processFrame(frame, pipeline::FlowDirection::DOWNSTREAM);
        };
        using transport::AgentState;
        using transport::AgentStateTransition;
        state(AgentState::IDLE, AgentState::LISTENING, AgentStateTransition::PIPELINE_START);
        recorder->settled();
        state(AgentState::LISTENING, AgentState::SPEAKING, AgentStateTransition::SYNTHESIS_STARTED);
        dialog->fireTrigger("alarm");
        check(recorder->settled().size() == 1 && interrupts == 1, "an immediate trigger cuts off the reply playing");
        state(AgentState::SPEAKING, AgentState::INTERRUPTED, AgentStateTransition::BARGE_IN_INTERRUPT);
        check(recorder->settled().size() == 1, "and waits for the interrupt to resolve");
        state(AgentState::INTERRUPTED, AgentState::LISTENING, AgentStateTransition::INTERRUPT_RESOLVED);
        auto texts = recorder->settled();
        check(texts.size() == 2 && texts[1].text == "Smoke alarm! How can I help?",
              "said as soon as it's cut off, the question again after it");
        // Between turns, nothing to cut off: said at once.
        state(AgentState::LISTENING, AgentState::SPEAKING, AgentStateTransition::SYNTHESIS_STARTED);
        state(AgentState::SPEAKING, AgentState::LISTENING, AgentStateTransition::SYNTHESIS_COMPLETED);
        dialog->fireTrigger("alarm");
        check(recorder->settled().size() == 3 && interrupts == 1, "nothing playing: said at once, nothing cut off");
        dialog->stop();
        recorder->stop();
    }
    // An LLM that takes a while: its filler is heard after a second; a resumed turn gives up the
    // one still waiting (its reply is never spoken), and stop() doesn't wait for it either.
    {
        auto chat = compile(R"(
          start_flow: "main"
          flows { name: "main" start_page: "chat"
            pages { name: "chat" type: "generative"
              params { [type.googleapis.com/vasdk.flow.GenerativeParams] { instructions: "Chat." filler: ["Let me think."] } }
              on_enter { ask { say { text: "Hi." } } } } })");
        check(chat != nullptr, "the chat agent compiles");
        auto llm = std::make_shared<SlowLlm>();
        auto dialog = std::make_shared<flow::DialogProcessor>(chat);
        dialog->setLlm(llm);
        auto recorder = std::make_shared<Recorder>();
        dialog->setDownstream(recorder);
        recorder->initialize();
        recorder->start();
        dialog->initialize();
        dialog->start();
        auto listening = std::make_shared<transport::AgentStateFrame>();
        listening->previousState = transport::AgentState::IDLE;
        listening->currentState = transport::AgentState::LISTENING;
        dialog->processFrame(listening, pipeline::FlowDirection::DOWNSTREAM);
        dialog->processFrame(userTurn("tell me a joke"), pipeline::FlowDirection::DOWNSTREAM);
        std::this_thread::sleep_for(150ms);
        dialog->processFrame(userTurn("tell me a joke about cars", true), pipeline::FlowDirection::DOWNSTREAM);
        std::vector<transport::TextFrame> texts;
        for (int i = 0; i < 60 && texts.size() < 3; ++i) texts = recorder->settled();
        std::vector<std::string> said;
        for (const auto& text : texts) said.push_back(text.text);
        check(said == std::vector<std::string>({"Hi.", "Let me think.", "You said tell me a joke about cars."}),
              "the filler while it thinks, then only the resumed turn's answer");
        check(llm->calls == 2, "both turns asked it");
        dialog->processFrame(userTurn("and another"), pipeline::FlowDirection::DOWNSTREAM);
        std::this_thread::sleep_for(100ms);
        const auto stopping = std::chrono::steady_clock::now();
        dialog->stop();
        check(std::chrono::steady_clock::now() - stopping < 500ms, "stop() doesn't wait for the LLM");
        recorder->stop();
        std::this_thread::sleep_for(1300ms);   // the abandoned request ends before the LLM goes away
    }
    if (failures == 0) std::printf("dialog_test: all passed\n");
    return failures == 0 ? 0 : 1;
}
