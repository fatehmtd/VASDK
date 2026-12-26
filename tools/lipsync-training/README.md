# Training LipSyncNet

These scripts make [LipSyncNet](../../docs/providers/lipsync-net.md), the small net that turns speech into 15 mouth shapes for an avatar. The trained model is on [Hugging Face](https://huggingface.co/fatehbmz/vasdk-lipsync-net): you need this folder only to train it again, change it, or add a language.

```mermaid
flowchart LR
    Fleurs["FLEURS<br/>recordings and sentences"] --> Align["align.py<br/>Montreal Forced Aligner"]
    Fleurs -->|sentences| Speak["speak.py<br/>Kokoro"]
    Align -->|"audio + timed sounds"| Train["train.py"]
    Speak -->|"audio + timed sounds"| Train
    Visemes["visemes.py<br/>sound to mouth shape"] --> Train
    Train --> Model["lipsync.onnx"]
```

| File | What it does |
| --- | --- |
| [`align.py`](align.py) | Takes FLEURS recordings and finds when each sound is said |
| [`speak.py`](speak.py) | Has Kokoro say FLEURS's sentences; Kokoro's own durations place the sounds |
| [`visemes.py`](visemes.py) | The table from sounds (IPA) to mouth shapes, shared by every language |
| [`train.py`](train.py) | Trains the net, scores it on held-out speech and exports it to ONNX |

## Before you start

You need `conda`, [`uv`](https://docs.astral.sh/uv/), `ffmpeg` and the `hf` command, and about 10 GB of disk. A GPU helps: `train.py` uses Apple's or NVIDIA's if there is one. The published model was trained on an Apple M3 Pro.

Run everything from the root of the repository. The commands keep their files in `~/lipsync`.

**The aligner** has an environment of its own:

```bash
conda create -y -n mfa -c conda-forge montreal-forced-aligner=3.4 python=3.11
conda activate mfa
pip install 'sudachipy<0.7' 'sudachidict-core<2026' spacy-pkuseg dragonmapper hanziconv   # MFA 3.4 can't read newer dictionaries
for model in english_mfa mandarin_mfa japanese_mfa; do mfa model download acoustic $model; done
for dictionary in english_us_mfa mandarin_china_mfa japanese_mfa; do mfa model download dictionary $dictionary; done
conda deactivate
```

**Kokoro and the training** share another:

```bash
uv venv --python 3.11 ~/lipsync/venv
uv pip install --python ~/lipsync/venv/bin/python torch==2.16.0 onnx onnxscript onnxruntime==1.32.0 numpy scipy \
    'misaki[en,ja,zh]==0.9.4' unidic-lite \
    https://github.com/explosion/spacy-models/releases/download/en_core_web_sm-3.8.0/en_core_web_sm-3.8.0-py3-none-any.whl
uv pip uninstall --python ~/lipsync/venv/bin/python spacy-curated-transformers curated-transformers curated-tokenizers unidic
```

Don't skip the last line. `misaki` installs those packages, but the first three fail with this torch, and `unidic` comes without its dictionary and hides `unidic-lite`, which has one.

## 1. Download the data

FLEURS is about 5 GB for the two splits training needs. The scripts want each language's files side by side, so the loop moves them:

```bash
hf download google/fleurs --repo-type dataset --revision 70bb2e84b976b7e960aa89f1c648e09c59f894dd --local-dir ~/lipsync/download \
    --include 'data/en_us/*' --include 'data/cmn_hans_cn/*' --include 'data/ja_jp/*' --exclude '*test*'
for language in en_us cmn_hans_cn ja_jp; do
    mkdir -p ~/lipsync/fleurs/$language
    mv ~/lipsync/download/data/$language/*.tsv ~/lipsync/download/data/$language/audio/*.tar.gz ~/lipsync/fleurs/$language/
done

hf download onnx-community/Kokoro-82M-v1.0-ONNX-timestamped --revision dd4401a9add81ac692d20e240d22ec9dda82cc29 --local-dir ~/lipsync/kokoro \
    --include onnx/model.onnx --include tokenizer.json --include 'voices/[abjz][fm]_*.bin' --exclude voices/am_santa.bin
mv ~/lipsync/kokoro/onnx/model.onnx ~/lipsync/kokoro/
```

`speak.py` draws from every voice it finds in the folder, so another set of voices gives another training set. The published model did not use `am_santa`.

## 2. Label the recordings

```bash
conda activate mfa
for language in en-US zh-CN ja-JP; do for split in train dev; do
    python -I tools/lipsync-training/align.py --fleurs ~/lipsync/fleurs --mfa mfa --out ~/lipsync/data --language $language --split $split
done; done
conda deactivate
```

This is the longest step. `--limit 40` tries it on a few clips first. To align languages at the same time, give each its own copy of MFA's folder (`MFA_ROOT_DIR`), since they would overwrite each other's work.

Sentences with digits are left out, and outside English those with Latin letters, because the aligner can't know how they were read. So is the tenth of the clips the aligner is least sure of.

## 3. Make the synthetic speech

```bash
speak() { ~/lipsync/venv/bin/python tools/lipsync-training/speak.py --kokoro ~/lipsync/kokoro --fleurs ~/lipsync/fleurs --out ~/lipsync/data "$@"; }
speak --language en-US --split train --clips 570
speak --language zh-CN --split train --clips 590
speak --language ja-JP --split train --clips 440
for language in en-US zh-CN ja-JP; do speak --language $language --split dev --clips 24; done
```

These counts give about 1.3 hours per language. Seven voices (`HELD_OUT` in the script) never speak in `train`, so the scores are of voices the net hasn't heard.

## 4. Train

```bash
~/lipsync/venv/bin/python tools/lipsync-training/train.py --check
~/lipsync/venv/bin/python tools/lipsync-training/train.py --data ~/lipsync/data --out ~/lipsync/model
```

It took about 20 minutes on the M3 Pro. It uses every `<name>/train` folder in `--data` to learn and every `<name>/dev` folder to score, and picks a folder at random before a clip, so the small synthetic sets count as much as the recordings.

Every 2,000 steps it prints three numbers per held-out folder: F1 over the shapes, the share of closed lips (p, b, m, f, v) that were shown, and the share of those shown that belong there. Look at the second one first: a mouth that stays open on a "b" is what people notice.

## 5. Try it in VASDK

`train.py` writes `lipsync.onnx`; VASDK looks for `lipsync_net.onnx`:

```bash
cp ~/lipsync/model/lipsync.onnx <models_dir>/lipsync_net.onnx
```

Score it on [the lip sync evaluation set](../../docs/evaluation.md#the-lip-sync-set), then watch it speak in [the demo app](../../docs/apps/pipeline.md).

## What the published model was trained on

| | English | Mandarin | Japanese |
| --- | --- | --- | --- |
| FLEURS recordings | 1,808 clips, 4.9 h | 1,923 clips, 5.4 h | 1,351 clips, 4.1 h |
| Kokoro speech | 570 clips, 1.3 h, 23 voices | 590 clips, 1.3 h, 6 voices | 440 clips, 1.3 h, 4 voices |

It used `train.py`'s defaults:

| Setting | Value |
| --- | --- |
| Steps, batch | 16,000 steps of 64 examples, 100 mouth shapes (2 s) each |
| Optimizer | AdamW, weight decay 0.01, one-cycle learning rate up to 0.003 |
| Loss | Cross-entropy against blended shapes; rare shapes count up to 3 times, common ones as little as half |
| Seed | 2026 |

A new run gives a model about as good, not the same file: Apple's GPU doesn't add numbers in a fixed order.

## How it learns

- **The net** is a stack of small convolutions over time, 64 thousand weights in all. It sees 0.74 s of speech for each shape, 80 ms of it after the moment shown. The mel spectrum is part of the model.
- **The targets** blend each sound into its neighbours over 70 ms, as a mouth does. Closed lips and lip on teeth are the exception: they always close fully, however short the sound.
- **Each example is changed** so the net doesn't learn one voice or microphone: speed and pitch together (0.85 to 1.18 times), equalization (up to 6 dB either way), level, and, for one in five, the narrow band of a telephone.
- **Background noise didn't help.** A 20,000-step run with noise behind 60% of the examples did no better, so it was dropped.

## Add a language

1. Add its FLEURS name and its MFA models to `LANGUAGES` in `align.py`. For synthetic speech, add its voices and its phonemizer to `VOICES` and `speakers()` in `speak.py`.
2. Run the scripts. A sound that `visemes.py` doesn't know stops them: look up what the mouth does for it and add it to the table. Never map it to a guess.
3. Add its clips to [`build_lipsync_set.py`](../eval-data/build_lipsync_set.py), so it gets a score.
4. Record its sources in [`THIRD_PARTY_NOTICES.md`](../../THIRD_PARTY_NOTICES.md#lipsyncnets-training-data) and on the model's page.

Use only speech whose license allows training. [The lip sync skill](../../skills/vasdk-lip-sync/SKILL.md#training-lipsyncnet) has the rules and the steps to publish a new model.

## Licenses

FLEURS and the aligner's models are CC BY 4.0, the aligner is MIT, Kokoro and misaki are Apache 2.0: [sources and credits](../../THIRD_PARTY_NOTICES.md#lipsyncnets-training-data). The trained model is Apache 2.0. None of the data is in this repository.
