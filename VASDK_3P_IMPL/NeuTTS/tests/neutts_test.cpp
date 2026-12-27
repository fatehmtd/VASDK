// NeuTTS Mini 1 through NeuttsVoiceSynthesisProvider, at the pipeline's 16 kHz int16: a sentence
// comes out as speech of a sane length (and as neutts_test.wav, to listen to), a cancel mid-sentence
// stops the audio and a reply sent right after it is said, a reply part in another voice is spoken, a
// part at speed 1.5 is about a third shorter, a reply longer than libneutts's 30 s a call is said whole
// in pieces, Japanese is spoken with its dictionary, and a voice made from a recording speaks.
// Skipped without the model: VASDK_3P_IMPL/cmake/DownloadNeuttsModels.cmake fetches it; Japanese and
// cloning are skipped without their opt-in downloads (VASDK_DOWNLOAD_NEUTTS_JAPANESE, _CLONING).

#include "NeuTTS/NeuttsVoiceSynthesisProvider.hpp"

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr int testSampleRate = 16000;

constexpr auto synthesisTimeout = std::chrono::minutes(2);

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
    file.write("fmt ", 4); u32(16); u16(1); u16(1); u32(testSampleRate); u32(testSampleRate * 2); u16(2); u16(16);
    file.write("data", 4); u32(bytes);
    file.write(reinterpret_cast<const char*>(pcm.data()), bytes);
}

using Provider = va::thirdparty::tts::NeuttsVoiceSynthesisProvider;

std::unique_ptr<Provider> startProvider(va::thirdparty::tts::NeuttsVoiceSynthesisOptions options, Collector& collector) {
    options.modelDir    = va::test::modelsDirectory().string();
    options.prebufferMs = 0;
    auto provider = std::make_unique<Provider>(options);
    va::audio::AudioConfig config;
    config.sampleRate = testSampleRate;
    config.channels   = 1;
    config.format     = va::audio::AudioFormat::SHORT;
    provider->setAudioConfiguration(config);
    provider->setVoiceSynthesisResultListener(&collector);
    if (!provider->startVoiceSynthesisProvider()) return nullptr;
    return provider;
}

/// Says `text` in `style` and waits for it: its samples, empty if it failed.
std::vector<int16_t> say(Provider& provider, Collector& collector, const std::string& text,
                         const va::audio::SpeechStyle& style = {}) {
    const size_t before = collector.sampleCount();
    const int    done   = collector.completed();
    if (!provider.synthesizeStyledSpeech(text, style)) return {};
    if (!va::test::waitUntil([&] { return collector.completed() != done; }, synthesisTimeout)) return {};
    if (collector.completed() != done + 1) return {};
    std::lock_guard<std::mutex> lock(collector.mutex);
    return std::vector<int16_t>(collector.samples.begin() + static_cast<std::ptrdiff_t>(before), collector.samples.end());
}

class NeuttsTest : public testing::Test {
protected:
    void SetUp() override {
        const auto models = va::test::modelsDirectory();
        VA_REQUIRE_FILE(models / "neutts-backbone-q8_0.gguf");
        VA_REQUIRE_FILE(models / "voices" / "voices.json");
        provider = startProvider({}, collector);
        ASSERT_TRUE(provider) << "the model and the default voice open";
    }
    void TearDown() override {
        if (provider) provider->stopVoiceSynthesisProvider();
    }

    Collector collector;
    std::unique_ptr<Provider> provider;
};

TEST_F(NeuttsTest, SpeaksASentenceAtThePipelineRate) {
    ASSERT_TRUE(provider->synthesizeSpeech("Your car is ready. It costs $120, and you can pick it up at 5 pm."));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.completed() != 0; }, synthesisTimeout));
    ASSERT_EQ(collector.completed(), 1) << "the sentence completes without an error";
    const double seconds = double(collector.samples.size()) / testSampleRate;
    writeWav("neutts_test.wav", collector.samples);
    EXPECT_GT(seconds, 2.0) << "speech for the whole sentence";
    EXPECT_LT(seconds, 15.0);
    EXPECT_GT(rootMeanSquare(collector.samples), 0.005) << "not silence";
}

TEST_F(NeuttsTest, CancelStopsTheAudioAndTheNextReplyIsSaid) {
    ASSERT_TRUE(provider->synthesizeSpeech(
        "This is a long sentence that keeps going, so that the cancel arrives while it is still being spoken aloud."));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.sampleCount() > 0; }, synthesisTimeout)) << "audio starts";
    provider->cancelSynthesis();

    std::this_thread::sleep_for(std::chrono::milliseconds(500));   // fixed wait: the cancel lands
    const size_t afterCancel = collector.sampleCount();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));   // fixed wait: checks that no audio comes
    EXPECT_EQ(collector.sampleCount(), afterCancel) << "no audio once the cancel has landed";
    EXPECT_EQ(collector.completed(), 0) << "a cancelled sequence isn't reported as said";

    // A reply sent right after a cancel is said.
    ASSERT_TRUE(provider->synthesizeSpeech("Sorry, go ahead."));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.completed() != 0; }, synthesisTimeout));
    ASSERT_EQ(collector.completed(), 1);
    EXPECT_GT(collector.sampleCount() - afterCancel, size_t(testSampleRate / 2));
}

TEST_F(NeuttsTest, SpeaksAPartInAnotherVoice) {
    va::audio::SpeechStyle style;
    style.voice = "oscar";
    ASSERT_TRUE(provider->synthesizeStyledSpeech("Hello from another voice.", style));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.completed() != 0; }, synthesisTimeout));
    ASSERT_EQ(collector.completed(), 1);
    EXPECT_GT(rootMeanSquare(collector.samples), 0.005);
}

TEST_F(NeuttsTest, SpeaksAPartFasterAtTheSpeedAsked) {
    const std::string sentence = "Your appointment is on Tuesday morning at half past nine.";
    const auto usual = say(*provider, collector, sentence);
    va::audio::SpeechStyle faster;
    faster.speed = 1.5f;
    const auto quick = say(*provider, collector, sentence, faster);
    ASSERT_FALSE(usual.empty());
    ASSERT_FALSE(quick.empty());
    const double ratio = double(quick.size()) / double(usual.size());
    EXPECT_GT(ratio, 0.5) << "about 1 / 1.5 as long";
    EXPECT_LT(ratio, 0.8);
    EXPECT_GT(rootMeanSquare(quick), 0.005);
}

TEST_F(NeuttsTest, SaysAReplyLongerThanOneCallInPieces) {
    std::string reply;
    for (int i = 0; i < 10; ++i)
        reply += "The garage is open from eight in the morning until six in the evening, Monday to Saturday. ";
    const auto audio = say(*provider, collector, reply);
    ASSERT_FALSE(audio.empty()) << "the whole reply completes without an error";
    EXPECT_GT(double(audio.size()) / testSampleRate, 30.0) << "more than libneutts's 30 s a call";
}

TEST_F(NeuttsTest, SkipsTextItsVoiceCannotSayAndKeepsSpeaking) {
    // The English voice finds nothing to say in Japanese: the reply completes, silent, instead of failing.
    ASSERT_TRUE(provider->synthesizeSpeech("昔々、小さな狐が光る赤いりんごを見つけました。"));
    ASSERT_TRUE(va::test::waitUntil([&] { return collector.completed() != 0; }, synthesisTimeout));
    ASSERT_EQ(collector.completed(), 1) << "completed, not an error";
    EXPECT_EQ(collector.sampleCount(), 0u);
    const auto next = say(*provider, collector, "Hello again.");
    ASSERT_FALSE(next.empty()) << "the voice still speaks the next reply";
    EXPECT_GT(rootMeanSquare(next), 0.005);
}

TEST(NeuttsJapaneseTest, SpeaksJapaneseWithItsDictionary) {
    const auto models = va::test::modelsDirectory();
    VA_REQUIRE_FILE(models / "neutts-backbone-q8_0.gguf");
    VA_REQUIRE_FILE(models / "japanese" / "sys.dic");
    Collector collector;
    va::thirdparty::tts::NeuttsVoiceSynthesisOptions options;
    options.voice = "haruka";
    auto provider = startProvider(options, collector);
    ASSERT_TRUE(provider);
    const auto audio = say(*provider, collector, "ご予約ありがとうございます。");
    ASSERT_FALSE(audio.empty());
    EXPECT_GT(double(audio.size()) / testSampleRate, 1.0);
    EXPECT_GT(rootMeanSquare(audio), 0.005);
}

TEST(NeuttsCloningTest, AVoiceMadeFromARecordingSpeaks) {
    const auto models = va::test::modelsDirectory();
    VA_REQUIRE_FILE(models / "neutts-backbone-q8_0.gguf");
    VA_REQUIRE_FILE(models / "neutts-voice-encoder-q8_0.gguf");
    const std::string transcript = "Hello, this is my own voice, recorded for the assistant to speak with.";

    // The recording: a stock voice saying the transcript.
    Collector recorder;
    auto stock = startProvider({}, recorder);
    ASSERT_TRUE(stock);
    const auto recording = say(*stock, recorder, transcript);
    ASSERT_FALSE(recording.empty());
    stock->stopVoiceSynthesisProvider();
    va::test::UniqueTemporaryDirectory folder{"vasdk_neutts_clone"};
    const auto recordingPath = folder.path() / "me.wav";
    writeWav(recordingPath.string(), recording);

    Collector collector;
    va::thirdparty::tts::NeuttsVoiceSynthesisOptions options;
    options.cloneAudio      = recordingPath.string();
    options.cloneTranscript = transcript;
    auto cloned = startProvider(options, collector);
    ASSERT_TRUE(cloned) << "the voice is made and opens";
    EXPECT_TRUE(std::filesystem::exists(recordingPath.string() + ".mtv")) << "written beside the recording";
    const auto audio = say(*cloned, collector, "Your car will be ready this afternoon.");
    ASSERT_FALSE(audio.empty());
    EXPECT_GT(rootMeanSquare(audio), 0.005);
}

} // namespace
