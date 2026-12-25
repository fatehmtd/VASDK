# LipSyncNet

*Lip sync provider, config id `lipsync-net` (`providers.lip_sync`), target `vasdk_lipsync_net`, build flag `-DVASDK_BUILD_LIPSYNC_NET=ON`. Source: [`VASDK_3P_IMPL/LipSyncNet/`](../../VASDK_3P_IMPL/LipSyncNet/). Interface: [`LipSyncProvider.h`](../../VASDK/include/VASDK/LipSyncProvider.h).*

VASDK's own neural net for mouth movement: the assistant's speech in, the weights of 15 mouth shapes every 20 ms out. It has 64 thousand weights in a 306 KB file and runs about 120 times faster than speech on one thread. It knows sounds, not letters, so one model serves every language and voice. It was trained on English, Mandarin and Japanese; other languages work as far as they share those sounds. Prefer it to [HeadAudio](headaudio.md), which needs no model file but is far less accurate.

## Platforms

| macOS | Linux | Windows | Android |
| --- | --- | --- | --- |
| yes | yes | yes | yes |

## Options

In an engine config, `vasdk.providers.LipSyncNetOptions`; in C++, `va::thirdparty::lipsync::LipSyncNetOptions` ([`NetLipSyncProvider.h`](../../VASDK_3P_IMPL/LipSyncNet/NetLipSyncProvider.h)). Every field is optional in a config.

| Config field | C++ field | Default | Meaning |
| --- | --- | --- | --- |
| `model_path` | `modelPath` | `<models_dir>/lipsync_net.onnx` (C++: none, required) | The model file. |
| `threads` | `threads` | 1 | Threads ONNX Runtime uses. |

## How well it does

On [the lip sync evaluation set](../evaluation.md#the-lip-sync-set), recordings of people it never heard, and on voices of Kokoro kept out of its training. F1 is the mean over the 15 shapes; closures are lips closed for p, b, m and lip on teeth for f, v.

| Speech | F1 | Closures shown | Closures that belong there | HeadAudio: F1, closures shown |
| --- | --- | --- | --- | --- |
| English, recorded | 50% | 79% | 49% | 12%, 9% |
| Mandarin, recorded | 60% | 88% | 41% | 14%, 12% |
| Japanese, recorded | 52% | 63% | 30% | 13%, 12% |
| English, Kokoro | 68% | 96% | 83% | 16%, 13% |
| Mandarin, Kokoro | 69% | 94% | 84% | 13%, 7% |
| Japanese, Kokoro | 80% | 98% | 83% | 10%, 1% |
| English, [Pocket](pocket.md) | 50% | 79% | 62% | 15%, 21% |
| English, [NeuTTS](neutts.md) | 58% | 81% | 80% | 14%, 9% |

It does better on synthesized speech, which is what an assistant plays, than on recordings: those are noisier, the Japanese ones most of all. Its weak spot is closing the lips where they needn't, chiefly in recordings. Pocket's and NeuTTS's voices were never in the training; the aligner placed their sounds, as for the recordings, and Kokoro's own durations placed Kokoro's.

A labeller's boundaries are good to about 20 ms and many sounds last 60, so 100% is out of reach for any engine.

## Models and licenses

| Files | Source | License | Fetched by |
| --- | --- | --- | --- |
| `lipsync_net.onnx` | [fatehbmz/vasdk-lipsync-net](https://huggingface.co/fatehbmz/vasdk-lipsync-net) (revision `9cca7f3e`), trained by [`tools/lipsync-training`](../../tools/lipsync-training/) | Apache 2.0 | manifest id `lipsync_net`: `DownloadLipSyncNetModel.cmake` (`VASDK_DOWNLOAD_LIPSYNC_NET_MODEL`), `vasdk models pull lipsync_net` |

**What it was trained on** ([sources and licenses](../../THIRD_PARTY_NOTICES.md#lipsyncnets-training-data)): 14.4 hours of FLEURS recordings (English 4.9, Mandarin 5.4, Japanese 4.1) and 3.9 hours of Kokoro speech, 1.3 per language.

**In silence** the engine closes the mouth itself: after a voice that stops dead, the net alone would go on with the last sound for up to 0.4 s.

**What it can't do:** it can't see what can't be heard, such as lips closed in silence before a "p". At 8 kHz, s, f and th sound alike. Singing, whispering and children's voices weren't in its training.

## Usage

In an engine config; the shapes arrive as [`lip_sync` events](../reference/engine-config.md#lip-sync):

```textproto
providers { lip_sync { id: "lipsync-net" fallback: ["headaudio"] } }
```

In a pipeline built by hand:

```cpp
#include "LipSyncNet/NetLipSyncProvider.h"

va::thirdparty::lipsync::LipSyncNetOptions options;
options.modelPath = modelsDir + "/lipsync_net.onnx";
auto provider = std::make_shared<va::thirdparty::lipsync::NetLipSyncProvider>(options);
provider->initialize(outputAudio);
pipeline.addProcessor(std::make_shared<va::pipeline::LipSyncProcessor>(provider, outputAudio));   // before the output
```

## How it works

```mermaid
flowchart LR
    In["SynthesisFrame"] --> Processor["LipSyncProcessor"]
    Processor -->|"process(mono)"| Provider["NetLipSyncProvider<br/>to 16 kHz, keeps the last 0.7 s"]
    Provider -->|"samples"| Mel
    subgraph Model["lipsync_net.onnx"]
        Mel["40-band log mel spectrum"] --> Layers["7 convolutions over time"] --> Weights["15 weights per 20 ms"]
    end
    Weights --> Provider
    Provider --> Processor
    Processor --> Out["LipSyncFrame, before its audio"]
```

Each shape is decided from the 0.7 s of speech around it, 80 ms of them after it: `latencyMs()` reports those 80 ms, and the processor shows the shapes that much earlier. The net pads nothing, and the provider keeps the samples the next shape needs, so pieces of any size give the same shapes. It runs on the pipeline's thread. If the model fails to run, the mouth stops and the reply plays on.

**Training** ([skill](../../skills/vasdk-lip-sync/SKILL.md#training-lipsyncnet)): neighbouring sounds overlap in the targets, as they do in a mouth, but closed lips and lip on teeth always complete, however short. Each example is changed in speed and pitch, level, equalization and bandwidth. Adding background noise was tried and didn't help. Sentences and synthetic voices in the training never appear in the scores. FLEURS doesn't say who speaks, so a recorded speaker could be in both.

## Tests

| Test | Kind | Needs | Run |
| --- | --- | --- | --- |
| `vasdk_lipsync_net` | model: pieces of any size, reset, other sample rates, silence, a voice that stops dead, a file that isn't the model | `lipsync_net.onnx` (skipped without) | `ctest --test-dir build -R vasdk_lipsync_net` |
| `vasdk_lip_sync_session` | integration: a session with a local voice | the model and Pocket's (skipped without) | `ctest --test-dir build -R vasdk_lip_sync_session` |
| `vasdk_eval_lipsync_lipsync_net` | evaluation: shapes against labelled speech ([Evaluation](../evaluation.md)) | the model and the lip sync set (skipped without) | `ctest --test-dir build -L eval` |

A test that needs a model or a key reports "skipped" without it.
