#include "nlu/NluProvider.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace va {
namespace nlu {

NluResult CascadeNluProvider::understand(const NluRequest& request) const {
    NluResult best;
    for (const auto& stage : _stages) {
        auto result = stage->understand(request);
        if (result.stage.empty()) result.stage = stage->name();
        // Sure, and of enough of the words: a keyword may stand for a short sentence ("let me talk to a person",
        // up to 6 words a matched word), but a keyword in a long question goes on to the next stage.
        auto sureness = [this](const NluResult& of) {
            return of.intents.empty() ? 0.0f : of.intents.front().confidence * std::min(1.0f, _keywordWords * of.intents.front().explains);
        };
        if (sureness(result) >= _minConfidence) return result;
        if (result.noneMeant) return result;   // "none of them" beats an earlier stage's weak guess
        const float confidence = sureness(result);
        const float bestConfidence = sureness(best);
        if (best.stage.empty() || confidence > bestConfidence) best = std::move(result);
    }
    return best;
}

float wordSimilarity(const std::string& a, const std::string& b) {
    if (a == b) return 1.0f;
    if (a.empty() || b.empty()) return 0.0f;
    // Damerau-Levenshtein (optimal string alignment): insert, delete, substitute, swap neighbours.
    std::vector<std::vector<size_t>> distance(a.size() + 1, std::vector<size_t>(b.size() + 1));
    for (size_t i = 0; i <= a.size(); ++i) distance[i][0] = i;
    for (size_t j = 0; j <= b.size(); ++j) distance[0][j] = j;
    for (size_t i = 1; i <= a.size(); ++i) {
        for (size_t j = 1; j <= b.size(); ++j) {
            const size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
            distance[i][j] = std::min({distance[i - 1][j] + 1, distance[i][j - 1] + 1, distance[i - 1][j - 1] + cost});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
                distance[i][j] = std::min(distance[i][j], distance[i - 2][j - 2] + 1);
        }
    }
    return 1.0f - static_cast<float>(distance[a.size()][b.size()]) / static_cast<float>(std::max(a.size(), b.size()));
}

float wordMatch(const std::string& heard, const std::string& expected, float minSimilarity) {
    if (heard == expected) return 1.0f;
    if (heard.size() < 4 || expected.size() < 4 || minSimilarity >= 1.0f) return 0.0f;   // short words: "book" isn't "look"
    auto lettersOnly = [](const std::string& word) {   // "11:00" isn't "14:00", nor "2021" "2026"
        return std::none_of(word.begin(), word.end(), [](unsigned char c) { return std::isdigit(c); });
    };
    if (!lettersOnly(heard) || !lettersOnly(expected)) return 0.0f;
    const float similarity = wordSimilarity(heard, expected);
    return similarity >= minSimilarity ? similarity : 0.0f;
}

namespace {

/**
 * Lawrence Philips' Double Metaphone: a primary code, and an alternate where a spelling has two
 * common sounds ("Schmidt": XMT, SMT). Letters only, up to 4 sounds each.
 *
 * Reads the word from left to right. Each encode function adds the sounds of the letters at
 * _current and moves past the ones it read.
 */
class DoubleMetaphone {
public:
    explicit DoubleMetaphone(const std::string& word);
    std::pair<std::string, std::string> codes();

private:
    static constexpr size_t maxSounds = 4;

    // The letter at `at`, 0 outside the word.
    char letter(int at) const { return at < 0 || at >= _length ? '\0' : _text[static_cast<size_t>(at)]; }
    char next() const { return letter(_current + 1); }
    bool vowel(int at) const { return letter(at) != '\0' && std::strchr("AEIOUY", letter(at)) != nullptr; }
    // Whether one of `options` is spelled at `at`.
    bool spelled(int at, std::initializer_list<const char*> options) const;
    // "Schumacher": names that keep their Germanic sounds.
    bool germanicName() const { return spelled(0, {"SCH"}); }

    // Adds a sound to each code, and moves past the `letters` it came from.
    void add(const char* primary, const char* alternate, int letters);
    void addBoth(const char* sound, int letters) { add(sound, sound, letters); }
    // A consonant with one sound, written once or twice: "b", "bb".
    void addConsonant(const char* sound) { addBoth(sound, next() == letter(_current) ? 2 : 1); }

    void skipSilentStart();
    void encodeLetter();
    void encodeVowel();
    void encodeC();
    void encodeCh();
    void encodeDoubleC();
    void encodeD();
    void encodeG();
    void encodeGh();
    void encodeGn();
    void encodeH();
    void encodeJ();
    void encodeL();
    void encodeM();
    void encodeP();
    void encodeR();
    void encodeS();
    void encodeSc();
    void encodeT();
    void encodeW();
    void encodeX();
    void encodeZ();

    std::string _text;             // the word in capitals, then spaces to look ahead into
    int _length = 0;
    int _last = 0;                 // the last letter
    int _current = 0;              // the letter being read
    bool _slavoGermanic = false;   // spelled like a Slavic or Germanic word
    std::string _primary, _alternate;
};

DoubleMetaphone::DoubleMetaphone(const std::string& word) {
    for (const unsigned char c : word)
        if (std::isalpha(c)) _text += static_cast<char>(std::toupper(c));
    _length = static_cast<int>(_text.size());
    _last = _length - 1;
    _text += "     ";
    for (const char* spelling : {"W", "K", "CZ", "WITZ"})
        if (_text.find(spelling) != std::string::npos) _slavoGermanic = true;
}

std::pair<std::string, std::string> DoubleMetaphone::codes() {
    skipSilentStart();
    while (_current < _length && (_primary.size() < maxSounds || _alternate.size() < maxSounds)) encodeLetter();
    return {_primary.substr(0, maxSounds), _alternate.substr(0, maxSounds)};
}

bool DoubleMetaphone::spelled(int at, std::initializer_list<const char*> options) const {
    if (at < 0) return false;
    return std::any_of(options.begin(), options.end(), [&](const char* option) {
        return _text.compare(static_cast<size_t>(at), std::strlen(option), option) == 0;
    });
}

void DoubleMetaphone::add(const char* primary, const char* alternate, int letters) {
    _primary += primary;
    _alternate += alternate;
    _current += letters;
}

void DoubleMetaphone::skipSilentStart() {
    if (spelled(0, {"GN", "KN", "PN", "WR", "PS"})) _current = 1;   // "knight"
    if (letter(0) == 'X') addBoth("S", 1);                          // "Xavier"
}

void DoubleMetaphone::encodeLetter() {
    switch (letter(_current)) {
    case 'A': case 'E': case 'I': case 'O': case 'U': case 'Y': encodeVowel(); break;
    case 'B': addConsonant("P"); break;
    case 'C': encodeC(); break;
    case 'D': encodeD(); break;
    case 'F': addConsonant("F"); break;
    case 'G': encodeG(); break;
    case 'H': encodeH(); break;
    case 'J': encodeJ(); break;
    case 'K': addConsonant("K"); break;
    case 'L': encodeL(); break;
    case 'M': encodeM(); break;
    case 'N': addConsonant("N"); break;
    case 'P': encodeP(); break;
    case 'Q': addConsonant("K"); break;
    case 'R': encodeR(); break;
    case 'S': encodeS(); break;
    case 'T': encodeT(); break;
    case 'V': addConsonant("F"); break;
    case 'W': encodeW(); break;
    case 'X': encodeX(); break;
    case 'Z': encodeZ(); break;
    default: ++_current; break;
    }
}

// Vowels count at the start only.
void DoubleMetaphone::encodeVowel() {
    if (_current == 0) addBoth("A", 1);
    else ++_current;
}

void DoubleMetaphone::encodeC() {
    const bool germanicAch = _current > 1 && !vowel(_current - 2) && spelled(_current - 1, {"ACH"}) && letter(_current + 2) != 'I' &&
                             (letter(_current + 2) != 'E' || spelled(_current - 2, {"BACHER", "MACHER"}));
    if (germanicAch) addBoth("K", 2);
    else if (_current == 0 && spelled(0, {"CAESAR"})) addBoth("S", 2);
    else if (spelled(_current, {"CHIA"})) addBoth("K", 2);   // "Chianti"
    else if (spelled(_current, {"CH"})) encodeCh();
    else if (spelled(_current, {"CZ"}) && !spelled(_current - 2, {"WICZ"})) add("S", "X", 2);   // "Czerny"
    else if (spelled(_current + 1, {"CIA"})) addBoth("X", 3);                                   // "focaccia"
    else if (spelled(_current, {"CC"}) && !(_current == 1 && letter(0) == 'M')) encodeDoubleC();   // not "McClellan"
    else if (spelled(_current, {"CK", "CG", "CQ"})) addBoth("K", 2);
    else if (spelled(_current, {"CIO", "CIE", "CIA"})) add("S", "X", 2);
    else if (spelled(_current, {"CI", "CE", "CY"})) addBoth("S", 2);
    else if (spelled(_current + 1, {"C", "K", "Q"}) && !spelled(_current + 1, {"CE", "CI"})) addBoth("K", 2);
    else addBoth("K", 1);
}

void DoubleMetaphone::encodeCh() {
    const bool greekStart = _current == 0 && spelled(1, {"HARAC", "HARIS", "HOR", "HYM", "HIA", "HEM"}) && !spelled(0, {"CHORE"});
    const bool hardBeforeConsonant = (_current == 0 || spelled(_current - 1, {"A", "O", "U", "E"})) &&
                                     spelled(_current + 2, {"L", "R", "N", "M", "B", "H", "F", "V", "W", " "});
    const bool hard = germanicName() || spelled(_current - 2, {"ORCHES", "ARCHIT", "ORCHID"}) || spelled(_current + 2, {"T", "S"}) ||
                      hardBeforeConsonant;
    if (_current > 0 && spelled(_current, {"CHAE"})) add("K", "X", 2);   // "Michael"
    else if (greekStart || hard) addBoth("K", 2);                        // "chorus", "architect"
    else if (_current == 0) addBoth("X", 2);
    else if (spelled(0, {"MC"})) addBoth("K", 2);                        // "McHugh"
    else add("X", "K", 2);
}

void DoubleMetaphone::encodeDoubleC() {
    const bool soft = spelled(_current + 2, {"I", "E", "H"}) && !spelled(_current + 2, {"HU"});
    if (!soft) addBoth("K", 2);
    else if ((_current == 1 && letter(0) == 'A') || spelled(_current - 1, {"UCCEE", "UCCES"})) addBoth("KS", 3);   // "accident", "succeed"
    else addBoth("X", 3);                                                                                         // "bellocchio"
}

void DoubleMetaphone::encodeD() {
    if (spelled(_current, {"DGI", "DGE", "DGY"})) addBoth("J", 3);   // "edge"
    else if (spelled(_current, {"DG"})) addBoth("TK", 2);            // "Edgar"
    else addBoth("T", spelled(_current, {"DT", "DD"}) ? 2 : 1);
}

void DoubleMetaphone::encodeG() {
    const bool softStart = _current == 0 && (next() == 'Y' || spelled(1, {"ES", "EP", "EB", "EL", "EY", "IB", "IL", "IN", "IE", "EI", "ER"}));
    const bool softEnding = (spelled(_current + 1, {"ER"}) || next() == 'Y') && !spelled(0, {"DANGER", "RANGER", "MANGER"}) &&
                            !spelled(_current - 1, {"E", "I", "RGY", "OGY"});
    if (next() == 'H') encodeGh();
    else if (next() == 'N') encodeGn();
    else if (spelled(_current + 1, {"LI"}) && !_slavoGermanic) add("KL", "L", 2);   // "tagliaro"
    else if (softStart || softEnding) add("K", "J", 2);
    else if (spelled(_current + 1, {"E", "I", "Y"}) || spelled(_current - 1, {"AGGI", "OGGI"})) {
        if (germanicName() || spelled(_current + 1, {"ET"})) addBoth("K", 2);
        else if (spelled(_current + 1, {"IER "})) addBoth("J", 2);
        else add("J", "K", 2);
    } else {
        addConsonant("K");
    }
}

void DoubleMetaphone::encodeGh() {
    const bool silent = (_current > 1 && spelled(_current - 2, {"B", "H", "D"})) || (_current > 2 && spelled(_current - 3, {"B", "H", "D"})) ||
                        (_current > 3 && spelled(_current - 4, {"B", "H"}));
    if (_current == 0) addBoth(letter(2) == 'I' ? "J" : "K", 2);
    else if (!vowel(_current - 1)) addBoth("K", 2);
    else if (silent) _current += 2;   // "hugh", "bough", "broughton"
    else if (_current > 2 && letter(_current - 1) == 'U' && spelled(_current - 3, {"C", "G", "L", "R", "T"})) addBoth("F", 2);   // "laugh"
    else if (letter(_current - 1) != 'I') addBoth("K", 2);
    else _current += 2;               // "night"
}

void DoubleMetaphone::encodeGn() {
    if (_current == 1 && vowel(0) && !_slavoGermanic) add("KN", "N", 2);                    // "Agnes"
    else if (!spelled(_current + 2, {"EY"}) && !_slavoGermanic) add("N", "KN", 2);
    else addBoth("KN", 2);                                                                  // "Cagney"
}

// Silent after a consonant, or before one.
void DoubleMetaphone::encodeH() {
    if ((_current == 0 || vowel(_current - 1)) && vowel(_current + 1)) addBoth("H", 2);
    else ++_current;
}

void DoubleMetaphone::encodeJ() {
    if (spelled(_current, {"JOSE"})) return add("J", "H", 1);

    const int letters = next() == 'J' ? 2 : 1;
    if (_current == 0) add("J", "A", letters);
    else if (vowel(_current - 1) && !_slavoGermanic && (next() == 'A' || next() == 'O')) add("J", "H", letters);
    else if (_current == _last) add("J", "", letters);
    else if (!spelled(_current + 1, {"L", "T", "K", "S", "N", "M", "B", "Z"}) && !spelled(_current - 1, {"S", "K", "L"})) addBoth("J", letters);
    else _current += letters;
}

void DoubleMetaphone::encodeL() {
    const bool spanishEnding = _current == _length - 3 && spelled(_current - 1, {"ILLO", "ILLA", "ALLE"});   // "cabrillo"
    const bool spanishPlural = (spelled(_last - 1, {"AS", "OS"}) || spelled(_last, {"A", "O"})) && spelled(_current - 1, {"ALLE"});
    if (next() == 'L' && (spanishEnding || spanishPlural)) add("L", "", 2);
    else addConsonant("L");
}

void DoubleMetaphone::encodeM() {
    const bool silentB = spelled(_current - 1, {"UMB"}) && (_current + 1 == _last || spelled(_current + 2, {"ER"}));   // "thumb"
    addBoth("M", silentB || next() == 'M' ? 2 : 1);
}

void DoubleMetaphone::encodeP() {
    if (next() == 'H') addBoth("F", 2);
    else addBoth("P", spelled(_current + 1, {"P", "B"}) ? 2 : 1);   // "Campbell"
}

void DoubleMetaphone::encodeR() {
    const bool frenchEnding = _current == _last && !_slavoGermanic && spelled(_current - 2, {"IE"}) && !spelled(_current - 4, {"ME", "MA"});
    if (frenchEnding) add("", "R", 1);   // "Rogier"
    else addConsonant("R");
}

void DoubleMetaphone::encodeS() {
    if (spelled(_current - 1, {"ISL", "YSL"})) ++_current;   // "island", "carlysle"
    else if (_current == 0 && spelled(0, {"SUGAR"})) add("X", "S", 1);
    else if (spelled(_current, {"SH"})) addBoth(spelled(_current + 1, {"HEIM", "HOEK", "HOLM", "HOLZ"}) ? "S" : "X", 2);
    else if (spelled(_current, {"SIO", "SIA"})) add("S", _slavoGermanic ? "S" : "X", 3);
    else if (next() == 'Z') add("S", "X", 2);
    else if (_current == 0 && spelled(1, {"M", "N", "L", "W"})) add("S", "X", 1);   // "Smith", as "Schmidt"
    else if (spelled(_current, {"SC"})) encodeSc();
    else if (_current == _last && spelled(_current - 2, {"AI", "OI"})) add("", "S", 1);   // French: "Artois"
    else addConsonant("S");
}

void DoubleMetaphone::encodeSc() {
    const int after = _current + 3;
    if (letter(_current + 2) != 'H') addBoth(spelled(_current + 2, {"I", "E", "Y"}) ? "S" : "SK", 3);
    else if (spelled(after, {"ER", "EN"})) add("X", "SK", 3);              // "Schermerhorn"
    else if (spelled(after, {"OO", "UY", "ED", "EM"})) addBoth("SK", 3);   // "school"
    else if (_current == 0 && !vowel(3) && letter(3) != 'W') add("X", "S", 3);   // "Schmidt"
    else addBoth("X", 3);
}

void DoubleMetaphone::encodeT() {
    if (spelled(_current, {"TION", "TIA", "TCH"})) addBoth("X", 3);
    else if (!spelled(_current, {"TH", "TTH"})) addBoth("T", spelled(_current + 1, {"T", "D"}) ? 2 : 1);
    else if (spelled(_current + 2, {"OM", "AM"}) || germanicName()) addBoth("T", 2);   // "Thomas"
    else add("0", "T", 2);                                                             // 0 is the sound of "th"
}

void DoubleMetaphone::encodeW() {
    if (next() == 'R') return addBoth("R", 2);
    if (_current == 0 && vowel(1)) add("A", "F", 0);
    else if (_current == 0 && next() == 'H') addBoth("A", 0);

    const bool polishName = spelled(_current - 1, {"EWSKI", "EWSKY", "OWSKI", "OWSKY"});
    if ((_current == _last && vowel(_current - 1)) || polishName || germanicName()) add("", "F", 1);
    else if (spelled(_current, {"WICZ", "WITZ"})) add("TS", "FX", 4);   // "Filipowicz"
    else ++_current;
}

void DoubleMetaphone::encodeX() {
    const bool silent = _current == _last && spelled(_current - 2, {"AU", "OU"});   // French: "Breaux"
    const int letters = spelled(_current + 1, {"C", "X"}) ? 2 : 1;
    if (silent) _current += letters;
    else addBoth("KS", letters);
}

void DoubleMetaphone::encodeZ() {
    if (next() == 'H') return addBoth("J", 2);   // Chinese: "Zhao"
    const int letters = next() == 'Z' ? 2 : 1;
    if (spelled(_current + 1, {"ZO", "ZI", "ZA"}) || (_slavoGermanic && _current > 0 && letter(_current - 1) != 'T')) add("S", "TS", letters);
    else addBoth("S", letters);
}

} // namespace

std::pair<std::string, std::string> doubleMetaphone(const std::string& word) { return DoubleMetaphone(word).codes(); }

std::string phoneticKey(const std::string& word) { return doubleMetaphone(word).first; }

bool soundsAlike(const std::string& a, const std::string& b) {
    const auto [aMain, aOther] = doubleMetaphone(a);
    const auto [bMain, bOther] = doubleMetaphone(b);
    if (aMain.empty() || bMain.empty()) return false;
    return aMain == bMain || aMain == bOther || aOther == bMain || (!aOther.empty() && aOther == bOther);
}

std::vector<std::pair<size_t, float>> findPhrase(const std::vector<std::string>& words, const std::vector<std::string>& phrase,
                                                 float minSimilarity) {
    std::vector<std::pair<size_t, float>> found;
    if (phrase.empty() || phrase.size() > words.size()) return found;
    for (size_t start = 0; start + phrase.size() <= words.size(); ++start) {
        float total = 0;
        size_t i = 0;
        for (; i < phrase.size(); ++i) {
            const float match = wordMatch(words[start + i], phrase[i], minSimilarity);
            if (match == 0.0f) break;
            total += match;
        }
        if (i == phrase.size()) found.emplace_back(start, total);
    }
    return found;
}

} // namespace nlu
} // namespace va
