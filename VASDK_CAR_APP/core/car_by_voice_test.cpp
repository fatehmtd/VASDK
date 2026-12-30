// A drive by voice, with the app's own configs on open speakers: Silero, Whistle, NeuTTS and LocalVQE,
// through the transport the app uses, in a simulated cabin (SpokenConversation.h). config/engine.txtpb
// without its LLM, where the commands are the agent's own, and config/offline.txtpb with its LLM on
// llama.cpp. Skipped when a model isn't in the models folder.

#include "Car.h"
#include "ProviderCatalog/ProviderCatalog.h"

#include <VASDK/context/ContextProvider.h>
#include <VASDK/LocalTransport.h>
#include <VASDK/engine/ProtoFileLoader.h>
#include <VASDK/engine/Runtime.h>
#include <VASDK/flow/CompiledAgent.h>
#include <VASDK/llm/LLMTransport.h>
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

class CarByVoice : public va::test::SpokenConversation {
protected:
    void SetUp() override { startDrive("engine.txtpb"); }
    void startDrive(const std::string& configFile) {
        const auto models = va::test::modelsDirectory();
        if (models.empty()) GTEST_SKIP() << "no models folder given (--vasdk-models-dir)";
        for (const char* needed : {"silero_vad.onnx", "whistle", "neutts_mini/neutts-backbone-q8_0.gguf", "localvqe.gguf"})
            VA_REQUIRE_FILE(models / needed);

        std::string error;
        vasdk::engine::EngineConfig config;
        ASSERT_TRUE(va::engine::loadEngineConfig(CAR_APP_DIR "/config/" + configFile, config, &error)) << error;
        ASSERT_EQ(config.providers().echo_cancellation().id(), "localvqe") << "ECHO_CANCELLATION must be unset";
        config.clear_llm();   // the machine's LLM_* variables must not reach a test
        config.clear_llm_profiles();
        config.clear_understanding();
        va::engine::Runtime::Options options;
        options.modelsDir = models.string();
        va::engine::ProviderRegistry registry;
        va::thirdparty::registerAllProviders(registry);
        if (config.providers().has_llm() && registry.ids<va::llm::LLMTransport>().empty()) GTEST_SKIP() << "llama.cpp isn't built in";
        const auto runtime = va::engine::Runtime::create(config, registry, options, &error);
        ASSERT_NE(runtime, nullptr) << error;

        vasdk::engine::ProviderSpec voice;
        voice.set_id("neutts");
        vasdk::providers::NeuttsOptions neutts;
        neutts.set_voice("oscar");   // the driver; the assistant is amelia
        ASSERT_TRUE(voice.mutable_options()->PackFrom(neutts));
        giveUserVoice(registry, voice, models.string());
        ASSERT_NE(user, nullptr);

        vehicle = car::makeCar();
        auto extensions = std::make_shared<va::flow::FlowRegistry>();
        vehicle->registerWith(*extensions);
        auto context = std::make_shared<va::context::ContextProvider>();
        context->setValue("car", vehicle->state());
        vehicle->onChange([context](const nlohmann::json& state) { context->setValue("car", state); });
        va::engine::Session::Options drive;
        drive.agent = va::flow::CompiledAgent::load(CAR_APP_DIR "/agents/car/agent.txtpb", &error, nullptr, extensions);
        ASSERT_NE(drive.agent, nullptr) << error;
        drive.context = context;
        drive.systemPrompt = "You are a car's voice assistant. Answer in one short sentence.";
        drive.transport = std::make_shared<va::transport::LocalTransport>(room, room);
        session = runtime->createSession(drive, &error);
        ASSERT_NE(session, nullptr) << error;
        const auto pipeline = session->describe();
        for (const char* provider : {"LocalVQE", "Whistle", "Neutts"})   // as asked, no fallback
            EXPECT_NE(pipeline.find(provider), std::string::npos) << provider << " isn't in " << pipeline;
        start();
    }

    std::shared_ptr<car::Car> vehicle;
};

TEST_F(CarByVoice, CommandsAreHeardOverTheCarsOwnSpeakers) {
    ASSERT_TRUE(waitForReply("Hi!"));
    say("Set the temperature to nineteen.");
    ASSERT_TRUE(waitForReply("19 degrees"));
    logDelay();
    EXPECT_EQ(vehicle->read("climate", "driver_temp"), 19.0);
    say("Play some jazz.");
    ASSERT_TRUE(va::test::waitUntil([this] { return replyCount() >= 3; }, 30s));
    ASSERT_TRUE(waitForReply(""));
    say("Take me to the airport.");
    ASSERT_TRUE(waitForReply("Airport"));
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(interruptions, 0) << "the assistant interrupted itself";
    EXPECT_EQ(heard.size(), 3u) << "the driver's three lines and nothing of the assistant's";
}

TEST_F(CarByVoice, TheDriverInterruptsAReply) {
    ASSERT_TRUE(waitForReply("Hi!"));
    room->userStartsAtMs = 40;   // the closed lips in "airport" fill a frame or two: a pause turn-1-mini takes for the end (min_pause_ms)
    say("Take me to the airport.");
    room->userStartsAtMs = -1;
    ASSERT_TRUE(waitForReply("Airport"));
    const auto pcm = user->say("The shortest one.");
    const auto before = replyCount();
    say("What are the options?");
    ASSERT_TRUE(va::test::waitUntil([&] { return replyCount() > before; }, 30s));
    ASSERT_TRUE(va::test::waitUntil([this] { return !room->assistantDone({}, 300ms); }, 30s)) << "the options are being said";
    std::this_thread::sleep_for(4s);   // fixed wait: into the options, past the 3 s in which speech continues the turn before
    room->userSays(pcm);
    ASSERT_TRUE(va::test::waitUntil([this] { return vehicle->read("navigation", "state") == "guiding"; }, 30s));
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(interruptions, 1);
}

class CarOffline : public CarByVoice {
protected:
    void SetUp() override {
        if (!va::test::modelsDirectory().empty()) VA_REQUIRE_FILE(va::test::modelsDirectory() / "LFM2.5-1.2B-Instruct-Q4_K_M.gguf");
        startDrive("offline.txtpb");
    }
};

TEST_F(CarOffline, TheLlmOnBoardChatsAndTheCommandsStayTheAgents) {
    ASSERT_TRUE(waitForReply("Hi!"));
    say("Tell me a joke.");
    ASSERT_TRUE(va::test::waitUntil([this] { return replyCount() >= 2; }, 60s));
    EXPECT_FALSE(replied("internet")) << "the agent's own answer, without an LLM";
    ASSERT_TRUE(waitForReply(""));
    say("Set the temperature to nineteen.");
    EXPECT_TRUE(waitForReply("19 degrees"));
    EXPECT_EQ(vehicle->read("climate", "driver_temp"), 19.0);
}

} // namespace
