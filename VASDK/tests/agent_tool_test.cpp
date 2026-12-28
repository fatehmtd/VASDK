// The agent tool's command line: a sweep without values is refused, not run over no settings at all.

#include <VASDK/flow/AgentTool.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

class AgentToolEval : public ::testing::Test {
protected:
    void SetUp() override {
        // One folder per test: ctest runs the cases at the same time
        _directory = std::filesystem::temp_directory_path() /
                     (std::string("vasdk_agent_tool_") + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::create_directories(_directory);
        std::ofstream(_directory / "agent.txtpb") << R"agent(
start_flow: "main"
intents { name: "price" examples: "how much is it" }
flows { name: "main" start_page: "start" pages {
  name: "start"
  routes { intent: "price" steps { say { text: "Ten euros." } } }
} }
)agent";
        std::ofstream(_directory / "set.txtpb") << R"set(cases { text: "how much is it" intent: "price" })set";
    }
    void TearDown() override { std::filesystem::remove_all(_directory); }

    // The exit code of `vasdk_agentc eval agent.txtpb set.txtpb --sweep <sweep>`
    int evaluateWithSweep(const std::string& sweep) {
        std::vector<std::string> arguments{"vasdk_agentc", "eval", (_directory / "agent.txtpb").string(),
                                           (_directory / "set.txtpb").string(), "--sweep", sweep};
        std::vector<char*> pointers;
        for (auto& argument : arguments) pointers.push_back(argument.data());
        return va::flow::runAgentTool(static_cast<int>(pointers.size()), pointers.data());
    }

    std::filesystem::path _directory;
};

TEST_F(AgentToolEval, SweepsTheValuesGiven) {
    EXPECT_EQ(evaluateWithSweep("min_confidence=0.4,0.6"), 0);
}

TEST_F(AgentToolEval, RefusesASweepWithoutValues) {
    EXPECT_EQ(evaluateWithSweep("min_confidence="), 2);
    EXPECT_EQ(evaluateWithSweep("min_confidence"), 2);
}

} // namespace
