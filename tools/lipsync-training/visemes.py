"""One table from the sounds of speech, in IPA, to mouth shapes: for every language, script and
labeller (the Montreal Forced Aligner's phones, Kokoro's phonemes). A sound it doesn't know is an
error, never a guess: adding a language means adding its missing sounds here.

    python3 tools/lipsync-training/visemes.py      # checks itself
"""

import unicodedata

# va::audio::Viseme's order (VASDK/include/VASDK/LipSyncProvider.h)
VISEMES = ["SILENCE", "PP", "FF", "TH", "DD", "KK", "CH", "SS", "NN", "RR", "AA", "E", "I", "O", "U"]
CLOSURES = ("PP", "FF")

SILENCES = {"", "sil", "sp", "<eps>"}
# Noises the aligner marks as speech it has no word for: nobody knows the mouth
UNKNOWN = {"spn"}

# What a sound looks like: the shapes it blends, the main one first. English has no y, ɕ, ʂ, ɸ, ɯ.
_SHAPES = {
    # lips together; lower lip to the teeth
    **dict.fromkeys("p b m ɓ".split(), {"PP": 1.0}),
    **dict.fromkeys("f v ɱ ʋ".split(), {"FF": 1.0}),
    "ɸ": {"U": 0.6, "PP": 0.4},                    # Japanese "fu": lips nearly shut, no teeth
    "β": {"PP": 0.6, "U": 0.4},
    # tongue at the teeth and behind them
    **dict.fromkeys("θ ð".split(), {"TH": 1.0}),
    **dict.fromkeys("t d ʈ ɖ ɾ ɽ".split(), {"DD": 1.0}),
    **dict.fromkeys("n l ɫ ɭ ɳ ɬ ɮ ŋ ɴ".split(), {"NN": 1.0}),
    **dict.fromkeys("ɲ ʎ".split(), {"NN": 0.7, "I": 0.3}),
    **dict.fromkeys("s z".split(), {"SS": 1.0}),
    # rounded or pushed forward: sh, ch; Mandarin's and Japanese's flatter ones spread the lips more
    **dict.fromkeys("ʃ ʒ ʂ ʐ".split(), {"CH": 1.0}),
    **dict.fromkeys("ɕ ʑ".split(), {"CH": 0.7, "I": 0.3}),
    **dict.fromkeys("ɹ ɻ r ʀ ʁ".split(), {"RR": 1.0}),
    # back of the mouth
    **dict.fromkeys("k ɡ g x ɣ q ɢ χ ħ ʕ".split(), {"KK": 1.0}),
    **dict.fromkeys("c ɟ ç ʝ".split(), {"KK": 0.6, "I": 0.4}),
    "ɰ": {"KK": 0.6, "E": 0.4},
    # vowels and glides
    **dict.fromkeys("a ɑ ɐ æ ʌ ä".split(), {"AA": 1.0}),
    "ɒ": {"O": 0.6, "AA": 0.4},
    **dict.fromkeys("e ɛ ə ɘ".split(), {"E": 1.0}),
    **dict.fromkeys("ɜ ɞ".split(), {"E": 0.8, "RR": 0.2}),
    **dict.fromkeys("ɝ ɚ".split(), {"E": 0.6, "RR": 0.4}),
    "ɤ": {"E": 1.0},
    **dict.fromkeys("i ɪ j ɨ".split(), {"I": 1.0}),
    **dict.fromkeys("o ɔ".split(), {"O": 1.0}),
    **dict.fromkeys("u ʊ w ʍ".split(), {"U": 1.0}),
    "ʉ": {"U": 0.8, "I": 0.2},
    "ɯ": {"U": 0.6, "E": 0.4},                     # Japanese "u": narrow, hardly rounded
    **dict.fromkeys("y ʏ ɥ".split(), {"U": 0.7, "I": 0.3}),   # Mandarin "ü": rounded, tongue at the front
    **dict.fromkeys("ø œ ɵ".split(), {"O": 0.6, "E": 0.4}),
}
# No shape of their own: the mouth already has the next sound's (h), or stays as it was (glottal stop)
CARRIED = set("h ɦ ʔ".split())
# Marks that change the sound and not the mouth: length, tone, aspiration, stress; the combining ones: syllabic,
# dental, raised, lowered, nasal, voiceless, unreleased, ties, tense
_IGNORED = set("ːˑ˥˦˧˨˩ʰʱˤ↓→↗↘ˈˌ'ʼ") | {chr(code) for code in (0x0329, 0x032F, 0x032A, 0x031D, 0x031E, 0x0303, 0x030D, 0x030A, 0x031A, 0x035C, 0x0361, 0x0348, 0x0325, 0x0308)}
# Sounds written with one letter in some alphabets
_EXPANDED = {"ʧ": "tʃ", "ʤ": "dʒ", "ʦ": "ts", "ʣ": "dz", "ʨ": "tɕ", "ʥ": "dʑ", "ꭧ": "ʈʂ"}


class UnknownSound(ValueError):
    pass


def _blend(shape, other, share):
    mixed = {name: weight * (1 - share) for name, weight in shape.items()}
    for name, weight in other.items():
        mixed[name] = mixed.get(name, 0.0) + weight * share
    return mixed


def shapes_of(phone):
    """A phone's shapes in time, [(share of its duration, {viseme: weight})]: one for a plain sound,
    two for a diphthong; an affricate is its second half (the stop is short). None in place of the
    weights: the neighbour's shape."""
    text = unicodedata.normalize("NFD", phone.strip()).replace("c\u0327", "\u00e7")   # marks apart from letters, but ç is one
    text = "".join(_EXPANDED.get(letter, letter) for letter in text)
    if text in SILENCES:
        return [(1.0, {"SILENCE": 1.0})]
    parts = []
    for letter in text:
        if letter in _IGNORED:
            continue
        if letter in "ʲʷ":   # palatalized, rounded: some of i or u, but closed lips stay closed
            if parts and parts[-1] is not None and not any(name in parts[-1] for name in CLOSURES):
                parts[-1] = _blend(parts[-1], {"I" if letter == "ʲ" else "U": 1.0}, 0.3)
        elif letter in CARRIED:
            parts.append(None)
        elif letter in _SHAPES:
            parts.append(_SHAPES[letter])
        else:
            raise UnknownSound(f"no mouth shape for {letter!r} (U+{ord(letter):04X}) in {phone!r}: add it to visemes.py")
    if not parts:
        raise UnknownSound(f"no sound in {phone!r}")
    if len(parts) == 2 and text[0] in "tdʈɖ":   # affricates: ts, tʃ, tɕ, ʈʂ
        return [(1.0, parts[1])]
    if text[0] in "ɡgk" and parts[-1] == _SHAPES["b"]:   # ɡb, kp: the lips close all through
        return [(1.0, parts[-1])]
    return [(1.0 / len(parts), part) for part in parts]


def main_shape(shape):
    return max(shape, key=shape.get)


def timeline(phones):
    """[(start, end, phone)] in seconds to [(start, end, {viseme: weight})], neighbours of a sound
    with no shape of its own filled in: from the next sound, else the one before. Stretches of
    unknown noise have None."""
    spans = []
    for start, end, phone in phones:
        if phone in UNKNOWN:
            spans.append([start, end, None, True])
            continue
        at = start
        for share, shape in shapes_of(phone):
            until = at + share * (end - start)
            spans.append([at, until, shape, False])
            at = until
        spans[-1][1] = end
    silence = {"SILENCE": 1.0}
    for index in range(len(spans) - 1, -1, -1):
        if spans[index][2] is None and not spans[index][3]:
            following = spans[index + 1][2] if index + 1 < len(spans) else None
            if following and following != silence and not any(name in following for name in CLOSURES):
                spans[index][2] = following
    for index, span in enumerate(spans):
        if span[2] is None and not span[3]:
            before = spans[index - 1][2] if index else None
            span[2] = before if before and before != silence else {"E": 1.0}
    return [(start, end, shape) for start, end, shape, _ in spans]


# Every sound of the aligner's English, Mandarin and Japanese models and of Kokoro's alphabet, and of
# Korean, Arabic and French, which nothing here is trained on: a new language must not need new code.
_KNOWN = {
    "English": "a aj aw aː b bʲ c cʰ cʷ d dʒ dʲ d̪ e ej eː f fʲ fʷ h i iː j k kp kʰ kʷ l m mʲ m̩ n n̩ ow oː p pʰ pʲ pʷ s t tʃ tʰ tʲ tʷ t̪ u uː "
               "v vʲ vʷ w z æ ç ð ŋ ɐ ɑ ɑː ɒ ɒː ɔ ɔj ɖ ə əw ɚ ɛ ɛː ɜ ɜː ɝ ɟ ɟʷ ɡ ɡb ɡʷ ɪ ɫ ɫ̩ ɱ ɲ ɹ ɾ ɾʲ ɾ̃ ʃ ʈ ʈʲ ʈʷ ʉ ʉː ʊ ʋ ʎ ʒ ʔ θ",
    "Mandarin": "a aj aj˥˩ aw˨˩˦ a˧˥ ej˩ e˥ f i˥ j k kʰ l m m̩˥˩ n n̩˧˥ ow˧ o˥ p pʰ s t ts tsʰ tɕ tɕʰ tɕʷ tʰ u˥ w x xʷ y˥˩ z̩ z̩˥ ŋ ŋ̍˥˩ ɕ ɕʷ ə˥ ɥ ɲ ɻ ʂ ʈʂ "
                "ʈʂʰ ʎ ʐ ʐ̩˨˩˦ ʔ",
    "Japanese": "a aː bʲː cː dz dzː dʑ dʑː eː h hː i̥ kː mʲː nː oː pʲː sː tsː tɕː w wː çː ŋ ɕː ɟː ɡː ɨ ɨː ɨ̥ ɯ ɯː ɯ̥ ɰ̃ ɲː ɴ ɴː ɸ ɸʲː ɾʲː ʑ ʔ",
    "Kokoro": "ʣ ʥ ʦ ʨ ꭧ β ɖ ɤ ɣ χ ɳ ɽ ʁ ʝ ø œ",
    "Korean": "k͈ p͈ t͈ s͈ tɕ͈ ɯ ʌ ɰi ø we",
    "Arabic": "q ħ ʕ χ ɣ tˤ dˤ sˤ ðˤ aː ʔ",
    "French": "ɑ̃ ɛ̃ ɔ̃ œ̃ y ø ʁ ɥ ʒ ɲ",
}


def _check():
    for language, sounds in _KNOWN.items():
        for sound in sounds.split():
            for share, shape in shapes_of(sound):
                assert 0 < share <= 1 and (shape is None or abs(sum(shape.values()) - 1) < 1e-6), (language, sound)
                assert shape is None or set(shape) <= set(VISEMES), (language, sound)
    assert main_shape(shapes_of("ç")[0][1]) == "KK" and main_shape(shapes_of("bʲ")[0][1]) == "PP" and shapes_of("mʲ") == [(1.0, {"PP": 1.0})]
    assert [main_shape(shape) for _, shape in shapes_of("aj˥˩")] == ["AA", "I"] and main_shape(shapes_of("ʈʂʰ")[0][1]) == "CH"
    assert set(shapes_of("y˥")[0][1]) == {"U", "I"}
    # "hma?": h takes no closed lips, the glottal stop keeps the vowel's mouth
    spans = timeline([(0, 1, "h"), (1, 2, "m"), (2, 3, "a"), (3, 4, "ʔ"), (4, 5, "")])
    assert [main_shape(shape) for _, _, shape in spans] == ["E", "PP", "AA", "AA", "SILENCE"], spans
    assert timeline([(0, 1, "spn")])[0][2] is None
    for unknown in ("ʘ", "#", "7"):
        try:
            shapes_of(unknown)
        except UnknownSound:
            continue
        raise AssertionError(f"{unknown!r} passed")
    print("visemes: all passed")


if __name__ == "__main__":
    _check()
