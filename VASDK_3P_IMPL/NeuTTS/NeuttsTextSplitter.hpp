#ifndef NEUTTS_TEXT_SPLITTER_HPP
#define NEUTTS_TEXT_SPLITTER_HPP

#include <cstddef>
#include <string>
#include <vector>

namespace va::thirdparty::tts::neutts {

/// Text weight of about 20 s of speech: libneutts speaks at most 30 s a call.
constexpr size_t kMaxTextWeight = 300;

/**
 * @brief Cuts UTF-8 text into pieces of at most `maxWeight`, each spoken by its own libneutts call.
 *
 * A letter weighs 1; a CJK, kana or Hangul character 3, as it takes about as long to say as three
 * letters. Text within the limit comes back whole (trimmed). Longer text is cut in two, nearest
 * its middle, at the strongest break there is: a sentence end, then a clause mark (, ; : and their
 * CJK forms), then a space, then between any two characters; then each half the same way. An
 * ASCII . , ; : ! ? counts only before a space, so 3.14 and 10:30 stay whole. Empty pieces are
 * dropped.
 */
std::vector<std::string> splitText(const std::string& text, size_t maxWeight = kMaxTextWeight);

} // namespace va::thirdparty::tts::neutts

#endif // NEUTTS_TEXT_SPLITTER_HPP
