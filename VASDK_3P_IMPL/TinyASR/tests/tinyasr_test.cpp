// TinyAsrTranscriptionProvider on real clips: what was said comes back in one call, in any audio format, and streamed
// as partials and one final for each utterance, however many sentences it holds; a cleared buffer leaves nothing
// behind; a word said alone is heard; silence and an empty commit give an empty text; packs, languages and audio it can't use are refused. How
// well it does on speech is measured by vasdk_eval_stt_tinyasr_*. Skipped without the English pack or the clips.

#include "TinyASR/TinyAsrTranscriptionProvider.h"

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
using va::audio::TranscriptionResult;
using va::thirdparty::stt::TinyAsrOptions;
using va::thirdparty::stt::TinyAsrTranscriptionProvider;
using va::test::waitUntil;
using namespace std::chrono_literals;

namespace {

using Samples = std::vector<int16_t>;
constexpr int testSampleRate = 16000;
constexpr size_t frameSamples = 1600;   // a session's
constexpr const char* sentenceClip = "ls_4992-23283-0000.wav";
constexpr const char* sentenceText = "but the more forgetfulness had then prevailed the more powerful was the force of remembrance when she awoke";
constexpr const char* twoSentencesClip = "ls_672-122797-0002.wav";   // the library commits it in two parts
constexpr const char* twoSentencesText = "he did not think of the warm sun and of the fresh air he did not care for the little cottage children "
                                         "that ran about and prattled when they were in the woods looking for wild strawberries";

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
    void onPartialTranscription(const TranscriptionResult& result) override { add(_partials, result); }
    void onFinalTranscription(const TranscriptionResult& result) override { add(_finals, result); }

    std::vector<std::string> partials() const { return copy(_partials); }
    std::vector<std::string> finals() const { return copy(_finals); }

private:
    void add(std::vector<std::string>& texts, const TranscriptionResult& result) {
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

class TinyAsrTest : public testing::Test {
protected:
    void SetUp() override {
        options.modelDir = (va::test::modelsDirectory() / "tinyasr").string();
        options.idleTimeoutMs = 60000;   // a busy machine must not end an utterance early
        VA_REQUIRE_FILE(options.modelDir + "/en-es-it-pt.tzf.gz");
        VA_REQUIRE_FILE(std::string(VASDK_TEST_CLIPS_DIR) + "/" + sentenceClip);
        speech = readClip(sentenceClip);
        ASSERT_FALSE(speech.empty());
    }

    void load() {
        provider = std::make_unique<TinyAsrTranscriptionProvider>(options);
        provider->setAudioConfiguration(AudioConfig{testSampleRate, AudioFormat::SHORT, 1});
        provider->setTranscriptionResultListener(&listener);
        ASSERT_TRUE(provider->initializeTranscriptionProvider());
    }

    TranscriptionResult transcribe(const Samples& samples) {
        return provider->writeFullAudioData(bytes(samples), samples.size() * sizeof(int16_t));
    }

    void write(const Samples& samples) {
        for (size_t at = 0; at < samples.size(); at += frameSamples)
            provider->writeAudioData(bytes(samples) + at * sizeof(int16_t), std::min(frameSamples, samples.size() - at) * sizeof(int16_t));
    }

    TinyAsrOptions options;
    Listener listener;   // outlives the provider, which calls it
    std::unique_ptr<TinyAsrTranscriptionProvider> provider;
    Samples speech;
};

TEST_F(TinyAsrTest, TranscribesAnUtteranceInOneCall) {
    ASSERT_NO_FATAL_FAILURE(load());
    const auto result = transcribe(speech);
    EXPECT_EQ(words(result.text), sentenceText);
    EXPECT_GT(result.confidence, 0.5f);
    EXPECT_LE(result.confidence, 1.0f);
    ASSERT_EQ(result.languageTags.size(), 1u);
    EXPECT_EQ(result.languageTags[0].code, "en");

    ASSERT_EQ(result.words.size(), 18u);
    int64_t previousStart = 0;
    for (const auto& word : result.words) {
        EXPECT_GE(word.startTimeMs, previousStart) << word.text;
        EXPECT_GE(word.endTimeMs, word.startTimeMs) << word.text;
        previousStart = word.startTimeMs;
    }
    EXPECT_LE(result.endTimeMs, static_cast<int64_t>(speech.size()) * 1000 / testSampleRate + 100);
}

TEST_F(TinyAsrTest, FloatAudioGivesTheSameText) {
    ASSERT_NO_FATAL_FAILURE(load());
    provider->setAudioConfiguration(AudioConfig{testSampleRate, AudioFormat::FLOAT, 1});
    std::vector<float> samples(speech.size());
    std::transform(speech.begin(), speech.end(), samples.begin(), [](int16_t sample) { return static_cast<float>(sample) / 32768.0f; });
    EXPECT_EQ(words(provider->writeFullAudioData(reinterpret_cast<const uint8_t*>(samples.data()), samples.size() * sizeof(float)).text), sentenceText);
}

// "behavior", cut out of a sentence
TEST_F(TinyAsrTest, AWordSaidAloneIsHeardByTheSecondPass) {
    const Samples sentence = readClip("ls_4992-23283-0004.wav");
    ASSERT_GT(sentence.size(), 36800u);
    const Samples word(sentence.begin() + 29120, sentence.begin() + 36800);
    ASSERT_NO_FATAL_FAILURE(load());
    EXPECT_EQ(words(transcribe(word).text), "behavior");
    options.secondPassMaxAudioMs = 0;
    ASSERT_NO_FATAL_FAILURE(load());
    EXPECT_EQ(transcribe(word).text, "") << "the first pass hears it now: is the second still needed?";
}

TEST_F(TinyAsrTest, ALocaleUsesItsLanguage) {
    options.language = "en-US";
    ASSERT_NO_FATAL_FAILURE(load());
    EXPECT_EQ(words(transcribe(speech).text), sentenceText);
}

TEST_F(TinyAsrTest, StreamsPartialsThenOneFinalForSeveralSentences) {
    const Samples sentences = readClip(twoSentencesClip);
    ASSERT_FALSE(sentences.empty());
    ASSERT_NO_FATAL_FAILURE(load());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    const auto middle = sentences.begin() + static_cast<std::ptrdiff_t>(sentences.size() / 2);
    write(Samples(sentences.begin(), middle));
    ASSERT_TRUE(waitUntil([&] { return listener.partials().size() >= 1; }, 60s));
    write(Samples(middle, sentences.end()));
    provider->commitEndOfSpeech();
    provider->commitEndOfSpeech();   // the next utterance, with nothing said: its final comes after every one of the first's
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 2; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.partials().front().rfind("he did not", 0), 0u) << listener.partials().front();
    ASSERT_EQ(listener.finals().size(), 2u);
    EXPECT_EQ(listener.finals()[0], twoSentencesText);
    EXPECT_EQ(listener.finals()[1], "");
}

TEST_F(TinyAsrTest, AudioWrittenRightAfterACommitIsTheNextUtterance) {
    ASSERT_NO_FATAL_FAILURE(load());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    for (int i = 0; i < 2; ++i) {
        write(speech);
        provider->commitEndOfSpeech();
    }
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 2; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.finals(), (std::vector<std::string>{sentenceText, sentenceText}));
}

TEST_F(TinyAsrTest, FinalizesByItselfWhenTheAudioStops) {
    options.idleTimeoutMs = 200;
    ASSERT_NO_FATAL_FAILURE(load());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    write(speech);
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 1; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.finals()[0], sentenceText);
}

TEST_F(TinyAsrTest, ClearedAudioIsForgotten) {
    const Samples other = readClip(twoSentencesClip);
    ASSERT_FALSE(other.empty());
    ASSERT_NO_FATAL_FAILURE(load());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    write(other);
    ASSERT_TRUE(waitUntil([&] { return listener.partials().size() >= 1; }, 60s));
    provider->clearAudioBuffer();
    write(speech);
    provider->commitEndOfSpeech();
    provider->clearAudioBuffer();   // too late for the utterance committed: its final still comes
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 1; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.finals()[0], sentenceText);
}

TEST_F(TinyAsrTest, StartsAgainAfterAStop) {
    ASSERT_NO_FATAL_FAILURE(load());
    ASSERT_TRUE(provider->startTranscriptionProvider());
    write(speech);
    provider->stopTranscriptionProvider();
    ASSERT_TRUE(provider->startTranscriptionProvider());
    write(speech);
    provider->commitEndOfSpeech();
    ASSERT_TRUE(waitUntil([&] { return listener.finals().size() >= 1; }, 60s));
    provider->stopTranscriptionProvider();
    EXPECT_EQ(listener.finals(), std::vector<std::string>{sentenceText});
}

TEST_F(TinyAsrTest, SilenceGivesNoText) {
    ASSERT_NO_FATAL_FAILURE(load());
    for (const int seconds : {1, 3, 20}) EXPECT_EQ(transcribe(Samples(static_cast<size_t>(seconds * testSampleRate), 0)).text, "") << seconds << " s of silence";
    EXPECT_EQ(provider->writeFullAudioData(nullptr, 0).text, "");
}

TEST_F(TinyAsrTest, KeywordsAndHintsLeaveOtherSpeechAlone) {
    options.keywords = {"VASDK"};
    ASSERT_NO_FATAL_FAILURE(load());
    provider->setContextHints({"oil change", "VASDK", "Tuesday"});
    EXPECT_EQ(words(transcribe(speech).text), sentenceText);
}

TEST_F(TinyAsrTest, RefusesAudioThatIsNot16KilohertzMono) {
    ASSERT_NO_FATAL_FAILURE(load());
    for (const auto& config : {AudioConfig{8000, AudioFormat::SHORT, 1}, AudioConfig{testSampleRate, AudioFormat::SHORT, 2}}) {
        provider->setAudioConfiguration(config);
        EXPECT_FALSE(provider->startTranscriptionProvider()) << config.sampleRate << " Hz, " << config.channels << " channels";
        EXPECT_EQ(transcribe(speech).text, "");
    }
}

TEST_F(TinyAsrTest, RefusesALanguageThePackDoesNotHave) {
    options.modelDir += "/en-es-it-pt.tzf.gz";   // named, so not looked for by language
    options.language = "ja";
    EXPECT_FALSE(TinyAsrTranscriptionProvider(options).initializeTranscriptionProvider());
}

// No model needed
TEST(TinyAsrPackTest, IsFoundByTheLanguagesInItsName) {
    const va::test::UniqueTemporaryDirectory folder("vasdk_tinyasr");
    for (const char* name : {"fr-de.tzf.gz", "en-ru-uk.tzf.gz", "en-es-it-pt.tzf.gz", "zh.tzf", "zh.tzf.gz", "ja.txt", "ko.gz"}) std::ofstream(folder / name) << "";
    const auto pack = [&](const std::string& language) {
        return std::filesystem::path(TinyAsrTranscriptionProvider::packFor(folder.path().string(), language)).filename().string();
    };
    EXPECT_EQ(pack("de"), "fr-de.tzf.gz");
    EXPECT_EQ(pack("en"), "en-es-it-pt.tzf.gz") << "the first by name of the two that have it";
    EXPECT_EQ(pack("uk"), "en-ru-uk.tzf.gz");
    EXPECT_EQ(pack("fr-CA"), "fr-de.tzf.gz");
    EXPECT_EQ(pack("zh-Hant"), "zh.tzf") << "unpacked loads faster";
    EXPECT_EQ(pack("ja"), "") << "not a pack";
    EXPECT_EQ(pack("ko"), "") << "not a pack";
    EXPECT_EQ(pack("r"), "") << "part of a code";
    EXPECT_EQ(pack(""), "");
    const std::string named = (folder / "fr-de.tzf.gz").string();
    EXPECT_EQ(TinyAsrTranscriptionProvider::packFor(named, "en"), named) << "a pack named by its path";
}

TEST(TinyAsrPackTest, AMissingOrBrokenOneIsRefused) {
    const va::test::UniqueTemporaryDirectory folder("vasdk_tinyasr");
    TinyAsrOptions options;
    options.modelDir = (folder / "missing").string();
    TinyAsrTranscriptionProvider provider(options);
    EXPECT_FALSE(provider.initializeTranscriptionProvider());
    EXPECT_FALSE(provider.startTranscriptionProvider());
    EXPECT_EQ(provider.writeFullAudioData(nullptr, 0).text, "");

    std::ofstream(folder / "en.tzf") << "not a model";
    options.modelDir = folder.path().string();
    EXPECT_FALSE(TinyAsrTranscriptionProvider(options).initializeTranscriptionProvider());
}

} // namespace
