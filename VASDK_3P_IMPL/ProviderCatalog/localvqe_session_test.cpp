// LocalVQE as a session has it: picked by config id with its options set and unset, then a C API session
// whose app says what its speaker plays, and whose microphone hears it. Skipped without the model.

#include "ProviderCatalog/ProviderCatalog.h"
#include "ProviderCatalog/ProviderCatalogC.h"

#include <VASDK/EchoCancellationProvider.h>
#include <VASDK/c/vasdk.h>
#include <VASDK/engine/ProviderRegistry.h>
#include "vasdk/engine/engine_config.pb.h"
#include "vasdk/providers/options.pb.h"

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <vector>

using namespace std::chrono_literals;

namespace {

constexpr size_t blockSamples = 160;       // an app's 10 ms device blocks
constexpr size_t echoDelay = 1300;  // the speaker reaches the microphone 81 ms later, half as loud

class LocalVqeSession : public testing::Test {
protected:
    void SetUp() override {
        if (va::test::modelsDirectory().empty()) GTEST_SKIP() << "no models folder given (--vasdk-models-dir)";
        models = va::test::modelsDirectory().string();
        VA_REQUIRE_FILE(va::test::modelsDirectory() / "localvqe.gguf");
    }
    std::string models;
};

TEST_F(LocalVqeSession, TheConfigPicksItWithItsOptions) {
    va::engine::ProviderRegistry registry;
    va::thirdparty::registerAllProviders(registry);
    const va::audio::AudioConfig audio{16000, va::audio::AudioFormat::SHORT, 1};
    const va::engine::ProviderContext context{models, audio, 1600, nullptr};
    vasdk::engine::ProviderSpec spec;
    spec.set_id("localvqe");
    std::string error;

    auto provider = registry.create<va::audio::EchoCancellationProvider>(spec, context, &error);
    ASSERT_NE(provider, nullptr) << error;
    EXPECT_TRUE(provider->initialize(audio)) << "the defaults";

    vasdk::providers::LocalVqeOptions options;
    options.set_model_path(models + "/localvqe.gguf");
    options.set_threads(2);
    ASSERT_TRUE(spec.mutable_options()->PackFrom(options));
    const va::engine::ProviderContext elsewhere{"nowhere", audio, 1600, nullptr};
    provider = registry.create<va::audio::EchoCancellationProvider>(spec, elsewhere, &error);
    ASSERT_NE(provider, nullptr) << error;
    EXPECT_TRUE(provider->initialize(audio)) << "model_path wins over the models folder";

    options.set_threads(99);
    ASSERT_TRUE(spec.mutable_options()->PackFrom(options));
    provider = registry.create<va::audio::EchoCancellationProvider>(spec, context, &error);
    ASSERT_NE(provider, nullptr) << error;
    EXPECT_FALSE(provider->initialize(audio)) << "threads reaches it";

    spec.clear_options();
    EXPECT_EQ(registry.create<va::audio::EchoCancellationProvider>(spec, elsewhere, &error), nullptr) << "no model: the fallback starts";
}

struct App {
    std::mutex mutex;   // guards what follows
    std::vector<short> cleaned;
};
void* makeInstance(vasdk_sink*, int, void* user) { return user; }
float neverSpeech(void*, const short*, size_t) { return 0.0f; }
void hearNothing(void*, const short*, size_t) {}
int sayNothing(void*, const char*) { return 1; }
void keepCleaned(short* pcm, size_t samples, int, void* user) {
    auto& app = *static_cast<App*>(user);
    std::lock_guard<std::mutex> lock(app.mutex);
    app.cleaned.insert(app.cleaned.end(), pcm, pcm + samples);
}

double decibels(const std::vector<short>& samples, size_t from) {
    double energy = 1e-9;
    for (size_t i = from; i < samples.size(); ++i) energy += static_cast<double>(samples[i]) * samples[i];
    return 10 * std::log10(energy / static_cast<double>(samples.size() - from));
}

TEST_F(LocalVqeSession, TheAssistantIsTakenOutOfTheMicrophone) {
    App app;
    vasdk_providers* providers = vasdk_providers_create();
    vasdk_providers_add_all(providers);
    vasdk_providers_add_vad(providers, "app", makeInstance, nullptr, neverSpeech, &app);
    vasdk_providers_add_stt(providers, "app", makeInstance, nullptr, nullptr, hearNothing, nullptr, nullptr, &app);
    vasdk_providers_add_tts(providers, "app", makeInstance, nullptr, sayNothing, nullptr, &app);
    const std::string config = R"(providers { vad { id: "app" } stt { id: "app" } tts { id: "app" } echo_cancellation { id: "localvqe" } })";
    char* error = nullptr;
    vasdk_runtime* runtime =
        vasdk_runtime_create_config(config.data(), config.size(), VASDK_FORMAT_TEXT, providers, models.c_str(), 0, &error);
    ASSERT_NE(runtime, nullptr) << (error ? error : "");
    vasdk_session* session = vasdk_runtime_session_create(runtime, nullptr, nullptr, 0, VASDK_FORMAT_BINARY, &error);
    ASSERT_NE(session, nullptr) << (error ? error : "");
    char* pipeline = vasdk_session_describe(session);
    EXPECT_NE(std::strstr(pipeline, "EchoCancellationProcessor (LocalVQE)"), nullptr) << pipeline;
    vasdk_free(pipeline);
    ASSERT_NE(vasdk_session_add_audio_processor(session, VASDK_SLOT_AFTER_INPUT, keepCleaned, &app), 0);
    ASSERT_EQ(vasdk_session_start(session, &error), 1) << (error ? error : "");

    // Eight seconds of noise in syllables
    std::mt19937 random(5);
    std::vector<short> played(8 * 16000), heard(played.size(), 0);
    for (size_t i = 0; i < played.size(); ++i)
        played[i] = static_cast<short>((static_cast<int>(random() % 12000) - 6000) * std::fabs(std::sin(static_cast<double>(i) / 1300)));
    for (size_t i = echoDelay; i < heard.size(); ++i) heard[i] = static_cast<short>(played[i - echoDelay] / 2);
    for (size_t at = 0; at < heard.size(); at += blockSamples) {
        vasdk_session_push_reference(session, &played[at], blockSamples);
        vasdk_session_push_audio(session, &heard[at], blockSamples);
        const auto received = [&] { std::lock_guard<std::mutex> lock(app.mutex); return app.cleaned.size(); };
        EXPECT_TRUE(va::test::waitUntil([&] { return received() + 16000 > at; }, 10s)) << "never more than a second ahead";
    }
    EXPECT_TRUE(va::test::waitUntil([&] { std::lock_guard<std::mutex> lock(app.mutex); return app.cleaned.size() >= heard.size(); }, 10s));
    vasdk_session_free(session);
    vasdk_runtime_free(runtime);
    vasdk_providers_free(providers);
    ASSERT_EQ(app.cleaned.size(), heard.size());
    const size_t learned = 3 * 16000;
    EXPECT_LT(decibels(app.cleaned, learned), decibels(heard, learned) - 15);
}

} // namespace
