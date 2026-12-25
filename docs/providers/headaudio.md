# HeadAudio

*Lip sync provider, config id `headaudio` (`providers.lip_sync`), target `vasdk_headaudio`, build flag `-DVASDK_BUILD_HEADAUDIO=ON`. Source: [`VASDK_3P_IMPL/HeadAudio/`](../../VASDK_3P_IMPL/HeadAudio/). Interface: [`LipSyncProvider.h`](../../VASDK/include/VASDK/LipSyncProvider.h).*

A C++ port of Mika Suominen's [HeadAudio](https://github.com/met4citizen/HeadAudio): the spectrum of each 32 ms of speech is compared with 39 English sounds, the last six answers vote, and the mouth eases towards the winner. No model file, no inference library and next to no processor time, but its shapes are often wrong: it was trained on four synthetic English voices, and [measured](../evaluation.md#results) on others it finds about one sound in eight. It gives a mouth that moves with the voice. For one that says the words, use [LipSyncNet](lipsync-net.md).

## Platforms

| macOS | Linux | Windows | Android |
| --- | --- | --- | --- |
| yes | yes | yes | yes |

## Options

In an engine config, `vasdk.providers.HeadAudioOptions`; in C++, `va::thirdparty::lipsync::HeadAudioOptions` ([`HeadAudioLipSyncProvider.h`](../../VASDK_3P_IMPL/HeadAudio/HeadAudioLipSyncProvider.h)). Every field is optional; the defaults are the original's.

| Config field | C++ field | Default | Meaning |
| --- | --- | --- | --- |
| `silence_sensitivity` | `silenceSensitivity` | 1.2 | Above 1, a sound near silence counts as silence sooner. |
| `gate_open_db` | `gateOpenDb` | -40 | The mouth may move once the speech is louder than this. |
| `gate_close_db` | `gateCloseDb` | -50 | It closes when the speech falls under this. |
| `minimum_hold_ms` | `minimumHoldMs` | 120 | A shape stays at least this long, so the mouth doesn't flutter. |
| `ramp_ms` | `rampMs` | 100 | How long a shape takes to come or go. |
| `strength` | `strength` | 1 | Scales every shape: 1 opens the mouth to 0.65 and closes the lips to 0.75. |

## Models and licenses

| Files | Source | License | Fetched by |
| --- | --- | --- | --- |
| [`HeadAudioModel.h`](../../VASDK_3P_IMPL/HeadAudio/HeadAudioModel.h) (14 KB) | [met4citizen/HeadAudio](https://github.com/met4citizen/HeadAudio) `dist/model-en-mixed.bin`, commit `fda35c9` | MIT | compiled in; written by [`generate.mjs`](../../VASDK_3P_IMPL/HeadAudio/generate.mjs) |

The FFT is [pffft](https://github.com/marton78/pffft). All of them are listed in [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) and in [Providers, sources and licenses](../provider-catalog.md#sources-and-licenses). An app that ships this provider ships these licenses with it ([vasdk-app](../../skills/vasdk-app/SKILL.md#licenses-ship-with-the-app)).

## Usage

In an engine config; the shapes arrive as [`lip_sync` events](../reference/engine-config.md#lip-sync):

```textproto
providers {
  lip_sync {
    id: "headaudio"
    options { [type.googleapis.com/vasdk.providers.HeadAudioOptions] { minimum_hold_ms: 80 strength: 1.2 } }
  }
}
```

In a pipeline built by hand:

```cpp
#include "HeadAudio/HeadAudioLipSyncProvider.h"

va::thirdparty::lipsync::HeadAudioOptions options;
options.strength = 1.2f;
auto provider = std::make_shared<va::thirdparty::lipsync::HeadAudioLipSyncProvider>(options);
provider->initialize(outputAudio);
pipeline.addProcessor(std::make_shared<va::pipeline::LipSyncProcessor>(provider, outputAudio));   // before the output
```

## How it works

```mermaid
flowchart LR
    In["SynthesisFrame"] --> Processor["LipSyncProcessor"]
    Processor -->|"process(mono)"| Resample["to 16 kHz, pre-emphasis"]
    subgraph Provider["HeadAudioLipSyncProvider, every 16 ms"]
        Resample --> Features["12 MFCCs of 32 ms"] --> Nearest["nearest of 39 sounds<br/>(Mahalanobis)"] --> Vote["vote over 6"] --> Ease["hold and ramp"]
        Resample --> Gate["level gate: silence"] --> Vote
    end
    Ease -->|"15 weights"| Processor
    Processor --> Out["LipSyncFrame"]
```

It runs on the pipeline's thread and keeps no thread of its own. The vote, the hold and the ramp delay the shapes, which `latencyMs()` reports (140 ms with the defaults, less with a shorter `minimum_hold_ms` or `ramp_ms`), so the processor shows them earlier. One difference from the original: pre-emphasis comes after the resampling, not before, so that every sample rate gives the same features (it scores the same either way).

## Tests

| Test | Kind | Needs | Run |
| --- | --- | --- | --- |
| `vasdk_headaudio` | unit: the original JavaScript's shapes for the same signal, pieces of any size, other sample rates, silence, options | nothing (goldens in the repo) | `ctest --test-dir build -R vasdk_headaudio` |
| `vasdk_lip_sync_session` | integration: a session with a local voice | Pocket's model (skipped without) | `ctest --test-dir build -R vasdk_lip_sync_session` |
| `vasdk_eval_lipsync_headaudio` | evaluation: shapes against labelled speech ([Evaluation](../evaluation.md)) | the lip sync set (skipped without) | `ctest --test-dir build -L eval` |

A test that needs a model or a key reports "skipped" without it.
