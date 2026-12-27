// NetLipSyncProvider: the same shapes whatever the size of the pieces and after a reset, at other sample
// rates too; weights that share out one mouth; a closed mouth in silence; a file that isn't the model is
// refused. How right the shapes are is measured on labelled speech (vasdk_eval_lipsync_*). Skipped without the model.

#include "LipSyncNet/NetLipSyncProvider.h"

#include <VASDK/QueuedVoiceSynthesisProvider.h>   // StreamResampler

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <numeric>
#include <vector>

using va::audio::visemeCount;
using va::audio::Viseme;
using va::audio::VisemeWeights;
using va::thirdparty::lipsync::LipSyncNetOptions;
using va::thirdparty::lipsync::NetLipSyncProvider;

namespace {

constexpr int testSampleRate = 16000;

// Two seconds of a buzz whose tone moves, with a gap in the middle: enough for the shapes to change.
std::vector<float> buzz() {
    std::vector<float> samples(2 * testSampleRate);
    double low = 0, high = 0;
    for (size_t i = 0; i < samples.size(); ++i) {
        const double at = static_cast<double>(i) / testSampleRate, pulse = i % 128 == 0 ? 1.0 : 0.0;
        low = 0.95 * low + pulse;
        high += (500 + 1500 * std::fabs(std::sin(3 * at))) * 2 * 3.14159265358979 / testSampleRate;
        samples[i] = at > 0.9 && at < 1.1 ? 0.0f : static_cast<float>(0.3 * low * std::cos(high));
    }
    return samples;
}

std::vector<VisemeWeights> shapesOf(NetLipSyncProvider& provider, const std::vector<float>& samples, size_t piece) {
    std::vector<VisemeWeights> shapes;
    for (size_t at = 0; at < samples.size(); at += piece) {
        const auto more = provider.process(samples.data() + at, std::min(piece, samples.size() - at));
        shapes.insert(shapes.end(), more.begin(), more.end());
    }
    return shapes;
}

double furthest(const std::vector<VisemeWeights>& some, const std::vector<VisemeWeights>& others) {
    double most = 0;
    for (size_t step = 0; step < std::min(some.size(), others.size()); ++step)
        for (size_t i = 0; i < visemeCount; ++i) most = std::max<double>(most, std::fabs(some[step][i] - others[step][i]));
    return most;
}

class LipSyncNet : public testing::Test {
protected:
    void SetUp() override {
        if (va::test::modelsDirectory().empty()) GTEST_SKIP() << "no models folder given (--vasdk-models-dir)";
        const auto model = std::filesystem::path(va::test::modelsDirectory()) / "lipsync_net.onnx";
        VA_REQUIRE_FILE(model);
        options.modelPath = model.string();
    }
    LipSyncNetOptions options;
};

} // namespace

TEST_F(LipSyncNet, ThePiecesDontMatterAndAResetStartsAfresh) {
    NetLipSyncProvider provider(options);
    ASSERT_TRUE(provider.initialize({testSampleRate, va::audio::AudioFormat::SHORT, 1}));
    const auto samples = buzz();
    const auto whole = shapesOf(provider, samples, samples.size());
    ASSERT_EQ(whole.size(), samples.size() / (testSampleRate / 1000 * provider.frameStepMs()));
    EXPECT_GT(provider.latencyMs(), 0);
    for (const auto& shape : whole) EXPECT_NEAR(std::accumulate(shape.begin(), shape.end(), 0.0f), 1.0f, 1e-3f);
    for (const size_t piece : {size_t{37}, size_t{320}, size_t{5000}}) {
        provider.process(samples.data(), 9000);   // the reply before, cut off
        provider.reset();
        const auto pieces = shapesOf(provider, samples, piece);
        ASSERT_EQ(pieces.size(), whole.size()) << "pieces of " << piece;
        EXPECT_LT(furthest(pieces, whole), 1e-3) << "pieces of " << piece;
        provider.reset();
    }
}

TEST_F(LipSyncNet, HearsTheSameAtOtherRates) {
    NetLipSyncProvider provider(options);
    ASSERT_TRUE(provider.initialize({testSampleRate, va::audio::AudioFormat::SHORT, 1}));
    const auto samples = buzz();
    const auto expected = shapesOf(provider, samples, 1600);
    for (const int rate : {24000, 48000}) {
        va::audio::StreamResampler resampler;
        resampler.reset(testSampleRate, rate);
        std::vector<float> faster;
        resampler.process(samples.data(), samples.size(), faster);
        resampler.flush(faster);
        NetLipSyncProvider other(options);
        ASSERT_TRUE(other.initialize({rate, va::audio::AudioFormat::SHORT, 1}));
        const auto shapes = shapesOf(other, faster, static_cast<size_t>(rate / 10));
        ASSERT_NEAR(static_cast<double>(shapes.size()), static_cast<double>(expected.size()), 1.0) << rate << " Hz";
        double difference = 0;
        for (size_t step = 0; step < std::min(shapes.size(), expected.size()); ++step)
            for (size_t i = 0; i < visemeCount; ++i) difference += std::fabs(shapes[step][i] - expected[step][i]);
        EXPECT_LT(difference / static_cast<double>(expected.size()), 0.3) << rate << " Hz: of 2, the most two mouths can differ";
    }
}

TEST_F(LipSyncNet, SilenceKeepsTheMouthClosed) {
    NetLipSyncProvider provider(options);
    ASSERT_TRUE(provider.initialize({24000, va::audio::AudioFormat::SHORT, 1}));
    const auto shapes = shapesOf(provider, std::vector<float>(24000, 0.0f), 2400);
    ASSERT_FALSE(shapes.empty());
    for (const auto& shape : shapes) EXPECT_GT(shape[static_cast<size_t>(Viseme::Silence)], 0.8f);
}

// The net alone goes on with the last sound for up to 0.4 s of it.
TEST_F(LipSyncNet, TheMouthClosesWhenTheVoiceStopsDead) {
    NetLipSyncProvider provider(options);
    ASSERT_TRUE(provider.initialize({testSampleRate, va::audio::AudioFormat::SHORT, 1}));
    const int step = provider.frameStepMs(), latency = provider.latencyMs();
    for (int stopMs = 300; stopMs <= 800; stopMs += 50) {
        auto samples = buzz();
        std::fill(samples.begin() + stopMs * testSampleRate / 1000, samples.end(), 0.0f);
        const auto shapes = shapesOf(provider, samples, 1600);
        for (size_t i = static_cast<size_t>((stopMs + 2 * latency) / step) + 1; i < shapes.size(); ++i)
            ASSERT_GT(shapes[i][static_cast<size_t>(Viseme::Silence)], 0.99f)
                << static_cast<int>(i) * step - latency - stopMs << " ms after a stop at " << stopMs;
        provider.reset();
    }
}

TEST(LipSyncNetFile, RefusesWhatIsntTheModel) {
    NetLipSyncProvider none({"no/such/lipsync_net.onnx"});
    EXPECT_FALSE(none.initialize({testSampleRate, va::audio::AudioFormat::SHORT, 1}));
    EXPECT_TRUE(none.process(std::vector<float>(testSampleRate).data(), testSampleRate).empty());

    const va::test::UniqueTemporaryDirectory folder;
    const auto path = folder.path() / "lipsync_net.onnx";
    std::ofstream(path) << "not a model";
    EXPECT_FALSE(NetLipSyncProvider({path.string()}).initialize({testSampleRate, va::audio::AudioFormat::SHORT, 1}));
}
