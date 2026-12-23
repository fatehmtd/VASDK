// NeuTTS Mini 1 through NeuttsVoiceSynthesisProvider, at the pipeline's 16 kHz int16: a sentence
// comes out as speech of a sane length (and as neutts_test.wav, to listen to), a cancel mid-sentence
// stops the audio and a reply sent right after it is said, and a reply part in another voice is spoken.
// Skipped without the model: VASDK_3P_IMPL/cmake/DownloadNeuttsModels.cmake fetches it.

#include "NeuTTS/NeuttsVoiceSynthesisProvider.hpp"

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr int kRate = 16000;

constexpr auto kSynthesisTimeout = std::chrono::minutes(2);

struct Collector : va::audio::VoiceSynthesisResultListener {
    std::mutex           mutex;
    std::vector<int16_t> samples;
    int  completions = 0;
    bool error = false;

    void onSynthesisStarted() override {}
    void onSynthesisCompleted() override { std::lock_guard<std::mutex> lock(mutex); ++completions; }
    void onSynthesisError(const std::string&) override { std::lock_guard<std::mutex> lock(mutex); error = true; }
    void onAudioDataReceived(const char* data, size_t size) override {
        std::lock_guard<std::mutex> lock(mutex);
        const auto* pcm = reinterpret_cast<const int16_t*>(data);
        samples.insert(samples.end(), pcm, pcm + size / sizeof(int16_t));
    }
    int completed() { std::lock_guard<std::mutex> lock(mutex); return error ? -1 : completions; }
    size_t sampleCount() { std::lock_guard<std::mutex> lock(mutex); return samples.size(); }
};

double rootMeanSquare(const std::vector<int16_t>& pcm) {
    double sum = 0;
    for (int16_t sample : pcm) sum += double(sample) * sample;
    return pcm.empty() ? 0 : std::sqrt(sum / pcm.size()) / 32768.0;
}

void writeWav(const std::string& path, const std::vector<int16_t>& pcm) {
    std::ofstream file(path, std::ios::binary);
    auto u32 = [&](uint32_t value) { file.write(reinterpret_cast<const char*>(&value), 4); };
    auto u16 = [&](uint16_t value) { file.write(reinterpret_cast<const char*>(&value), 2); };
    const auto bytes = static_cast<uint32_t>(pcm.size() * 2);
    file.write("RIFF", 4); u32(36 + bytes); file.write("WAVE", 4);
    file.write("fmt ", 4); u32(16); u16(1); u16(1); u32(kRate); u32(kRate * 2); u16(2); u16(16);
    file.write("data", 4); u32(bytes);
    file.write(reinterpret_cast<const char*>(pcm.data()), bytes);
}

class NeuttsTest : public testing::Test {
protected:
    void SetUp() override {
        const auto models = va::test::modelsDirectory();
        VA_REQUIRE_FILE(models / "neutts-backbone-q8_0.gguf");
        VA_REQUIRE_FILE(models / "voices" / "voices.json");
        va::thirdparty::tts::NeuttsVoiceSynthesisOptions options;
        options.modelDir    = models.string();
        options.prebufferMs = 0;
        provider = std::make_unique<va::thirdparty::tts::NeuttsVoiceSynthesisProvider>(options);
        va::audio::AudioConfig config;
        config.sampleRate = kRate;
        config.channels   = 1;
        config.format     = va::audio::AudioFormat::SHORT;
        provider->setAudioConfiguration(config);
        provider->setVoiceSynthesisResultListener(&collector);
        ASSERT_TRUE(provider->startVoiceSynthesisProvider()) << "the model and the default voice open";
    }
    void TearDown() override {
        if (provider) provider->stopVoiceSynthesisProvider();
    }

    Collector collector;
    std::unique_ptr<va::thirdparty::tts::NeuttsVoiceSynthesisProvider> provider;
};

TEST_F(NeuttsTest, SpeaksASentenceAtThePipelineRate) {
    ASSERT_TRUE(provider->synthesizeSpeech("Your car is ready. It costs $120, and you can pick it up at 5 pm."));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.completed() != 0; }, kSynthesisTimeout));
    ASSERT_EQ(collector.completed(), 1) << "the sentence completes without an error";
    const double seconds = double(collector.samples.size()) / kRate;
    writeWav("neutts_test.wav", collector.samples);
    EXPECT_GT(seconds, 2.0) << "speech for the whole sentence";
    EXPECT_LT(seconds, 15.0);
    EXPECT_GT(rootMeanSquare(collector.samples), 0.005) << "not silence";
}

TEST_F(NeuttsTest, CancelStopsTheAudioAndTheNextReplyIsSaid) {
    ASSERT_TRUE(provider->synthesizeSpeech(
        "This is a long sentence that keeps going, so that the cancel arrives while it is still being spoken aloud."));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.sampleCount() > 0; }, kSynthesisTimeout)) << "audio starts";
    provider->cancelSynthesis();

    std::this_thread::sleep_for(std::chrono::milliseconds(500));   // fixed wait: the cancel lands
    const size_t afterCancel = collector.sampleCount();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));   // fixed wait: checks that no audio comes
    EXPECT_EQ(collector.sampleCount(), afterCancel) << "no audio once the cancel has landed";
    EXPECT_EQ(collector.completed(), 0) << "a cancelled sequence isn't reported as said";

    // A reply sent right after a cancel is said.
    ASSERT_TRUE(provider->synthesizeSpeech("Sorry, go ahead."));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.completed() != 0; }, kSynthesisTimeout));
    ASSERT_EQ(collector.completed(), 1);
    EXPECT_GT(collector.sampleCount() - afterCancel, size_t(kRate / 2));
}

TEST_F(NeuttsTest, SpeaksAPartInAnotherVoice) {
    va::audio::SpeechStyle style;
    style.voice = "oscar";
    ASSERT_TRUE(provider->synthesizeStyledSpeech("Hello from another voice.", style));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.completed() != 0; }, kSynthesisTimeout));
    ASSERT_EQ(collector.completed(), 1);
    EXPECT_GT(rootMeanSquare(collector.samples), 0.005);
}

} // namespace
