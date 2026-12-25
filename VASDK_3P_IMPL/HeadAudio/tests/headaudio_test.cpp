// HeadAudioLipSyncProvider: the shapes the original JavaScript gives for the same signal; the same
// shapes whatever the size of the pieces and after a reset; the same sounds at 24 and 48 kHz;
// a closed mouth in silence; options that take effect.

#include "HeadAudio/HeadAudioLipSyncProvider.h"
#include "golden.h"

#include <VASDK/QueuedVoiceSynthesisProvider.h>   // StreamResampler

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using va::audio::kVisemeCount;
using va::audio::Viseme;
using va::audio::VisemeWeights;
using va::thirdparty::lipsync::HeadAudioLipSyncProvider;
using va::thirdparty::lipsync::HeadAudioOptions;

namespace {

constexpr double kPi = 3.14159265358979323846;

// generate.mjs's signal: 16 segments of 150 ms, pulses (voice) and noise (hiss) through two resonances.
std::vector<float> signal() {
    struct Segment { double first, second, voice, hiss; };
    constexpr Segment segments[] = {{0, 0, 0, 0}, {730, 1090, 1, 0}, {270, 2290, 1, 0}, {300, 870, 1, 0}, {0, 0, 0, 0.02}, {4500, 6500, 0, 1},
        {570, 840, 1, 0}, {250, 1000, 0.15, 0}, {530, 1840, 1, 0}, {2500, 4000, 0, 1}, {0, 0, 0, 0}, {660, 1720, 1, 0},
        {1400, 7000, 0, 0.4}, {440, 1020, 1, 0}, {300, 2700, 0.5, 0.2}, {0, 0, 0, 0}};
    std::vector<float> samples;
    int64_t seed = 1;
    for (const Segment& segment : segments) {
        const double c1 = 2 * 0.97 * std::cos(2 * kPi * segment.first / 16000), c2 = 2 * 0.95 * std::cos(2 * kPi * segment.second / 16000);
        double a1 = 0, a2 = 0, b1 = 0, b2 = 0;
        for (int i = 0; i < 2400; ++i) {
            seed = seed * 16807 % 2147483647;
            const double x = segment.voice * (samples.size() % 128 == 0 ? 1 : 0) + segment.hiss * 0.1 * (seed / 1073741823.5 - 1);
            const double a = x + c1 * a1 - 0.97 * 0.97 * a2;
            a2 = a1;
            a1 = a;
            const double b = 0.1 * a + c2 * b1 - 0.95 * 0.95 * b2;
            b2 = b1;
            b1 = b;
            samples.push_back(static_cast<float>(0.08 * b));
        }
    }
    return samples;
}

std::vector<VisemeWeights> shapesOf(HeadAudioLipSyncProvider& provider, const std::vector<float>& samples, size_t piece) {
    std::vector<VisemeWeights> shapes;
    for (size_t at = 0; at < samples.size(); at += piece) {
        const auto more = provider.process(samples.data() + at, std::min(piece, samples.size() - at));
        shapes.insert(shapes.end(), more.begin(), more.end());
    }
    return shapes;
}

std::vector<VisemeWeights> shapesOf(const std::vector<float>& samples, int sampleRate = 16000, HeadAudioOptions options = {}) {
    HeadAudioLipSyncProvider provider(options);
    EXPECT_TRUE(provider.initialize({sampleRate, va::audio::AudioFormat::SHORT, 1}));
    return shapesOf(provider, samples, samples.size());
}

float weight(const VisemeWeights& shape, Viseme viseme) { return shape[static_cast<size_t>(viseme)]; }

Viseme strongest(const VisemeWeights& shape) {
    return static_cast<Viseme>(std::max_element(shape.begin(), shape.end()) - shape.begin());
}

} // namespace

TEST(HeadAudio, MatchesTheOriginal) {
    const std::map<std::string, Viseme> names = {{"AA", Viseme::AA}, {"E", Viseme::E}, {"I", Viseme::I}, {"O", Viseme::O},
        {"U", Viseme::U}, {"PP", Viseme::PP}, {"SS", Viseme::SS}, {"TH", Viseme::TH}, {"DD", Viseme::DD}, {"FF", Viseme::FF},
        {"KK", Viseme::KK}, {"NN", Viseme::NN}, {"RR", Viseme::RR}, {"CH", Viseme::CH}};
    const auto shapes = shapesOf(signal());
    ASSERT_EQ(shapes.size(), std::size(kGoldenShapes));
    for (size_t step = 0; step < shapes.size(); ++step) {
        VisemeWeights expected{};
        float moving = 0.0f;
        std::istringstream line(kGoldenShapes[step]);
        for (std::string name; line >> name;) {
            int thousandths = 0;
            line >> thousandths;
            expected[static_cast<size_t>(names.at(name))] = thousandths / 1000.0f;
            moving += thousandths / 1000.0f;
        }
        expected[static_cast<size_t>(Viseme::Silence)] = 1.0f - moving;
        for (size_t i = 0; i < kVisemeCount; ++i) EXPECT_NEAR(shapes[step][i], expected[i], 0.002f) << "step " << step << ", viseme " << i;
    }
}

TEST(HeadAudio, ThePiecesDontMatterAndAResetStartsAfresh) {
    const auto samples = signal();
    const auto whole = shapesOf(samples);
    HeadAudioLipSyncProvider provider;
    ASSERT_TRUE(provider.initialize({16000, va::audio::AudioFormat::SHORT, 1}));
    for (const size_t piece : {size_t{1}, size_t{37}, size_t{320}, size_t{5000}}) {
        provider.process(samples.data(), 9000);   // the reply before, cut off mid-sound
        provider.reset();
        EXPECT_EQ(shapesOf(provider, samples, piece), whole) << "pieces of " << piece;
    }
}

TEST(HeadAudio, HearsTheSameAtOtherRates) {
    const auto samples = signal();
    const auto expected = shapesOf(samples);
    for (const int rate : {24000, 48000}) {
        va::audio::StreamResampler resampler;
        resampler.reset(16000, rate);
        std::vector<float> faster;
        resampler.process(samples.data(), samples.size(), faster);
        resampler.flush(faster);
        const auto shapes = shapesOf(faster, rate);
        ASSERT_NEAR(static_cast<double>(shapes.size()), static_cast<double>(expected.size()), 1.0) << rate << " Hz: one shape per 16 ms";
        size_t same = 0;
        for (size_t i = 0; i < std::min(shapes.size(), expected.size()); ++i) same += strongest(shapes[i]) == strongest(expected[i]);
        // Made-up sounds lie between the model's: resampling tips some of them to a neighbour.
        EXPECT_GE(same, expected.size() * 6 / 10) << rate << " Hz";
    }
}

TEST(HeadAudio, SilenceKeepsTheMouthClosed) {
    for (const auto& shape : shapesOf(std::vector<float>(16000, 0.0f))) {
        EXPECT_FLOAT_EQ(weight(shape, Viseme::Silence), 1.0f);
    }
}

TEST(HeadAudio, ItsDelayFollowsTheHoldAndTheRamp) {
    EXPECT_EQ(HeadAudioLipSyncProvider().latencyMs(), 140) << "measured on the evaluation set";
    HeadAudioOptions quick;
    quick.minimumHoldMs = 0;
    quick.rampMs = 20;
    EXPECT_LT(HeadAudioLipSyncProvider(quick).latencyMs(), 100);
    HeadAudioOptions slow;
    slow.minimumHoldMs = 240;
    EXPECT_GT(HeadAudioLipSyncProvider(slow).latencyMs(), 140);
}

TEST(HeadAudio, OptionsTakeEffect) {
    HeadAudioOptions shut;
    shut.gateOpenDb = 40.0f;
    for (const auto& shape : shapesOf(signal(), 16000, shut)) EXPECT_FLOAT_EQ(weight(shape, Viseme::Silence), 1.0f) << "the gate never opens";

    HeadAudioOptions strong;
    strong.strength = 2.0f;
    float most = 0.0f;
    for (const auto& shape : shapesOf(signal(), 16000, strong)) {
        for (const float value : shape) {
            EXPECT_LE(value, 1.0f);
            most = std::max(most, value);
        }
    }
    EXPECT_FLOAT_EQ(most, 1.0f);
}

TEST(HeadAudio, RefusesNoSampleRate) {
    HeadAudioLipSyncProvider provider;
    EXPECT_FALSE(provider.initialize({0, va::audio::AudioFormat::SHORT, 1}));
}
