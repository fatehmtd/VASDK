// The mouth of a session, through the C API: Pocket says a sentence, and each lip sync engine built
// into this binary turns it into lip_sync events throughout it, a mouth that closes and
// opens, then the empty event that closes the mouth. Skipped without the voice's model.

#include "ProviderCatalog.h"

#include <VASDK/LipSyncProvider.h>
#include <VASDK/c/vasdk.h>
#include <VASDK/c/vasdk_cpp.h>

#include "TestSupport.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using va::audio::Viseme;

namespace {

// The reply as an app sees it. Not the agent's: say() speaks without one.
struct Heard {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::vector<float>> shapes;
    int stepMs = 0;
    bool closed = false;
    std::atomic<size_t> samples{0};

    static void onEvent(const char* json, void* user) {
        auto& heard = *static_cast<Heard*>(user);
        const auto event = nlohmann::json::parse(json, nullptr, false);
        if (!event.contains("lipSync")) return;
        const auto& mouth = event["lipSync"];
        std::lock_guard<std::mutex> lock(heard.mutex);
        const auto shapes = mouth.value("shapes", nlohmann::json::array());
        if (shapes.empty()) heard.closed = true;
        else heard.stepMs = mouth.value("stepMs", 0);
        for (const auto& shape : shapes) heard.shapes.push_back(shape.value("weights", std::vector<float>()));
        heard.changed.notify_all();
    }
    static void onAudio(const short*, size_t samples, void* user) { static_cast<Heard*>(user)->samples += samples; }
};

// The C API's minimal providers, so the session needs no other model.
float silent(void*, const short*, size_t) { return 0.0f; }
void heardNothing(void*, const short*, size_t) {}
void* instance(vasdk_sink*, int, void*) { return reinterpret_cast<void*>(1); }

class LipSyncSessionTest : public testing::TestWithParam<const char*> {
protected:
    void SetUp() override {
        providers = vasdk_providers_create();
        vasdk_providers_add_all(providers);
    }
    void TearDown() override {
        vasdk_session_free(session);
        vasdk_providers_free(providers);
    }
    vasdk_providers* providers = nullptr;
    vasdk_session* session = nullptr;
};

} // namespace

TEST_P(LipSyncSessionTest, TheMouthFollowsTheVoice) {
    const auto engines = vasdk_providers_registry(providers).ids<va::audio::LipSyncProvider>();
    if (std::find(engines.begin(), engines.end(), GetParam()) == engines.end()) GTEST_SKIP() << "no " << GetParam() << " in this binary";
    if (va::test::modelsDirectory().empty()) GTEST_SKIP() << "no models folder given (--vasdk-models-dir)";
    const auto models = std::filesystem::absolute(va::test::modelsDirectory());
    VA_REQUIRE_FILE(models / "pocket_tts/voices.bin");
    if (std::string(GetParam()) == "lipsync-net") VA_REQUIRE_FILE(models / "lipsync_net.onnx");

    vasdk_providers_add_vad(providers, "app", instance, nullptr, silent, nullptr);
    vasdk_providers_add_stt(providers, "app", instance, nullptr, nullptr, heardNothing, nullptr, nullptr, nullptr);
    const std::string config = "models_dir: \"" + models.generic_string() + "\"\nproviders { vad { id: \"app\" } stt { id: \"app\" } "
                               "tts { id: \"pocket\" } lip_sync { id: \"" + GetParam() + "\" } }\n";
    char* error = nullptr;
    session = vasdk_session_create_config(config.data(), config.size(), VASDK_FORMAT_TEXT, providers, nullptr, nullptr, 0, VASDK_FORMAT_TEXT, &error);
    ASSERT_NE(session, nullptr) << (error ? error : "");
    Heard heard;
    vasdk_session_on_event(session, Heard::onEvent, &heard);
    vasdk_session_on_audio(session, Heard::onAudio, &heard);
    ASSERT_EQ(vasdk_session_start(session, &error), 1) << (error ? error : "");

    vasdk_session_say(session, "Mama bought a big, warm apple pie. Papa ate it all.");
    {
        std::unique_lock<std::mutex> lock(heard.mutex);
        ASSERT_TRUE(heard.changed.wait_for(lock, 60s, [&] { return heard.closed; })) << "the mouth closes when the reply has played";
    }
    vasdk_session_stop(session);

    ASSERT_FALSE(heard.shapes.empty());
    const double audioMs = 1000.0 * heard.samples / vasdk_session_output_rate(session);
    const double mouthMs = static_cast<double>(heard.shapes.size()) * heard.stepMs;
    // Where the voice is synthesized slower than it plays, shapes whose sound is over are left out;
    // that each sound gets its shape otherwise is vasdk_lip_sync's to check.
    EXPECT_LT(mouthMs, audioMs + 200.0) << "no more shapes than speech";
    EXPECT_GT(mouthMs, audioMs / 2) << "shapes throughout the speech";
    // How right the shapes are is measured on labelled speech (vasdk_eval_lipsync_*), not here.
    float closed = 0.0f, open = 0.0f;
    for (const auto& shape : heard.shapes) {
        ASSERT_EQ(shape.size(), va::audio::kVisemeCount);
        closed = std::max(closed, shape[static_cast<size_t>(Viseme::PP)]);
        for (const auto vowel : {Viseme::AA, Viseme::E, Viseme::I, Viseme::O, Viseme::U}) open = std::max(open, shape[static_cast<size_t>(vowel)]);
    }
    EXPECT_GT(closed, 0.5f) << "lips close for m, b, p";
    EXPECT_GT(open, 0.5f) << "the mouth opens for the vowels";
}

TEST(LipSyncFallbackTest, WithoutItsModelTheNetGivesWayToTheFallback) {
    va::engine::ProviderRegistry registry;
    va::thirdparty::registerAllProviders(registry);
    const auto engines = registry.ids<va::audio::LipSyncProvider>();
    if (engines.size() < 2) GTEST_SKIP() << "needs both lip sync engines in this binary";
    vasdk::engine::ProviderSpec spec;
    spec.set_id("lipsync-net");
    spec.add_fallback("headaudio");
    std::string error, chosen;
    const auto provider = registry.create<va::audio::LipSyncProvider>(spec, {"no-such-folder", {16000, va::audio::AudioFormat::SHORT, 1}}, &error, &chosen);
    ASSERT_NE(provider, nullptr) << error;
    EXPECT_EQ(chosen, "headaudio");
}

INSTANTIATE_TEST_SUITE_P(Engines, LipSyncSessionTest, testing::Values("headaudio", "lipsync-net"),
                         [](const auto& info) { std::string name = info.param;
                             name.erase(std::remove(name.begin(), name.end(), '-'), name.end());
                             return name; });
