#pragma once

#include <VASDK/metrics/CallMetrics.h>
#include "vasdk/engine/events.pb.h"

#include <nlohmann/json.hpp>

#include <mutex>
#include <string>

namespace callcenter {

/**
 * One call's record (call metrics), and where to pick it up when the caller hangs up mid-task.
 * Fed the session's events, on its event thread; read once the call is over.
 */
struct CallTracker {
    std::mutex mutex;
    va::metrics::CallMetrics metrics;
    std::string lastTask;   // the last snapshot taken in a form, outside the handoff; "" once the form is done
    std::string lastFlow, lastPage;
    bool toolAnswered = false;   // a tool did its work in the last turn
    bool agentEnded = false;

    /** `snapshot`: Session::conversationSnapshot() after an agent turn, "" when that turn ended the conversation. */
    void onEvent(const vasdk::engine::Event& event, const std::string& snapshot) {
        std::lock_guard<std::mutex> lock(mutex);
        if (event.has_agent_turn()) onTurn(event.agent_turn(), snapshot);
        if (event.has_tool_call()) {
            const auto result = nlohmann::json::parse(event.tool_call().result_json(), nullptr, false);
            toolAnswered = !(result.is_object() && result.contains("error"));
        }
        if (event.has_page_changed() && event.page_changed().to_flow() == "handoff") metrics.escalated = true;
        if (event.has_session_ended()) {
            agentEnded = true;
            if (toolAnswered) lastTask.clear();   // a form whose last step ends the call
        }
    }

    /** The caller's number, all but its last 4 digits hidden. */
    static std::string masked(const std::string& number) {
        return number.size() <= 4 ? std::string(number.size(), '*') : std::string(number.size() - 4, '*') + number.substr(number.size() - 4);
    }

    /** Completed: the agent ended the call itself, with no form left unfinished. */
    nlohmann::json record() {
        std::lock_guard<std::mutex> lock(mutex);
        metrics.goalCompleted = agentEnded && !metrics.escalated && lastTask.empty();
        return {{"call_id", metrics.callId}, {"ani", masked(metrics.callerANI)}, {"dnis", metrics.calledDNIS},
                {"handle_time_s", metrics.handleTime().count()}, {"completed", metrics.goalCompleted},
                {"escalated", metrics.escalated}, {"resumed", metrics.resumed}, {"intent", metrics.intentClassified},
                {"goal", metrics.goalName}, {"turns", metrics.turnCount}, {"reprompts", metrics.repromptCount},
                {"ended_on", lastFlow + "/" + lastPage}, {"left_mid_task", !metrics.escalated && !lastTask.empty()}};
    }

private:
    void onTurn(const vasdk::engine::AgentTurn& turn, const std::string& snapshot) {
        ++metrics.turnCount;
        if (turn.event() == "no-match" || turn.event() == "no-input" || turn.event() == "max-reprompts") ++metrics.repromptCount;
        if (!turn.intent().empty() && metrics.intentClassified.empty() && turn.intent() != "help")
            metrics.intentClassified = turn.intent();
        lastFlow = turn.flow();
        lastPage = turn.page();
        toolAnswered = false;
        if (turn.flow() == "handoff" || snapshot.empty()) return;   // over: a form still open was left
        if (snapshot.find("\"form\"") != std::string::npos) {
            lastTask = snapshot;
            metrics.goalName = nlohmann::json::parse(snapshot, nullptr, false).value("/form/goal"_json_pointer, std::string());
        } else {
            lastTask.clear();   // out of the form: done with it, or never in one
        }
    }
};

} // namespace callcenter
