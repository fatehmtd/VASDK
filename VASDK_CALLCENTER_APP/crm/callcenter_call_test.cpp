// A whole call by voice, with the app's own config (config/engine.txtpb): Silero, Cohere Transcribe,
// NeuTTS, LocalVQE and an LLM on llama.cpp, through the transport the app uses, in a simulated room
// (SpokenConversation.h). Skipped when a model isn't in the models folder.

#include "CallCenterTools.h"
#include "ProviderCatalog/ProviderCatalog.h"

#include <VASDK/LocalTransport.h>
#include <VASDK/engine/ProtoFileLoader.h>
#include <VASDK/engine/Runtime.h>
#include <VASDK/flow/CompiledAgent.h>
#include <VASDK/flow/Expression.h>
#include "vasdk/providers/options.pb.h"

#include "SpokenConversation.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

using namespace std::chrono_literals;

namespace {

class CallCenterCall : public va::test::SpokenConversation {
protected:
    void SetUp() override {
        const auto models = va::test::modelsDirectory();
        if (models.empty()) GTEST_SKIP() << "no models folder given (--vasdk-models-dir)";
        for (const char* needed : {"silero_vad.onnx", "cohere_transcribe/mmproj-cohere-transcribe-2.0-nano-Q8_0.gguf",
                                   "neutts_mini/neutts-backbone-q8_0.gguf", "localvqe.gguf", "LFM2.5-1.2B-Instruct-Q4_K_M.gguf"})
            VA_REQUIRE_FILE(models / needed);

        std::string error;
        vasdk::engine::EngineConfig config, configured;   // the app's defaults, then its config over them
        config.mutable_turn_taking()->set_preset(vasdk::engine::TurnTaking::SNAPPY);
        config.mutable_turn_taking()->set_streaming_transcription(true);
        config.mutable_understanding()->set_chat_min_share(0);
        ASSERT_TRUE(va::engine::loadEngineConfig(CALLCENTER_APP_DIR "/config/engine.txtpb", configured, &error)) << error;
        config.MergeFrom(configured);
        va::engine::Runtime::Options options;
        options.modelsDir = models.string();
        options.frameSize = va::test::SimulatedRoom::sampleRate / 8;
        va::engine::ProviderRegistry registry;
        va::thirdparty::registerAllProviders(registry);
        const auto runtime = va::engine::Runtime::create(config, registry, options, &error);
        ASSERT_NE(runtime, nullptr) << error;

        vasdk::engine::ProviderSpec voice;
        voice.set_id("neutts");
        vasdk::providers::NeuttsOptions neutts;
        neutts.set_voice("oscar");   // the assistant is amelia
        ASSERT_TRUE(voice.mutable_options()->PackFrom(neutts));
        giveUserVoice(registry, voice, models.string());
        ASSERT_NE(user, nullptr);

        auto tools = std::make_shared<va::flow::FlowRegistry>();
        callcenter::registerTools(*tools);
        va::engine::Session::Options call;
        call.agent = va::flow::CompiledAgent::load(CALLCENTER_APP_DIR "/agents/callcenter/agent.txtpb", &error, nullptr, tools);
        ASSERT_NE(call.agent, nullptr) << error;
        call.transport = std::make_shared<va::transport::LocalTransport>(room, room);
        session = runtime->createSession(call, &error);
        ASSERT_NE(session, nullptr) << error;
        const auto pipeline = session->describe();
        for (const char* provider : {"LocalVQE", "CohereTranscribe", "Neutts"})   // as asked, no fallback
            EXPECT_NE(pipeline.find(provider), std::string::npos) << provider << " isn't in " << pipeline;
        session->setSessionParam("caller", va::flow::stringValue("555-1234"));
        start();
    }
};

TEST_F(CallCenterCall, SchedulesARepairOnOpenSpeakers) {
    ASSERT_TRUE(waitForReply("What do you need?"));
    struct Line { const char *said, *reply; };
    for (const Line& line : {Line{"I need to schedule a repair.", "make, model and year"},
                             Line{"A 2019 Toyota Camry.", "What day should we call you?"},
                             Line{"Next Tuesday.", "Shall I schedule it?"},
                             Line{"Yes, please.", "Is there anything else"}}) {
        say(line.said);
        ASSERT_TRUE(waitForReply(line.reply)) << "after \"" << line.said << "\"";
        logDelay();
    }
    say("No, that's all.");
    EXPECT_TRUE(va::test::waitUntil([this] { return ended.load(); }, 30s)) << "the agent ends the call";

    const auto callbacks = callcenter::scheduledCallbacks();
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_NE(callbacks[0].dump().find("camry"), std::string::npos) << callbacks[0].dump();
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(interruptions, 0) << "the assistant interrupted itself";
    EXPECT_EQ(heard.size(), 5u) << "the caller's five lines and nothing of the assistant's";
}

TEST_F(CallCenterCall, TheLlmAnswersWhatTheCallFlowDoesNot) {
    ASSERT_TRUE(waitForReply("What do you need?"));
    say("How are you doing today?");
    ASSERT_TRUE(va::test::waitUntil([this] { return replyCount() >= 2; }, 30s));
    EXPECT_FALSE(replied("Sorry, I can't help with that here.")) << "the agent's own answer, without an LLM";
    ASSERT_TRUE(waitForReply(""));
    say("I need to schedule a repair.");
    EXPECT_TRUE(waitForReply("make, model and year")) << "and the call flow goes on";
}

TEST_F(CallCenterCall, TheCallerInterruptsTheGreeting) {
    ASSERT_TRUE(va::test::waitUntil([this] { return replied("What do you need?"); }, 30s));
    const auto pcm = user->say("I need to schedule a repair.");
    std::this_thread::sleep_for(4s);   // fixed wait: past mute_first_ms, into the rest of the greeting
    ASSERT_FALSE(room->assistantDone({}, 500ms)) << "the greeting is over already";
    room->userSays(pcm);
    EXPECT_TRUE(waitForReply("make, model and year"));
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(interruptions, 1);
}

} // namespace
