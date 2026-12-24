#include "NeuttsTextSplitter.hpp"

#include <limits>

namespace va::thirdparty::tts::neutts {

namespace {

struct Character {
    size_t   end;     // byte offset just after it
    char32_t value;
};

std::vector<Character> decode(const std::string& text) {
    std::vector<Character> characters;
    for (size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 1;
        if (i + length > text.size()) length = 1;   // a cut-off sequence: a byte at a time
        char32_t value = length == 1 ? lead : lead & (0x7F >> length);
        for (size_t k = 1; k < length; ++k) value = (value << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
        i += length;
        characters.push_back({i, value});
    }
    return characters;
}

size_t weightOf(char32_t c) { return c >= 0x2E80 ? 3 : 1; }   // CJK, kana, Hangul: a syllable each

bool isSpace(char32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// Kinds of break, strongest first; each looks at a character and the one after it.
bool endsSentence(char32_t c, char32_t next) {
    return ((c == '.' || c == '!' || c == '?') && isSpace(next)) || c == 0x3002 || c == 0xFF01 || c == 0xFF1F;
}
bool endsClause(char32_t c, char32_t next) {
    return ((c == ',' || c == ';' || c == ':') && isSpace(next)) || c == 0x3001 || c == 0xFF0C || c == 0xFF1B ||
           c == 0xFF1A;
}
bool isSpaceBreak(char32_t c, char32_t) { return isSpace(c); }
bool anywhere(char32_t, char32_t) { return true; }

constexpr bool (*kBreaks[])(char32_t, char32_t) = {endsSentence, endsClause, isSpaceBreak, anywhere};

void addTrimmed(const std::string& text, std::vector<std::string>& pieces) {
    const auto first = text.find_first_not_of(" \t\n\r");
    if (first == std::string::npos) return;
    pieces.push_back(text.substr(first, text.find_last_not_of(" \t\n\r") - first + 1));
}

void split(const std::string& text, size_t maxWeight, std::vector<std::string>& pieces) {
    const auto characters = decode(text);
    size_t total = 0;
    for (const auto& c : characters) total += weightOf(c.value);
    if (total <= maxWeight || characters.size() < 2) {
        addTrimmed(text, pieces);
        return;
    }
    for (auto isBreak : kBreaks) {
        size_t cut = 0, bestDistance = std::numeric_limits<size_t>::max(), weight = 0;
        for (size_t i = 0; i + 1 < characters.size(); ++i) {
            weight += weightOf(characters[i].value);
            if (!isBreak(characters[i].value, characters[i + 1].value)) continue;
            const size_t distance = weight > total / 2 ? weight - total / 2 : total / 2 - weight;
            if (distance < bestDistance) { bestDistance = distance; cut = characters[i].end; }
        }
        if (cut) {
            split(text.substr(0, cut), maxWeight, pieces);
            split(text.substr(cut), maxWeight, pieces);
            return;
        }
    }
}

} // namespace

std::vector<std::string> splitText(const std::string& text, size_t maxWeight) {
    std::vector<std::string> pieces;
    split(text, maxWeight, pieces);
    return pieces;
}

} // namespace va::thirdparty::tts::neutts
