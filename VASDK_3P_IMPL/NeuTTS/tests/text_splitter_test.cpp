// neutts::splitText: short text stays whole; long text is cut at sentence ends first, then clauses,
// then spaces, then anywhere (unspaced CJK), every piece within the limit; decimals and times stay
// whole; nothing is lost but the spaces at the cuts.

#include "NeuTTS/NeuttsTextSplitter.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using va::thirdparty::tts::neutts::splitText;

namespace {

std::string withoutSpaces(const std::string& text) {
    std::string out;
    for (char c : text) if (c != ' ') out += c;
    return out;
}

std::string joined(const std::vector<std::string>& pieces) {
    std::string out;
    for (const auto& piece : pieces) out += piece;
    return out;
}

bool anyPieceHas(const std::vector<std::string>& pieces, const std::string& part) {
    for (const auto& piece : pieces) if (piece.find(part) != std::string::npos) return true;
    return false;
}

} // namespace

TEST(NeuttsTextSplitter, ShortTextStaysWholeAndTrimmed) {
    EXPECT_EQ(splitText("  Your table is booked for 7:30 pm.  "), std::vector<std::string>{"Your table is booked for 7:30 pm."});
    EXPECT_TRUE(splitText("   ").empty());
}

TEST(NeuttsTextSplitter, CutsAtTheSentenceEndNearestTheMiddle) {
    EXPECT_EQ(splitText("One two. Three four. Five six.", 15),
              (std::vector<std::string>{"One two.", "Three four.", "Five six."}));
}

TEST(NeuttsTextSplitter, ThenAtClausesThenSpaces) {
    EXPECT_EQ(splitText("red apples, green pears", 15), (std::vector<std::string>{"red apples,", "green pears"}));
    EXPECT_EQ(splitText("red apples green pears", 15), (std::vector<std::string>{"red apples", "green pears"}));
}

TEST(NeuttsTextSplitter, DecimalsAndTimesAreNotBreaks) {
    const auto pieces = splitText("pi is 3.14 and it is 10:30 now", 16);
    EXPECT_GT(pieces.size(), 1u);
    EXPECT_TRUE(anyPieceHas(pieces, "3.14"));
    EXPECT_TRUE(anyPieceHas(pieces, "10:30"));
}

TEST(NeuttsTextSplitter, UnspacedCjkIsCutBetweenCharactersWithinTheLimit) {
    std::string japanese;
    for (int i = 0; i < 40; ++i) japanese += "\xE3\x81\x82";   // あ: 3 bytes, weight 3; 120 in all
    const auto pieces = splitText(japanese, 30);
    EXPECT_GE(pieces.size(), 4u);
    for (const auto& piece : pieces) {
        EXPECT_EQ(piece.size() % 3, 0u);   // whole characters
        EXPECT_LE(piece.size(), 30u);      // 10 characters, weight 30, at most
    }
    EXPECT_EQ(joined(pieces), japanese);
}

TEST(NeuttsTextSplitter, ALongReplyIsCutWithinTheDefaultLimitAndNothingIsLost) {
    std::string reply;
    for (int i = 0; i < 30; ++i) reply += "This is sentence number " + std::to_string(i) + ", which goes on a little. ";
    const auto pieces = splitText(reply);
    EXPECT_GT(pieces.size(), 1u);
    for (const auto& piece : pieces) {
        EXPECT_LE(piece.size(), va::thirdparty::tts::neutts::kMaxTextWeight);
        EXPECT_EQ(piece.back(), '.');   // every cut at a sentence end
    }
    EXPECT_EQ(withoutSpaces(joined(pieces)), withoutSpaces(reply));
}
