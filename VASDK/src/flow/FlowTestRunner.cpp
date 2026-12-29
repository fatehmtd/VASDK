#include "flow/FlowTestRunner.h"

#include "engine/ProtoFileLoader.h"
#include "flow/FlowRuntime.h"

#include <google/protobuf/util/json_util.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace va {
namespace flow {

namespace {
std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
}
std::string quoted(const std::string& text) { return "\"" + text + "\""; }
std::string yesNo(bool value) { return value ? "true" : "false"; }

// "["Yes", "No"]".
template <class Items, class Name>
std::string listed(const Items& items, Name nameOf) {
    std::string text;
    for (const auto& item : items) text += (text.empty() ? "" : ", ") + quoted(nameOf(item));
    return "[" + text + "]";
}

using ToolResults = google::protobuf::Map<std::string, std::string>;
using Clock = std::chrono::system_clock::time_point;

// Session params, entity values and context the case starts with; what doesn't fit is a failure.
void prepare(FlowRuntime& conversation, const vasdk::flow::FlowTestCase& testCase, std::vector<std::string>& failures) {
    std::string error;
    for (const auto& [name, value] : testCase.session().fields())
        if (!conversation.setSessionParam(name, value, &error)) failures.push_back("session: " + error);
    for (const auto& entity : testCase.entities())
        if (!conversation.setEntityValues(entity.name(), {entity.values().begin(), entity.values().end()}, &error))
            failures.push_back("entities: " + error);
    if (testCase.has_context()) conversation.setContextSource([context = testCase.context()] { return context; });
}

// What a turn's tool_results give for a tool: its JSON, or {"error": "..."} for a failed call.
ToolResult mockedResult(const std::string& text) {
    ToolResult result;
    auto value = nlohmann::json::parse(text, nullptr, false);
    if (value.is_discarded()) value = text;
    if (value.is_object() && value.contains("error")) {
        result.error = value["error"].is_string() ? value["error"].get<std::string>() : value["error"].dump();
    } else {
        result.ok = true;
        result.value = std::move(value);
    }
    return result;
}

// The case's start_time (local), or now.
Clock startTime(const std::string& written, std::vector<std::string>& failures) {
    if (written.empty()) return std::chrono::system_clock::now();
    std::tm local{};
    std::istringstream text(written);
    text >> std::get_time(&local, "%Y-%m-%dT%H:%M:%S");
    local.tm_isdst = -1;
    if (!text.fail()) return std::chrono::system_clock::from_time_t(std::mktime(&local));
    failures.push_back("start_time " + quoted(written) + " isn't YYYY-MM-DDTHH:MM:SS");
    return std::chrono::system_clock::now();
}

Reply play(FlowRuntime& conversation, const vasdk::flow::TestTurn& turn) {
    if (!turn.fire_trigger().empty()) return conversation.fireTrigger(turn.fire_trigger(), turn.trigger_payload());
    if (turn.no_input()) return conversation.handleNoInput();
    if (turn.has_choice()) return conversation.selectChoice(turn.choice());
    return turn.user().empty() ? conversation.start() : conversation.handleText(turn.user());
}

std::string describe(const vasdk::flow::TestTurn& turn) {
    if (!turn.fire_trigger().empty()) return "(trigger " + turn.fire_trigger() + ")";
    if (turn.has_choice()) return "(choice " + std::to_string(turn.choice()) + ")";
    return turn.user().empty() ? "(start)" : quoted(turn.user());
}

// "booking.reference" → $session.booking.reference: a field of a STRUCT param.
Path sessionPath(const std::string& name) {
    Path path{"session"};
    for (size_t start = 0, dot; start <= name.size(); start = dot + 1) {
        dot = std::min(name.find('.', start), name.size());
        path.push_back(name.substr(start, dot - start));
    }
    return path;
}

// A slot's value as a case writes it; a composite's as JSON: form { key: "vehicle" value: '{"make":"toyota",...}' }
std::string formText(const Value& value) {
    std::string text = toText(value);
    if (value.kind_case() == Value::kStructValue) (void)google::protobuf::util::MessageToJsonString(value.struct_value(), &text);
    return text;
}

// Checks what a turn did against what the case expects of it; only the fields it sets.
class TurnCheck {
public:
    TurnCheck(const FlowRuntime& conversation, const Reply& reply, std::string where, std::vector<std::string>& failures)
        : _conversation(conversation), _reply(reply), _where(std::move(where)), _failures(failures) {}

    void check(const vasdk::flow::TurnExpectation& expect) {
        checkReply(expect);
        for (const auto& [name, value] : expect.session()) same("$session." + name + " is", quoted(read(sessionPath(name))), quoted(value));
        checkQuestion(expect);
        for (const auto& [name, value] : expect.entities())
            same("$nlu.entities." + name + " is", quoted(read({"nlu", "entities", name})), quoted(value));
        checkActions(expect);
        for (const auto& [name, value] : expect.form()) checkForm(name, value);
    }

private:
    void fail(const std::string& message) { _failures.push_back(_where + ": " + message); }
    // Both as the failure shows them.
    void same(const std::string& what, const std::string& actual, const std::string& expected) {
        if (actual != expected) fail(what + " " + actual + ", expected " + expected);
    }
    std::string read(const Path& path) const { return toText(_conversation.lookup(path)); }

    void checkReply(const vasdk::flow::TurnExpectation& expect);
    // What the reply asks of the user: its event, choices and what it expects next.
    void checkQuestion(const vasdk::flow::TurnExpectation& expect);
    // The trigger's decision, and the tools called.
    void checkActions(const vasdk::flow::TurnExpectation& expect);
    void checkForm(const std::string& name, const std::string& expected);

    const FlowRuntime& _conversation;
    const Reply& _reply;
    std::string _where;   // "turn 2 "book""
    std::vector<std::string>& _failures;
};

void TurnCheck::checkReply(const vasdk::flow::TurnExpectation& expect) {
    if (!expect.page().empty()) same("page is", quoted(_conversation.pageName()), quoted(expect.page()));
    if (!expect.flow().empty()) same("flow is", quoted(_conversation.flowName()), quoted(expect.flow()));
    if (!expect.said().empty()) same("said", quoted(_reply.text), quoted(expect.said()));
    for (const auto& part : expect.said_contains())
        if (lower(_reply.text).find(lower(part)) == std::string::npos)
            fail("said " + quoted(_reply.text) + ", which doesn't contain " + quoted(part));
    if (expect.has_matched()) same("matched is", yesNo(_reply.matched), yesNo(expect.matched()));
    if (expect.has_expects_reply()) same("expects_reply is", yesNo(_reply.expectsReply), yesNo(expect.expects_reply()));
    if (expect.has_llm_profile()) same("llm_profile is", quoted(_reply.llmProfile), quoted(expect.llm_profile()));
    if (expect.has_to_llm()) same("to_llm is", yesNo(_reply.toLlm), yesNo(expect.to_llm()));
    if (expect.has_ends_session()) same("ends_session is", yesNo(_reply.endsSession), yesNo(expect.ends_session()));
}

void TurnCheck::checkQuestion(const vasdk::flow::TurnExpectation& expect) {
    using Expectation = vasdk::flow::Expectation;
    if (!expect.event().empty()) same("event is", quoted(_reply.event), quoted(expect.event()));
    if (!expect.choices().empty())
        same("choices are", listed(_reply.choices, [](const auto& choice) { return choice.label; }),
             listed(expect.choices(), [](const std::string& label) { return label; }));
    const auto& asked = _reply.expectation;
    if (expect.expect_mode() != Expectation::MODE_UNSET)
        same("expects", Expectation::Mode_Name(asked.mode()), Expectation::Mode_Name(expect.expect_mode()));
    if (expect.keyboard() != Expectation::KEYBOARD_UNSET)
        same("keyboard is", Expectation::Keyboard_Name(asked.keyboard()), Expectation::Keyboard_Name(expect.keyboard()));
    if (expect.has_follow_up_listen_ms())
        same("follow_up_listen_ms is", _reply.followUpListenMs ? std::to_string(*_reply.followUpListenMs) : "unset",
             std::to_string(expect.follow_up_listen_ms()));
}

void TurnCheck::checkActions(const vasdk::flow::TurnExpectation& expect) {
    if (expect.trigger_decision() != vasdk::flow::DECISION_UNSET) {
        const auto decision = _reply.triggers.empty() ? vasdk::flow::DECISION_UNSET : _reply.triggers.front().decision;
        same("the trigger was", vasdk::flow::TriggerDecision_Name(decision), vasdk::flow::TriggerDecision_Name(expect.trigger_decision()));
    }
    if (!expect.tools_called().empty())
        same("tools called are", listed(_reply.toolCalls, [](const auto& call) { return call.name; }),
             listed(expect.tools_called(), [](const std::string& name) { return name; }));
}

void TurnCheck::checkForm(const std::string& name, const std::string& expected) {
    const auto value = _conversation.lookup({"form", name});
    const std::string actual = formText(value);
    const bool equal = value.kind_case() == Value::kStructValue   // whatever the order of its fields
                           ? nlohmann::json::parse(actual, nullptr, false) == nlohmann::json::parse(expected, nullptr, false)
                           : actual == expected;
    if (!equal) fail("$form." + name + " is " + quoted(actual) + ", expected " + quoted(expected));
}
} // namespace

FlowTestResult runFlowTest(std::shared_ptr<const CompiledAgent> agent, const vasdk::flow::FlowTestCase& testCase,
                           const FlowTestSetup& setup) {
    FlowTestResult result;
    result.name = testCase.name();
    FlowRuntime conversation(agent);
    if (setup) setup(conversation);
    prepare(conversation, testCase, result.failures);
    // A turn's tool_results stand in for its tools; others run as usual (HTTP ones are refused:
    // a test has no engine config to allow them).
    auto mocks = std::make_shared<ToolResults>();
    conversation.setToolCaller([mocks, runner = ToolRunner::caller(std::make_shared<ToolRunner>(agent))](
                                   const std::string& name, const nlohmann::json& args) {
        const auto mocked = mocks->find(name);
        return mocked == mocks->end() ? runner(name, args) : mockedResult(mocked->second);
    });
    // The clock triggers read, moved on by each turn's after_ms.
    auto clock = std::make_shared<Clock>(startTime(testCase.start_time(), result.failures));
    conversation.setClock([clock] { return *clock; });
    for (int i = 0; i < testCase.turns_size(); ++i) {
        const auto& turn = testCase.turns(i);
        *mocks = turn.tool_results();
        *clock += std::chrono::milliseconds(turn.after_ms());
        const Reply reply = play(conversation, turn);
        TurnCheck(conversation, reply, "turn " + std::to_string(i + 1) + " " + describe(turn), result.failures).check(turn.expect());
    }
    return result;
}

FlowTestResult runFlowTestFile(std::shared_ptr<const CompiledAgent> agent, const std::string& path, const FlowTestSetup& setup) {
    vasdk::flow::FlowTestCase testCase;
    std::string error;
    if (!engine::loadProtoFile(path, testCase, &error)) {
        FlowTestResult result;
        result.name = path;
        result.failures.push_back(error);
        return result;
    }
    auto result = runFlowTest(std::move(agent), testCase, setup);
    if (result.name.empty()) result.name = path;
    return result;
}

} // namespace flow
} // namespace va
