"""Real speech with where each of its sounds is: FLEURS recordings aligned to their transcripts by the
Montreal Forced Aligner. For training (train split) and for scoring (test split, build_lipsync_set.py).

    python3 -I tools/lipsync-training/align.py --fleurs <folder> --mfa <mfa binary> --out <folder> \
        --language en-US --split test

--fleurs holds <en_us|cmn_hans_cn|ja_jp>/<split>.tsv and <split>.tar.gz (huggingface.co/datasets/google/fleurs,
revision 70bb2e84b976b7e960aa89f1c648e09c59f894dd). Writes <out>/<language>/<split>/wav/*.wav (16 kHz mono)
and <out>/<language>/<split>/aligned.jsonl, a line per clip: id, sentence, gender, text, phones [[start, end, ipa]].

Needs ffmpeg, and MFA 3.4 with its English, Mandarin and Japanese models (CC BY 4.0) and tokenizers:
    conda create -n mfa -c conda-forge montreal-forced-aligner python=3.11
    pip install 'sudachipy<0.7' 'sudachidict-core<2026' spacy-pkuseg dragonmapper hanziconv      # in it; MFA 3.4 can't read newer ones
    mfa model download acoustic english_mfa      # and mandarin_mfa, japanese_mfa
    mfa model download dictionary english_us_mfa # and mandarin_china_mfa, japanese_mfa
"""

import argparse
import csv
import json
import re
import shutil
import subprocess
import tarfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

LANGUAGES = {   # FLEURS's name, MFA's acoustic model and dictionary
    "en-US": ("en_us", "english_mfa", "english_us_mfa"),
    "zh-CN": ("cmn_hans_cn", "mandarin_mfa", "mandarin_china_mfa"),
    "ja-JP": ("ja_jp", "japanese_mfa", "japanese_mfa"),
}
RATE = 16000


def rows(folder, language, split, seconds):
    """The sentences written the way they're read: no digits, and no Latin letters outside English."""
    foreign = re.compile(r"\d" if language == "en-US" else r"[0-9０-９A-Za-zＡ-Ｚａ-ｚ]")
    for line in (folder / f"{split}.tsv").read_text(encoding="utf-8").splitlines():
        fields = line.split("\t")
        if len(fields) >= 7 and not foreign.search(fields[2]) and seconds[0] <= int(fields[5]) / RATE <= seconds[1]:
            yield {"id": Path(fields[1]).stem, "sentence": fields[0], "text": fields[2], "gender": fields[6].lower()}


def decode(data, path):
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", "pipe:0", "-ac", "1", "-ar", str(RATE), "-c:a", "pcm_s16le", str(path)], input=data, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--fleurs", type=Path, required=True)
    parser.add_argument("--mfa", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--language", choices=LANGUAGES, required=True)
    parser.add_argument("--split", choices=("train", "dev", "test"), required=True)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--limit", type=int, default=0, help="only the first clips, to try it out")
    arguments = parser.parse_args()
    name, acoustic, dictionary = LANGUAGES[arguments.language]
    out = arguments.out / arguments.language / arguments.split
    corpus, wavs = out / "corpus", out / "wav"
    for folder in (corpus, wavs, out / "aligned"):
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir(parents=True)

    clips = {row["id"]: row for row in rows(arguments.fleurs / name, arguments.language, arguments.split, (2.0, 20.0))}
    if arguments.limit:
        clips = dict(list(clips.items())[: arguments.limit])
    with tarfile.open(arguments.fleurs / name / f"{arguments.split}.tar.gz", "r|gz") as tar, ThreadPoolExecutor(arguments.jobs) as pool:
        running = [pool.submit(decode, tar.extractfile(member).read(), wavs / f"{Path(member.name).stem}.wav")
                   for member in tar if member.isfile() and Path(member.name).stem in clips]
        for done in running:
            done.result()
    clips = {identifier: row for identifier, row in clips.items() if (wavs / f"{identifier}.wav").exists()}
    for identifier, row in clips.items():   # a folder each: FLEURS doesn't say who speaks, so each clip is its own speaker
        folder = corpus / identifier
        folder.mkdir()
        (folder / f"{identifier}.wav").symlink_to((wavs / f"{identifier}.wav").resolve())
        (folder / f"{identifier}.lab").write_text(row["text"], encoding="utf-8")
    print(f"{arguments.language} {arguments.split}: {len(clips)} clips", flush=True)

    subprocess.run([arguments.mfa, "align", str(corpus), dictionary, acoustic, str(out / "aligned"), "--output_format", "json", "--clean",
                    "--overwrite", "--num_jobs", str(arguments.jobs), "--quiet"], check=True)

    # The aligner's own doubt about each clip: the worst tenth, by how odd its sounds' lengths are, is left out.
    doubts = {}
    with open(out / "aligned" / "alignment_analysis.csv", encoding="utf-8") as table:
        for line in csv.DictReader(table):
            if line.get("phone_duration_deviation"):
                doubts[line["file"]] = float(line["phone_duration_deviation"])
    limit = sorted(doubts.values())[int(len(doubts) * 0.9)]
    kept = 0
    with open(out / "aligned.jsonl", "w", encoding="utf-8") as lines:
        for identifier, row in sorted(clips.items()):
            found = list((out / "aligned").rglob(f"{identifier}.json"))
            if not found or doubts.get(identifier, float("inf")) > limit:
                continue
            tiers = json.loads(found[0].read_text(encoding="utf-8"))
            phones = next(tier["entries"] for tier_name, tier in tiers["tiers"].items() if tier_name.endswith("phones"))
            filled, at = [], 0.0   # silences are the gaps between entries
            for start, end, phone in phones:
                if start > at + 1e-4:
                    filled.append([at, start, "sil"])
                filled.append([start, end, phone])
                at = end
            if tiers["end"] > at + 1e-4:
                filled.append([at, tiers["end"], "sil"])
            lines.write(json.dumps({**row, "phones": filled}, ensure_ascii=False) + "\n")
            kept += 1
    shutil.rmtree(corpus)
    print(f"{arguments.language} {arguments.split}: {kept} aligned", flush=True)


if __name__ == "__main__":
    main()
