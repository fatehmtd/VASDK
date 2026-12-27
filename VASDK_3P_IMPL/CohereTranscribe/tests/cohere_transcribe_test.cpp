// CohereTranscribeProvider on real clips: what was said comes back whole, streamed (partials before one final) and in
// one call, in any audio format and past the 35 s the model takes at once; a cleared buffer leaves nothing behind;
// silence, clicks and an empty commit give an empty text; options and files it can't use are refused. How well it
// does on speech is measured by vasdk_eval_stt_cohere_transcribe_*. Skipped without the model or the clips.

#include "CohereTranscribe/CohereTranscribeProvider.h"

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using va::audio::AudioConfig;
using va::audio::AudioFormat;
using va::thirdparty::stt::CohereTranscribeOptions;
using va::thirdparty::stt::CohereTranscribeProvider;
using va::thirdparty::stt::CohereTranscriptMode;
using va::test::waitUntil;
using namespace std::chrono_literals;

namespace {

using Samples = std::vector<int16_t>;
constexpr int testSampleRate = 16000;
constexpr size_t frameSamples = 1600;   // a session's
constexpr const char* englishClip = "ls_4992-23283-0000.wav";
constexpr const char* englishText = "but the more forgetfulness had then prevailed the more powerful was the force of remembrance when she awoke";

Samples readClip(const std::string& name) {
    std::ifstream file(std::string(VASDK_TEST_CLIPS_DIR) + "/" + name, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
    for (size_t at = 12; at + 8 <= bytes.size();) {
        uint32_t size = 0;
        std::memcpy(&size, &bytes[at + 4], sizeof(size));
        if (std::memcmp(&bytes[at], "data", 4) == 0) {
            Samples samples(std::min<size_t>(size, bytes.size() - at - 8) / sizeof(int16_t));
            std::memcpy(samples.data(), &bytes[at + 8], samples.size() * sizeof(int16_t));
            return samples;
        }
        at += 8 + size + (size & 1);
    }
    return {};
}

// Lower case, without punctuation
std::string words(const std::string& text) {
    std::string out;
    for (const unsigned char c : text)
        if (!std::ispunct(c)) out += static_cast<char>(std::tolower(c));
    return out;
}

const uint8_t* bytes(const Samples& samples) { return reinterpret_cast<const uint8_t*>(samples.data()); }

class Listener : public va::audio::TranscriptionResultListener {
public:
    void onTranscriptionStarted() override {}
    void onTranscriptionStopped() override {}
    void onTranscriptionError(const std::string& error) override { ADD_FAILURE() << error; }
    void onPartialTranscription(const va::audio::TranscriptionResult& result) override { add(_partials, result); }
    void onFinalTranscription(const va::audio::TranscriptionResult& result) override { add(_finals, result); }

    std::vector<std::string> partials() const { return copy(_partials); }
    std::vector<std::string> finals() const { return copy(_finals); }

private:
    void add(std::vector<std::string>& texts, const va::audio::TranscriptionResult& result) {
        std::lock_guard<std::mutex> lock(_mutex);
        texts.push_back(words(result.text));
    }
    std::vector<std::string> copy(const std::vector<std::string>& texts) const {
        std::lock_guard<std::mutex> lock(_mutex);
        return texts;
    }
    mutable std::mutex _mutex;
    std::vector<std::string> _partials, _finals;
};

class CohereTranscribeTest : public testing::Test {
protected:
    void SetUp() override {
        options.modelDir = (va::test::modelsDirectory() / "cohere_transcribe").string();
        options.language = "en";
        VA_REQUIRE_FILE(options.modelDir + "/cohere-transcribe-2.0-nano-Q8_0.gguf");
        VA_REQUIRE_FILE(options.modelDir + "/mmproj-cohere-transcribe-2.0-nano-Q8_0.gguf");
        VA_REQUIRE_FILE(std::string(VASDK_TEST_CLIPS_DIR) + "/" + englishClip);
        speech = readClip(englishClip);
        ASSERT_FALSE(speech.empty());
    }

    void load() {
        provider = std::make_unique<CohereTranscribeProvider>(options);
        provider->setAudioConfiguration(AudioConfig{testSampleRate, AudioFormat::SHORT, 1});
        provider->setTranscriptionResultListener(&listener);
        ASSERT_TRUE(provider->initializeTranscriptionProvider());
    }

    std::string transcribe(const Samples& samples) {
        return words(provider->writeFullAudioData(bytes(samples), samples.size() * sizeof(int16_t)).text);
    }

    void write(const Samples& samples) {
        for (size_t at = 0; at < samples.size(); at += frameSamples)
            provider->writeAudioData(bytes(samples) + at * sizeof(int16_t), std::min(frameSamples, samples.size() - at) * sizeof(int16_t));
    }

    CohereTranscribeOptions options;
    Listener listener;   // outlives the provider, which calls it
    std::unique_ptr<CohereTranscribeProvider> provider;
    Samples speech;
};

TEST_F(CohereTranscribeTest, TranscribesAnUtteranceInOneCall) {
    ASSERT_NO_FATAL_FAILURE(load());
    const auto result = provider->writeFullAudioData(bytes(speech), speech.size() * sizeof(int16_t));
    EXPECT_EQ(words(result.text), englishText);
    EXPECT_GT(result.confidence, 0.5f);
    EXPECT_LE(result.confidence, 1.0f);
    ASSERT_EQ(result.languageTags.size(), 1u);
    EXPECT_EQ(result.languageTags[0].code, "en");
}

TEST_F(CohereTranscribeTest, FloatAudioGivesTheSameText) {
    ASSERT_NO_FATAL_FAILURE(load());
    provider->setAudioConfiguration(AudioConfig{testSampleRate, AudioFormat::FLOAT, 1});
    std::vector<float> samples(speech.size());
    std::transform(speech.begin(), speech.end(), samples.begin(), [](int16_t sample) { return static_cast<float>(sample) / 32768.0f; });
    EXPECT_EQ(words(provider->writeFullAudioData(reinterpret_cast<const uint8_t*>(samples.data()), samples.size() * sizeof(float)).text), englishText);
}

TEST_F(CohereTranscribeTest, DetectsTheLanguageWhenNoneIsSet) {
    const Samples french = readClip("fleurs_fr_1902.wav");
    ASSERT_FALSE(french.empty());
    options.language = "auto";
    ASSERT_NO_FATAL_FAILURE(load());
    EXPECT_NE(transcribe(french).find("great yarmouth"), std::string::npos);
    EXPECT_EQ(transcribe(speech), englishText);
}

TEST_F(CohereTranscribeTest, StreamsPartialsThenOneFinal) {
    options.partialIntervalMs = 50;
    options.idleTimeoutMs = 60000;   // a busy machine takes longer than the default for the first partial
    ASSERT_NO_FATAL_FAILURE(load());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    const auto middle = speech.begin() + static_cast<std::ptrdiff_t>(speech.size() / 2);
    write(Samples(speech.begin(), middle));
    ASSERT_TRUE(waitUntil([&] { return listener.partials().size() >= 1; }, 60s));
    write(Samples(middle, speech.end()));
    provider->commitEndOfSpeech();
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 1; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.partials().front().rfind("but the more", 0), 0u) << listener.partials().front();
    ASSERT_EQ(listener.finals().size(), 1u);
    EXPECT_EQ(listener.finals()[0], englishText);
}

TEST_F(CohereTranscribeTest, FinalizesByItselfWhenTheAudioStops) {
    options.idleTimeoutMs = 200;
    ASSERT_NO_FATAL_FAILURE(load());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    write(speech);
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 1; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.finals()[0], englishText);
}

TEST_F(CohereTranscribeTest, ClearedAudioIsForgotten) {
    options.partialIntervalMs = 50;
    options.idleTimeoutMs = 60000;
    ASSERT_NO_FATAL_FAILURE(load());
    const Samples other = readClip("fleurs_en_1717.wav");
    ASSERT_FALSE(other.empty());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    write(other);
    ASSERT_TRUE(waitUntil([&] { return listener.partials().size() >= 1; }, 60s));   // it is kept as the likely final
    provider->clearAudioBuffer();
    write(speech);
    provider->commitEndOfSpeech();
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 1; }, 60s));
    provider->clearAudioBuffer();
    provider->commitEndOfSpeech();   // nothing said: an empty final, so no turn waits for it
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 2; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.finals()[0], englishText);
    EXPECT_EQ(listener.finals()[1], "");
}

TEST_F(CohereTranscribeTest, SilenceAndClicksGiveNoText) {
    ASSERT_NO_FATAL_FAILURE(load());
    for (const int seconds : {1, 3, 20}) EXPECT_EQ(transcribe(Samples(static_cast<size_t>(seconds * testSampleRate), 0)), "") << seconds << " s of silence";
    for (const size_t samples : {1u, 100u, 320u, 800u, 1600u})
        EXPECT_EQ(transcribe(Samples(speech.begin() + 16000, speech.begin() + 16000 + static_cast<std::ptrdiff_t>(samples))), "") << samples << " samples";
}

TEST_F(CohereTranscribeTest, AudioLongerThanTheModelTakesComesBackWhole) {
    ASSERT_NO_FATAL_FAILURE(load());
    Samples samples;
    const int times = 45 * testSampleRate / static_cast<int>(speech.size()) + 1;
    for (int i = 0; i < times; ++i) {
        samples.insert(samples.end(), speech.begin(), speech.end());
        samples.insert(samples.end(), testSampleRate / 2, 0);
    }
    const std::string text = transcribe(samples);
    int found = 0;
    for (size_t at = text.find("remembrance when she awoke"); at != std::string::npos; at = text.find("remembrance when she awoke", at + 1)) ++found;
    EXPECT_EQ(found, times) << text;

    // Around the length it is cut at, with no pause to cut in
    samples.clear();
    while (samples.size() < 40 * testSampleRate) samples.insert(samples.end(), speech.begin() + 8000, speech.end() - 8000);
    for (const int seconds : {29, 31, 34, 35, 36, 40})
        EXPECT_GT(transcribe(Samples(samples.begin(), samples.begin() + seconds * testSampleRate)).size(), 300u) << seconds << " s";
}

TEST_F(CohereTranscribeTest, ALimitOnTheTextStopsTheDecoder) {
    options.maxTokens = 5;
    ASSERT_NO_FATAL_FAILURE(load());
    const std::string text = transcribe(speech);
    EXPECT_FALSE(text.empty());
    EXPECT_LT(text.size(), 40u) << text;
}

TEST_F(CohereTranscribeTest, CleanModeTranscribesToo) {
    options.transcriptMode = CohereTranscriptMode::CLEAN;
    options.gpuLayers = 0;
    ASSERT_NO_FATAL_FAILURE(load());
    EXPECT_EQ(transcribe(speech), englishText);
}

// No model needed
TEST(CohereTranscribeOptionsTest, RefusesALanguageItDoesNotKnowAndAnEmptyFolder) {
    CohereTranscribeOptions options;
    options.modelDir = "/no/such/folder";
    EXPECT_FALSE(CohereTranscribeProvider(options).initializeTranscriptionProvider());
    options.language = "tlh";
    CohereTranscribeProvider provider(options);
    EXPECT_FALSE(provider.initializeTranscriptionProvider());
    EXPECT_FALSE(provider.startTranscriptionProvider());
    EXPECT_EQ(provider.writeFullAudioData(nullptr, 0).text, "");
}

} // namespace
