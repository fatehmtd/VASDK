// The silence Pocket makes before the first word is dropped, however the audio is cut into chunks.

#include "PocketTTS/impl/LeadingSilence.hpp"

#include <gtest/gtest.h>

#include <vector>

using va::thirdparty::tts::LeadingSilence;

namespace {

std::vector<float> trimmedInChunks(const std::vector<float>& audio, size_t chunkSize) {
    LeadingSilence silence;
    std::vector<float> played;
    for (size_t start = 0; start < audio.size(); start += chunkSize) {
        const auto end = std::min(audio.size(), start + chunkSize);
        const auto chunk = silence.trim({audio.begin() + start, audio.begin() + end});
        played.insert(played.end(), chunk.begin(), chunk.end());
    }
    return played;
}

TEST(LeadingSilence, KeepsOnlyTheEndOfALongSilence) {
    std::vector<float> audio(24000, 0.002f);
    audio.insert(audio.end(), 5000, 0.5f);
    for (const size_t chunkSize : {size_t{1000}, size_t{5760}, audio.size()}) {
        const auto played = trimmedInChunks(audio, chunkSize);
        ASSERT_EQ(played.size(), LeadingSilence::kKeptSamples + 5000) << "in chunks of " << chunkSize;
        EXPECT_FLOAT_EQ(played[LeadingSilence::kKeptSamples - 1], 0.002f);
        EXPECT_FLOAT_EQ(played[LeadingSilence::kKeptSamples], 0.5f);
    }
}

TEST(LeadingSilence, KeepsAShortSilenceAndThePausesAfterTheFirstWord) {
    std::vector<float> audio(1000, 0.0f);
    audio.insert(audio.end(), 100, 0.5f);
    audio.insert(audio.end(), 30000, 0.0f);
    audio.insert(audio.end(), 100, 0.5f);
    EXPECT_EQ(trimmedInChunks(audio, 700), audio);
}

TEST(LeadingSilence, SaysNothingForSilenceAlone) {
    LeadingSilence silence;
    EXPECT_TRUE(silence.trim(std::vector<float>(48000, 0.0f)).empty());
    EXPECT_FALSE(silence.spoken());
}

} // namespace
