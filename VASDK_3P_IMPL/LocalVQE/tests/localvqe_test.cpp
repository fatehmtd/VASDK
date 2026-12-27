// LocalVqeEchoCancellationProvider: the same output whatever the size of the pieces and after a reset; a
// simulated echo goes and the user's voice stays; two at once don't mix; formats, files and thread counts
// it can't use are refused. How well it does on speech is measured by vasdk_eval_echo_localvqe. Skipped
// without the model.

#include "LocalVQE/LocalVqeEchoCancellationProvider.h"

#include "TestSupport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <random>
#include <thread>
#include <vector>

using va::audio::AudioConfig;
using va::audio::AudioFormat;
using va::thirdparty::echo::LocalVqeEchoCancellationProvider;
using va::thirdparty::echo::LocalVqeOptions;

namespace {

using Samples = std::vector<int16_t>;
constexpr int testSampleRate = 16000;
constexpr size_t frameSamples = 1600;   // a session's
constexpr size_t echoDelay = 1300;

// Syllables of a buzzing voice: a moving pitch and two moving resonances, with pauses.
Samples voice(double seconds, double pitch, unsigned seed) {
    std::mt19937 random(seed);
    std::uniform_real_distribution<double> around(0.7, 1.3);
    Samples samples(static_cast<size_t>(seconds * testSampleRate));
    double phase = 0, first = 0, second = 0, low = 0, tone = 1, open = 1;
    for (size_t i = 0; i < samples.size(); ++i) {
        const size_t inSyllable = i % 4000;
        if (inSyllable == 0) tone = around(random), open = around(random);
        phase += pitch * tone / testSampleRate;
        const double pulse = phase >= 1.0 ? 1.0 : 0.0;
        if (phase >= 1.0) phase -= 1.0;
        low = 0.96 * low + pulse;
        first += 2 * 3.14159265358979 * 600 * open / testSampleRate;
        second += 2 * 3.14159265358979 * 1700 * tone / testSampleRate;
        const double envelope = inSyllable < 3200 ? std::sin(3.14159265358979 * static_cast<double>(inSyllable) / 3200) : 0.0;
        samples[i] = static_cast<int16_t>(5000 * envelope * low * (std::cos(first) + 0.5 * std::cos(second)));
    }
    return samples;
}

// What the microphone hears: the user, and the speaker later, quieter and reflected by the room.
Samples heard(const Samples& user, const Samples& played) {
    Samples microphone(user);
    for (size_t i = 0; i < microphone.size(); ++i) {
        double echo = 0;
        for (const auto& [delay, gain] : {std::pair{echoDelay, 0.5}, std::pair{echoDelay + 170, 0.2}, std::pair{echoDelay + 610, 0.1}})
            if (i >= delay) echo += gain * played[i - delay];
        microphone[i] = static_cast<int16_t>(std::clamp(microphone[i] + echo, -32768.0, 32767.0));
    }
    return microphone;
}

Samples cancelled(LocalVqeEchoCancellationProvider& provider, const Samples& microphone, const Samples& played, size_t piece = frameSamples) {
    Samples output(microphone.size());
    for (size_t at = 0; at < microphone.size(); at += piece) {
        EXPECT_TRUE(provider.cancelEcho(reinterpret_cast<const char*>(&microphone[at]), reinterpret_cast<const char*>(&played[at]),
                                        reinterpret_cast<char*>(&output[at]), std::min(piece, microphone.size() - at)));
    }
    return output;
}

double decibels(const Samples& samples, size_t from, size_t to) {
    double energy = 1e-9;
    for (size_t i = from; i < to; ++i) energy += static_cast<double>(samples[i]) * samples[i];
    return 10 * std::log10(energy / static_cast<double>(to - from));
}

// How alike two signals are, 0 to 1, `late` being `lag` samples behind
double likeness(const Samples& reference, const Samples& late, size_t lag, size_t from) {
    double product = 0, one = 1e-9, other = 1e-9;
    for (size_t i = from; i + lag < late.size(); ++i) {
        product += static_cast<double>(reference[i]) * late[i + lag];
        one += static_cast<double>(reference[i]) * reference[i];
        other += static_cast<double>(late[i + lag]) * late[i + lag];
    }
    return product / std::sqrt(one * other);
}

class LocalVqe : public testing::Test {
protected:
    void SetUp() override {
        if (va::test::modelsDirectory().empty()) GTEST_SKIP() << "no models folder given (--vasdk-models-dir)";
        const auto model = va::test::modelsDirectory() / "localvqe.gguf";
        VA_REQUIRE_FILE(model);
        options.modelPath = model.string();
    }
    LocalVqeOptions options;
    const AudioConfig microphoneFormat{testSampleRate, AudioFormat::SHORT, 1};
};

TEST_F(LocalVqe, ThePiecesDontMatterAndAResetStartsAfresh) {
    LocalVqeEchoCancellationProvider provider(options);
    ASSERT_TRUE(provider.initialize(microphoneFormat));
    const Samples played = voice(2, 120, 1), microphone = heard(voice(2, 210, 2), played);
    const Samples whole = cancelled(provider, microphone, played, microphone.size());
    for (const size_t piece : {size_t{1}, size_t{37}, size_t{256}, frameSamples}) {
        provider.reset();
        EXPECT_EQ(cancelled(provider, microphone, played, piece), whole) << "in pieces of " << piece;
    }
}

TEST_F(LocalVqe, TheEchoGoes) {
    LocalVqeEchoCancellationProvider provider(options);
    ASSERT_TRUE(provider.initialize(microphoneFormat));
    const Samples played = voice(8, 120, 1), microphone = heard(Samples(played.size(), 0), played);
    const Samples output = cancelled(provider, microphone, played);
    const size_t learned = 3 * testSampleRate;
    EXPECT_LT(decibels(output, learned, output.size()), decibels(microphone, learned, microphone.size()) - 15);
}

TEST_F(LocalVqe, TheUserStays) {
    LocalVqeEchoCancellationProvider provider(options);
    ASSERT_TRUE(provider.initialize(microphoneFormat));
    const size_t learned = 3 * testSampleRate, latency = provider.getLatencySamples();
    const Samples user = voice(8, 210, 2), played = voice(8, 120, 1), silence(user.size(), 0);

    const Samples alone = cancelled(provider, user, silence);
    EXPECT_GT(likeness(user, alone, latency, testSampleRate), 0.95) << "nothing plays";
    EXPECT_NEAR(decibels(alone, testSampleRate, alone.size()), decibels(user, testSampleRate, user.size()), 2);

    provider.reset();
    const Samples microphone = heard(user, played), over = cancelled(provider, microphone, played);
    EXPECT_GT(likeness(user, over, latency, learned), likeness(user, microphone, 0, learned)) << "over the assistant";
}

TEST_F(LocalVqe, TwoAtOnceDontMix) {
    const Samples played = voice(3, 120, 1), other = voice(3, 150, 3);
    const Samples microphone = heard(voice(3, 210, 2), played), otherMicrophone = heard(voice(3, 90, 4), other);
    LocalVqeEchoCancellationProvider one(options), two(options);
    ASSERT_TRUE(one.initialize(microphoneFormat));
    ASSERT_TRUE(two.initialize(microphoneFormat));
    const Samples expected = cancelled(one, microphone, played), otherExpected = cancelled(two, otherMicrophone, other);
    one.reset();
    two.reset();
    Samples output, otherOutput;
    std::thread first([&] { output = cancelled(one, microphone, played); });
    std::thread second([&] { otherOutput = cancelled(two, otherMicrophone, other); });
    first.join();
    second.join();
    EXPECT_EQ(output, expected);
    EXPECT_EQ(otherOutput, otherExpected);
}

TEST_F(LocalVqe, WhatItCantUseIsRefused) {
    LocalVqeEchoCancellationProvider provider(options);
    EXPECT_FALSE(provider.initialize({48000, AudioFormat::SHORT, 1}));
    EXPECT_FALSE(provider.initialize({testSampleRate, AudioFormat::FLOAT, 1}));
    EXPECT_FALSE(provider.initialize({testSampleRate, AudioFormat::SHORT, 2}));
    int16_t sample = 0;
    char* bytes = reinterpret_cast<char*>(&sample);
    EXPECT_FALSE(provider.cancelEcho(bytes, bytes, bytes, 1)) << "never started";

    LocalVqeOptions tooManyThreads = options;
    tooManyThreads.threads = 99;
    EXPECT_FALSE(LocalVqeEchoCancellationProvider(tooManyThreads).initialize(microphoneFormat));

    const va::test::UniqueTemporaryDirectory folder;
    LocalVqeOptions wrongFile;
    EXPECT_FALSE(LocalVqeEchoCancellationProvider(wrongFile).initialize(microphoneFormat)) << "no path";
    wrongFile.modelPath = (folder / "other.gguf").string();
    EXPECT_FALSE(LocalVqeEchoCancellationProvider(wrongFile).initialize(microphoneFormat)) << "no file";
    std::ofstream(wrongFile.modelPath) << "GGUF, but not one of theirs";
    EXPECT_FALSE(LocalVqeEchoCancellationProvider(wrongFile).initialize(microphoneFormat)) << "another file";
}

} // namespace
