"""Synthetic speech with where each of its sounds is: FLEURS's sentences spoken by Kokoro, whose own
durations place the sounds. Same output as align.py, whose recordings it adds TTS-like speech to.

    python3 tools/lipsync-training/speak.py --kokoro <folder> --fleurs <folder> --out <folder> \
        --language ja-JP --split train --clips 440

--kokoro holds model.onnx, tokenizer.json and voices/*.bin (huggingface.co/onnx-community/Kokoro-82M-v1.0-ONNX-timestamped,
Apache 2.0, revision dd4401a9add81ac692d20e240d22ec9dda82cc29); --fleurs is align.py's, for the sentences only.
Sentences stay in FLEURS's own splits, and HELD_OUT voices speak only outside train.

Needs: pip install onnxruntime scipy numpy 'misaki[en,ja,zh]' unidic-lite, and spaCy's en_core_web_sm; then
pip uninstall spacy-curated-transformers curated-transformers curated-tokenizers unidic (README.md says why).
"""

import argparse
import json
import random
import sys
import wave
from pathlib import Path

import numpy as np
import onnxruntime
from scipy.signal import resample_poly

sys.path.insert(0, str(Path(__file__).resolve().parent))
import align  # noqa: E402
import visemes  # noqa: E402

VOICES = {"en-US": "ab", "zh-CN": "z", "ja-JP": "j"}   # the first letters of its voices' names
HELD_OUT = {"af_nova", "am_puck", "bf_lily", "bm_lewis", "zf_xiaoyi", "zm_yunxia", "jf_tebukuro"}
SEED = 2026
KOKORO_RATE, FRAME = 24000, 600   # a duration of 1 is 25 ms
FIRST_SOUND = 3                   # what Kokoro says early, in durations: its own timestamps take off as much
PAUSE = 2                         # a shorter quiet moment between words is a stop's closure, not a pause
# Kokoro's one-letter diphthongs and its own signs
SOUNDS = {"A": "ej", "I": "aj", "W": "aw", "Y": "ɔj", "O": "ow", "Q": "əw", "S": "ow", "T": "ɾ", "ᵊ": "ə", "ᵻ": "ɪ"}
STRESS = set("ˈˌ")
MARKS = set("ː↓→↗↘ʰʲᵝ\u0303")     # they lengthen or colour the sound before


def speakers(language):
    """Turns a sentence into Kokoro's phonemes, by the voice's first letter."""
    if language == "en-US":
        from misaki import en
        return {"a": en.G2P(trf=False, british=False, fallback=None), "b": en.G2P(trf=False, british=True, fallback=None)}
    if language == "zh-CN":
        from misaki import zh
        return {"z": zh.ZHG2P()}
    from misaki import ja
    return {"j": ja.JAG2P()}


def sounds(letters, durations, loud, language):
    """[[start, end, ipa]] in seconds, for "^" + Kokoro's phonemes + "^". A space or a comma is silence
    where it is quiet, else its time belongs to the sounds around it."""
    spans, at = [], -FIRST_SOUND
    for letter, duration in zip(letters, durations):
        start, end = max(at, 0.0), max(at + duration, 0.0)
        at += duration
        if letter in MARKS and spans:
            spans[-1][1] = end
        elif letter.isalpha() and letter not in STRESS:
            spans.append([start, end, "w" if letter == "β" and language == "ja-JP" else SOUNDS.get(letter, letter)])   # Japanese's w is written β
        elif end > start:
            pause = letter not in STRESS and duration >= PAUSE and not loud[int(start): max(int(start) + 1, round(end))].any()
            spans.append([start, end, "sil" if pause or letter == "^" else None])
    for index, span in enumerate(spans):   # both neighbours meet in the middle
        if span[2] is None:
            middle = span[0]
            if index and spans[index - 1][2] is not None:
                middle = (span[0] + span[1]) / 2
                spans[index - 1][1] = middle
            if index + 1 < len(spans):
                spans[index + 1][0] = middle
    seconds = FRAME / KOKORO_RATE
    return [[round(start * seconds, 4), round(end * seconds, 4), sound] for start, end, sound in spans if sound is not None and end > start]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--kokoro", type=Path, required=True)
    parser.add_argument("--fleurs", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--language", choices=align.LANGUAGES, required=True)
    parser.add_argument("--split", choices=("train", "dev", "test"), required=True)
    parser.add_argument("--clips", type=int, required=True)
    parser.add_argument("--threads", type=int, default=3)
    arguments = parser.parse_args()

    options = onnxruntime.SessionOptions()
    options.intra_op_num_threads = arguments.threads
    kokoro = onnxruntime.InferenceSession(arguments.kokoro / "model.onnx", options, providers=["CPUExecutionProvider"])
    vocabulary = json.loads((arguments.kokoro / "tokenizer.json").read_text(encoding="utf-8"))["model"]["vocab"]
    phonemes = speakers(arguments.language)
    voices = sorted(path.stem for path in (arguments.kokoro / "voices").glob("*.bin")
                    if path.stem[0] in VOICES[arguments.language] and (path.stem in HELD_OUT) == (arguments.split != "train"))
    name = align.LANGUAGES[arguments.language][0]
    texts = {row["sentence"]: row["text"] for row in align.rows(arguments.fleurs / name, arguments.language, arguments.split, (2.0, 20.0))}

    out = arguments.out / f"{arguments.language}-kokoro" / arguments.split
    (out / "wav").mkdir(parents=True)
    chance = random.Random(f"{SEED} {arguments.language} {arguments.split}")
    kept = skipped = 0
    with open(out / "aligned.jsonl", "w", encoding="utf-8") as lines:
        while kept < arguments.clips:
            sentence, voice = chance.choice(sorted(texts)), chance.choice(voices)
            letters = phonemes[voice[0]](texts[sentence])[0] or ""
            if not 10 <= len(letters) <= 400 or any(letter not in vocabulary for letter in letters):   # a word it can't say
                skipped += 1
                if skipped > 20 * arguments.clips:
                    sys.exit("almost no sentence can be spoken")
                continue
            style = np.fromfile(arguments.kokoro / "voices" / f"{voice}.bin", dtype=np.float32).reshape(-1, 1, 256)[len(letters)]
            speed = np.array([chance.uniform(0.8, 1.25)], np.float32)
            audio, durations = kokoro.run(None, {"input_ids": np.array([[0, *(vocabulary[letter] for letter in letters), 0]]), "style": style, "speed": speed})
            audio, durations = audio[0], np.maximum(np.round(durations[0]), 1).tolist()
            frames = audio[: len(audio) // FRAME * FRAME].reshape(-1, FRAME)
            level = np.sqrt((frames ** 2).mean(axis=1))
            loud = level > 0.03 * np.percentile(level, 95)
            identifier = f"{arguments.split}_{kept:05d}"
            pcm = np.clip(resample_poly(audio, 2, 3) * 32767, -32768, 32767).astype("<i2")
            with wave.open(str(out / "wav" / f"{identifier}.wav"), "wb") as file:
                file.setnchannels(1)
                file.setsampwidth(2)
                file.setframerate(align.RATE)
                file.writeframes(pcm.tobytes())
            phones = sounds("^" + letters + "^", durations, loud, arguments.language)
            visemes.timeline(phones)   # an unknown sound stops here
            lines.write(json.dumps({"id": identifier, "sentence": sentence, "text": texts[sentence], "gender": "female" if voice[1] == "f" else "male",
                                    "voice": voice, "phones": phones}, ensure_ascii=False) + "\n")
            kept += 1
    print(f"{arguments.language} {arguments.split}: {kept} clips, {len(voices)} voices, {skipped} sentences skipped")


if __name__ == "__main__":
    main()
