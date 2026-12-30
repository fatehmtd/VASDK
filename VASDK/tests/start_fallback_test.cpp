// A recognizer or a voice whose model or key turns out to be missing only when the session starts
// (they load there, not when they're created): the config's fallback takes over, or the next one
// built when the config names none. Without either, the session doesn't start.

#include "engine_test_fakes.h"
#include "support/TestSupport.h"

#include <VASDK/VAEngine.h>
#include <VASDK/engine/ProtoFileLoader.h>

using namespace va;

namespace {

class SttWithoutModel : public fakes::FakeStt {
public:
    bool initializeTranscriptionProvider() override { return false; }
    bool startTranscriptionProvider() override { return false; }
};

class SttThatCannotStart : public fakes::FakeStt {
public:
    bool startTranscriptionProvider() override { return false; }
};

class TtsWithoutModel : public fakes::FakeTts {
public:
    bool startVoiceSynthesisProvider() override { return false; }
};

class StartFallbackTest : public ::testing::Test {
protected:
    void SetUp() override {
        registry.add<audio::VADProvider>("vad", [](const engine::ProviderContext&) { return std::make_shared<fakes::FakeVad>(); });
        addStt("stt-without-model", std::make_shared<SttWithoutModel>());
        addStt("stt-that-cannot-start", std::make_shared<SttThatCannotStart>());
        addStt("stt", stt);
        addTts("tts-without-model", std::make_shared<TtsWithoutModel>());
        addTts("tts-without-model-either", std::make_shared<TtsWithoutModel>());
        addTts("tts", tts);
    }

    void addStt(const std::string& id, std::shared_ptr<audio::GenericTranscriptionProvider> provider) {
        registry.add<audio::GenericTranscriptionProvider>(id, [provider](const engine::ProviderContext&) { return provider; });
    }
    void addTts(const std::string& id, std::shared_ptr<audio::GenericVoiceSynthesisProvider> provider) {
        registry.add<audio::GenericVoiceSynthesisProvider>(id, [provider](const engine::ProviderContext&) { return provider; });
    }

    /// A session with these `providers`, started; null when it can't be created or started.
    std::unique_ptr<VAEngine> start(const std::string& providers) {
        vasdk::engine::EngineConfig config;
        if (!engine::parseProto("providers { " + providers + " }", engine::ProtoFormat::Text, config, &error)) return nullptr;
        VAEngine::Options options;
        options.transport = std::make_shared<fakes::FakeTransport>();
        auto session = VAEngine::create(config, registry, options, &error);
        return session && session->start(&error) ? std::move(session) : nullptr;
    }

    engine::ProviderRegistry registry;
    std::shared_ptr<fakes::FakeStt> stt = std::make_shared<fakes::FakeStt>();
    std::shared_ptr<fakes::FakeTts> tts = std::make_shared<fakes::FakeTts>();
    std::string error;
};

} // namespace

TEST_F(StartFallbackTest, TheFallbackVoiceSpeaks) {
    const auto session = start(R"(stt { id: "stt" } tts { id: "tts-without-model" fallback: ["tts-without-model-either", "tts"] })");
    ASSERT_NE(session, nullptr) << error;
    session->say("Hello there.");
    EXPECT_TRUE(va::test::waitUntil([&] { return !tts->said().empty(); })) << "the last fallback says it";
    session->stop();
}

TEST_F(StartFallbackTest, TheFallbackRecognizerListens) {
    const auto session = start(R"(stt { id: "stt-without-model" fallback: ["stt-that-cannot-start", "stt"] } tts { id: "tts" })");
    ASSERT_NE(session, nullptr) << error;
    EXPECT_TRUE(stt->isTranscriptionProviderRunning());
    EXPECT_NE(stt->getTranscriptionResultListener(), nullptr) << "its transcripts reach the pipeline";
    session->stop();
}

TEST_F(StartFallbackTest, WithoutNamesTheNextOnesBuiltTakeOver) {
    const auto session = start("");
    ASSERT_NE(session, nullptr) << error;
    EXPECT_TRUE(stt->isTranscriptionProviderRunning());
    EXPECT_TRUE(tts->isVoiceSynthesisProviderRunning());
    session->stop();
}

TEST_F(StartFallbackTest, ANamedProviderWithoutFallbackDoesNotStart) {
    EXPECT_EQ(start(R"(stt { id: "stt" } tts { id: "tts-without-model" })"), nullptr) << "no other voice is chosen silently";
    EXPECT_FALSE(tts->isVoiceSynthesisProviderRunning());
    EXPECT_EQ(start(R"(stt { id: "stt-without-model" } tts { id: "tts" })"), nullptr) << "no other recognizer either";
    EXPECT_FALSE(stt->isTranscriptionProviderRunning());
}
