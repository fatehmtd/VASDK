---
name: vasdk-lip-sync
description: Lip sync in VASDK - an avatar's mouth from the assistant's speech (lip_sync events, 15 visemes, LipSyncProcessor), the LipSyncNet and HeadAudio engines, training LipSyncNet (tools/lipsync-training) or adding a language to it, and implementing a new LipSyncProvider. Use when working on mouth movement, visemes, talking heads or avatars.
---

# Lip sync

**What it does:** turns the assistant's speech into mouth shapes, timed to playback. It hears audio only, so it works with every voice and every script. A `LipSyncProvider` maps audio to the weights of 15 visemes; `LipSyncProcessor` owns the timing, interrupts and failures. A provider only wraps the model.

| | |
| --- | --- |
| Interface | `VASDK/include/VASDK/LipSyncProvider.h`, [contract](../../docs/reference/providers.md#lipsyncprovider) |
| Processor | `VASDK/include/VASDK/LipSyncProcessor.h`, [notes](../../docs/reference/processors.md#lipsyncprocessor) |
| Config and event | `providers.lip_sync`, [`lip_sync` events](../../docs/reference/engine-config.md#lip-sync) |
| A face to look at | the WebRTC demo page's character view, `mouthShape` in `assets/webrtc/index.html` |

## Built in

| Backend | Folder | Kind |
| --- | --- | --- |
| [LipSyncNet](../../docs/providers/lipsync-net.md) | `VASDK_3P_IMPL/LipSyncNet/`; config id `lipsync-net` | VASDK's own net: local ONNX, 64k weights, any language, on by default |
| [HeadAudio](../../docs/providers/headaudio.md) | `VASDK_3P_IMPL/HeadAudio/`; config id `headaudio` | MFCC classifier compiled in, English, on by default |

Both are in `va::thirdparty::lipsync`. An app can write one in C, Python or Kotlin (`vasdk_providers_add_lip_sync`, `Providers.lip_sync`, `Providers.lipSync`).

## Contract pitfalls

- `process()` gets pieces of any size: keep what isn't a whole step, and give the same shapes whatever the pieces are.
- Report smoothing and look-ahead in `latencyMs()`. The evaluation's `timing_offset` should read about 0; what it reads is what is missing (positive: the shapes are late).
- Weights are shapes, not sounds: blend rather than guess. `PP` and `FF` must reach nearly 1, however short the sound.
- Never put a language, a letter or a word in the interface. A sound English lacks is a blend of the 15.

## Training LipSyncNet

[`tools/lipsync-training/`](../../tools/lipsync-training/README.md), run by hand, never in CI. Its README has the setup, every command and the published model's settings.

1. `align.py`: FLEURS recordings, their sounds placed by the Montreal Forced Aligner. `train` to learn from, `dev` to watch, `test` only for the evaluation set.
2. `speak.py`: the same splits' sentences spoken by Kokoro, whose durations place the sounds. Some voices speak only outside `train`.
3. `train.py`: the net, and its ONNX export.
4. Copy `lipsync.onnx` to `<models_dir>/lipsync_net.onnx`, score it (`vasdk_provider_eval lipsync`), listen and look at it on the demo page.
5. Publish it: upload it to [fatehbmz/vasdk-lipsync-net](https://huggingface.co/fatehbmz/vasdk-lipsync-net), pin the new revision in `VASDK_3P_IMPL/models/generate_manifest.py` and update the manifest and the baselines.

**A new language** is data, not code: its FLEURS and MFA names in `align.py`'s `LANGUAGES`, its sounds in `visemes.py` (an unknown one stops the script; never map it to a guess), its clips in `tools/eval-data/build_lipsync_set.py`. Use only speech whose license allows training, and list it in the model's page and `THIRD_PARTY_NOTICES.md`: no audio from Phonon, NeuTTS or Supertonic.

## Adding one

1. The steps, files and code rules in [vasdk-provider](../vasdk-provider/SKILL.md).
2. Template: `VASDK_3P_IMPL/LipSyncNet/` for a model, `VASDK_3P_IMPL/HeadAudio/` for signal processing.

## Tests

How to write, label and register them: [vasdk-testing](../vasdk-testing/SKILL.md).

- The provider's own: pieces of any size, reset, other sample rates, silence closes the mouth (`VASDK_3P_IMPL/LipSyncNet/tests/lipsync_net_test.cpp`).
- Integration: add its id to `VASDK_3P_IMPL/ProviderCatalog/lip_sync_session_test.cpp`.
- Evaluation: its run in `VASDK_3P_IMPL/Evaluation/CMakeLists.txt` and its baselines. Look at `closure_recall` first: a mouth that stays open for "b" is what people notice.

## Done when

The [definition of done](../../AGENTS.md#definition-of-done) and the [vasdk-provider](../vasdk-provider/SKILL.md#done-when) checks hold, its page states its scores per language, and someone has watched it speak.
