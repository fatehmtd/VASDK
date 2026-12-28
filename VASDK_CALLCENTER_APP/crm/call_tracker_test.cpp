// The call's record (--call-log): what counts as completed, and as left mid-task.

#include "CallTracker.h"

#include <gtest/gtest.h>

#include <string>

namespace {

const std::string inForm = R"({"flow": "main", "page": "schedule", "form": {"goal": "schedule_callback"}})";
const std::string outOfForm = R"({"flow": "main", "page": "scheduled"})";
const std::string ended;   // no snapshot once the conversation is over

class CallRecord : public ::testing::Test {
protected:
    void turn(const std::string& page, const std::string& snapshot, const std::string& flow = "main") {
        vasdk::engine::Event event;
        event.mutable_agent_turn()->set_flow(flow);
        event.mutable_agent_turn()->set_page(page);
        tracker.onEvent(event, snapshot);
    }
    void tool(const std::string& result) {
        vasdk::engine::Event event;
        event.mutable_tool_call()->set_result_json(result);
        tracker.onEvent(event, {});
    }
    void agentEnds() {
        vasdk::engine::Event event;
        event.mutable_session_ended();
        tracker.onEvent(event, {});
    }
    void expectRecord(bool completed, bool leftMidTask) {
        const auto record = tracker.record();
        EXPECT_EQ(record["completed"], completed) << record.dump();
        EXPECT_EQ(record["left_mid_task"], leftMidTask) << record.dump();
    }
    callcenter::CallTracker tracker;
};

TEST_F(CallRecord, CompletedOnceTheFormIsDone) {
    turn("schedule", inForm);
    turn("scheduled", outOfForm);
    turn("scheduled", ended);
    agentEnds();
    expectRecord(true, false);
}

TEST_F(CallRecord, AGoodbyeOnAnOpenFormIsNotCompleted) {
    turn("schedule", inForm);
    turn("schedule", ended);
    agentEnds();
    expectRecord(false, true);
    EXPECT_EQ(tracker.record()["goal"], "schedule_callback");
}

TEST_F(CallRecord, CompletedWhenTheFormsToolEndsTheCall) {
    turn("schedule", inForm);
    turn("schedule", ended);
    tool(R"({"reference": "CB-1"})");
    agentEnds();
    expectRecord(true, false);
}

TEST_F(CallRecord, NotCompletedWhenThatToolFails) {
    turn("schedule", inForm);
    turn("schedule", ended);
    tool(R"({"error": "down"})");
    agentEnds();
    expectRecord(false, true);
}

TEST_F(CallRecord, HungUpInTheForm) {
    turn("schedule", inForm);
    expectRecord(false, true);
}

TEST_F(CallRecord, HandedToAPerson) {
    turn("schedule", inForm);
    vasdk::engine::Event event;
    event.mutable_page_changed()->set_to_flow("handoff");
    turn("transfer", ended, "handoff");
    tracker.onEvent(event, {});
    agentEnds();
    expectRecord(false, false);
    EXPECT_EQ(tracker.record()["escalated"], true);
}

} // namespace
