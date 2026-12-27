// timeStretch (QueuedVoiceSynthesisProvider.h): another pace keeps the pitch, the length follows the
// speed, the level stays, and a speed of 0 or 1 or a too-short input comes back unchanged.

#include <VASDK/QueuedVoiceSynthesisProvider.h>

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

namespace {

constexpr int    modelSampleRate = 16000;
constexpr double toneHertz       = 200.0;   // Hz, a voice's pitch

std::vector<float> tone(double seconds) {
    std::vector<float> samples(static_cast<size_t>(seconds * modelSampleRate));
    for (size_t i = 0; i < samples.size(); ++i)
        samples[i] = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * toneHertz * i / modelSampleRate));
    return samples;
}

/// Upward zero crossings a second, in the middle half (away from the edges): the pitch.
double pitchOf(const std::vector<float>& samples) {
    const size_t begin = samples.size() / 4, end = samples.size() * 3 / 4;
    int crossings = 0;
    for (size_t i = begin + 1; i < end; ++i)
        if (samples[i - 1] < 0 && samples[i] >= 0) ++crossings;
    return crossings * static_cast<double>(modelSampleRate) / static_cast<double>(end - begin);
}

double peakOf(const std::vector<float>& samples) {
    double peak = 0;
    for (float sample : samples) peak = std::max(peak, static_cast<double>(std::abs(sample)));
    return peak;
}

} // namespace

TEST(TimeStretch, FasterIsShorterAtTheSamePitch) {
    const auto input  = tone(2.0);
    const auto output = va::audio::timeStretch(input.data(), input.size(), modelSampleRate, 1.25f);
    EXPECT_NEAR(static_cast<double>(output.size()), input.size() / 1.25, 2.0);
    EXPECT_NEAR(pitchOf(output), toneHertz, toneHertz * 0.03);
    EXPECT_NEAR(peakOf(output), 0.5, 0.08);
}

TEST(TimeStretch, SlowerIsLongerAtTheSamePitch) {
    const auto input  = tone(2.0);
    const auto output = va::audio::timeStretch(input.data(), input.size(), modelSampleRate, 0.8f);
    EXPECT_NEAR(static_cast<double>(output.size()), input.size() / 0.8, 2.0);
    EXPECT_NEAR(pitchOf(output), toneHertz, toneHertz * 0.03);
    EXPECT_NEAR(peakOf(output), 0.5, 0.08);
}

TEST(TimeStretch, SpeedIsClampedToHalfAndDouble) {
    const auto input = tone(1.0);
    EXPECT_NEAR(static_cast<double>(va::audio::timeStretch(input.data(), input.size(), modelSampleRate, 5.0f).size()),
                input.size() / 2.0, 2.0);
    EXPECT_NEAR(static_cast<double>(va::audio::timeStretch(input.data(), input.size(), modelSampleRate, 0.1f).size()),
                input.size() / 0.5, 2.0);
}

TEST(TimeStretch, UsualPaceAndShortInputAreUnchanged) {
    const auto input = tone(1.0);
    EXPECT_EQ(va::audio::timeStretch(input.data(), input.size(), modelSampleRate, 0.0f), input);
    EXPECT_EQ(va::audio::timeStretch(input.data(), input.size(), modelSampleRate, 1.0f), input);
    const std::vector<float> blip(input.begin(), input.begin() + 100);
    EXPECT_EQ(va::audio::timeStretch(blip.data(), blip.size(), modelSampleRate, 1.5f), blip);
}
