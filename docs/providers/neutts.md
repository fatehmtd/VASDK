# NeuTTS Mini 1

*Text-to-speech provider, config id `neutts`, target `vasdk_neutts`, build flag `-DVASDK_BUILD_NEUTTS=ON`. Source: [`VASDK_3P_IMPL/NeuTTS/`](../../VASDK_3P_IMPL/NeuTTS/). Interface: [`GenericVoiceSynthesisProvider.h`](../../VASDK/include/VASDK/GenericVoiceSynthesisProvider.h).*

Neuphonic's NeuTTS Mini 1: a 37M-parameter GGUF speech model and a 10.7M-parameter decoder, run on CPU by Neuphonic's own ggml runtime (libneutts), streaming 24 kHz speech in nine languages with 22 stock voices. It is small (80 MB with the voices) and quick: first audio after about 0.05 s and a real-time factor of 0.04 on an Apple M-series CPU. libneutts spells numbers, dates, prices and symbols out by itself. Pick it for a small, fast multilingual voice. Check its license first: **commercial use is licensed only under 1 million USD of yearly revenue** (below).

## Platforms

| macOS | Linux | Windows | Android |
| --- | --- | --- | --- |
| yes | yes (x86-64 needs AVX2, FMA and F16C) | yes, with clang-cl | no |

- **Windows:** libneutts builds only with clang-cl. With a Visual Studio generator the build asks for the ClangCL toolset (Visual Studio's "C++ Clang tools" component); with another generator it looks for `clang-cl`, and without it CMake prints `NeuTTS: not supported on Windows without clang-cl: ...` and turns the provider off.
- **Android:** not yet. libneutts and its text data aren't packed into the APK. CMake prints `NeuTTS: not supported on Android: ...` and turns `VASDK_BUILD_NEUTTS` off, so the id isn't in the Android catalog and a spec's `fallback` takes over. Upstream builds for Android (`runtime/scripts/build_android.sh`).

## Options

In C++, `va::thirdparty::tts::NeuttsVoiceSynthesisOptions` (in [`NeuttsVoiceSynthesisProvider.hpp`](../../VASDK_3P_IMPL/NeuTTS/NeuttsVoiceSynthesisProvider.hpp)). Every field has a default.

| Field | Default | Meaning |
| --- | --- | --- |
| `modelDir` | `""` | Folder with `neutts-backbone-q8_0.gguf`, `neutts-decoder-q8_0.gguf` and `voices/` (`voices.json` and one `<name>.mtv` per voice). |
| `dataDir` | `""` | The text front-end's data (word lists, the Chinese pronunciation table); empty: the folder this build of libneutts made (`<build>/VASDK_3P_IMPL/NeuTTS/neutts-runtime/share/neutts-data`). Set it when the app runs away from its build tree. |
| `voice` | `"amelia"` | A voice in `voices/voices.json`. An unknown one falls back to the first voice, with a warning. |
| `language` | `""` | ISO 639-1 code of the text: `en`, `en-GB` (British dates and numbers), `fr`, `de`, `es`, `pt`, `it`, `ko`, `zh`, `ja`; empty: the voice's own. |
| `threads` | `0` | Threads libneutts runs on; 0: its default for this device. |
| `seed` | `0` | The same seed gives the same audio for the same text and voice. |
| `prebufferMs` | `250` | Audio made before playback starts, against generation jitter on slow CPUs; 0 streams at once. |

In an engine config, its own `NeuttsOptions` message ([options.proto](../../VASDK_3P_IMPL/ProviderCatalog/proto/vasdk/providers/options.proto)) fills them: a field the config leaves unset falls back to its environment variable, then to the struct's default. The shared `LocalTtsOptions` is accepted too.

| Config field | Environment variable | Sets |
| --- | --- | --- |
| `model_dir` | - (default `<models_dir>/neutts_mini`) | `modelDir` |
| `data_dir` | `NEUTTS_DATA_DIR` | `dataDir` |
| `voice` | `NEUTTS_VOICE` | `voice` |
| `language` | `NEUTTS_LANG` | `language` |
| `prebuffer_ms`, else the engine's `audio.tts_prebuffer_ms` | - | `prebufferMs` |
| `threads` | - | `threads` |
| `seed` | - | `seed` |

**Voices.** English: amelia, oscar. German: lena, jonas, felix. Spanish: lucia, carmen, diego. French: camille, chloe, louis. Italian: giulia, marco. Korean: minji, junho. Portuguese: rafael, beatriz. Chinese: wei, mei, hao. Japanese: haruka, kenji. A voice speaks best in its own language. A reply part in another voice (`say { voice: "oscar" }`, [flows](../reference/flows.md#rich-replies)) uses that voice for its text only. A different pace (`say { speed }`) is not supported and is ignored.

**Your own voice.** Upstream's `neutts` tool or `neutts_voice_create()` makes a `.mtv` from 5 to 8 s of one person's speech and its transcript. Put it in `voices/` and add it to `voices.json` with its `language` and `transcript`. Only clone a voice you have the right to use. VASDK doesn't download the voice encoder that cloning needs.

**Japanese** needs upstream's Open JTalk dictionary (the `japanese/` folder of the model repository, 107 MB), which isn't downloaded. Put it in the model folder or in `dataDir`.

**Limit.** One call speaks at most 30 s of audio. `TTSFrameProcessor` sends one sentence at a time, so this binds only for a very long sentence. libneutts refuses it, the provider reports the error, and the spec's `fallback` voice says it.

## Models and licenses

| Files | Source | License | Downloaded by |
| --- | --- | --- | --- |
| `neutts-backbone-q8_0.gguf`, `neutts-decoder-q8_0.gguf`, `LICENSE` | [neuphonic/neutts-mini-1](https://huggingface.co/neuphonic/neutts-mini-1) (revision `0d00c585`), gated: accept its terms, then `HF_TOKEN` | NeuTTS Open License 1.1 | manifest id `neutts_mini`: `DownloadNeuttsModels.cmake` (`VASDK_DOWNLOAD_NEUTTS_MODELS`), `vasdk models pull neutts_mini` |
| `voices/*.mtv`, `voices/voices.json` | [neuphonic/neutts](https://github.com/neuphonic/neutts/tree/4041ce56190932e061ba9103e3175ddc9f29e868/neutts/voices), made from Mozilla Common Voice (CC0 1.0) and FLEURS (CC BY 4.0) recordings | NeuTTS Open License 1.1 | same |

Library: [neuphonic/neutts](https://github.com/neuphonic/neutts) `runtime/` (commit `4041ce56`), NeuTTS Open License 1.1, built with ggml (MIT) and ICU (Unicode license) inside it.

**The NeuTTS Open License 1.1 is not an open-source license.** It grants use, change and redistribution, and it licenses **commercial use only to a licensee whose yearly revenue is under 1 million USD**. Its "Output" includes the audio. Redistributing it means shipping the license with it. A non-profit may use it for non-commercial work or research. The model files include parts of Qwen3-TTS (Apache 2.0). Read [the license](https://github.com/neuphonic/neutts/blob/main/LICENSE) before you ship it. For that reason the manifest marks the model `requires_acceptance`, and the provider is in the `full` flavor only, never `default`.

**Telemetry.** libneutts built from source counts its use for a daily report to Neuphonic. VASDK builds it with the report compiled out (`NEUTTS_TELEMETRY_DEFAULT=-1`, no URL) and also opens every model with `telemetry = 0`, so nothing is sent.

All of them are listed in [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) and in [Providers, sources and licenses](../provider-catalog.md#sources-and-licenses). An app that ships this provider ships these licenses with it ([vasdk-app](../../skills/vasdk-app/SKILL.md#licenses-ship-with-the-app)).

## Usage

From an engine config:

```textproto
providers {
  tts {
    id: "neutts"
    options { [type.googleapis.com/vasdk.providers.NeuttsOptions] { voice: "camille" } }
    fallback: "pocket"
  }
}
```

From C++:

```cpp
#include "NeuTTS/NeuttsVoiceSynthesisProvider.hpp"

va::thirdparty::tts::NeuttsVoiceSynthesisOptions options;
options.modelDir = "models/neutts_mini";
options.voice    = "camille";
auto provider = std::make_shared<va::thirdparty::tts::NeuttsVoiceSynthesisProvider>(options);
// TTSFrameProcessor(provider); setAudioConfiguration() before the pipeline starts
```

## How it works

```mermaid
flowchart LR
    In["TextFrame (a sentence of the reply)"] --> Processor["TTSFrameProcessor"]
    Processor -->|"synthesizeSpeech(text) / cancelSynthesis()"| Provider["NeuttsVoiceSynthesisProvider"]
    Provider -->|"neutts_synthesize_stream (worker thread)"| Engine["libneutts: text front-end, backbone, decoder"]
    Engine -->|"24 kHz chunks, callback"| Provider
    Provider -->|"resampled, onAudioDataReceived, onSynthesisCompleted"| Processor
    Processor --> Out["SynthesisFrame (audio to play)"]
```

A `QueuedVoiceSynthesisProvider`. `synthesizeSpeech()` queues the text and returns. The worker thread opens the voice the first time it's used and runs `neutts_synthesize_stream()`. libneutts calls back on that thread with each chunk of audio as it's made. Each chunk is resampled to the pipeline's rate and handed to the delivery thread, which keeps the pre-buffer and converts it to the pipeline's format. `cancelSynthesis()` raises the cancel flag, and the next callback returns 0, which stops libneutts at once. A reply queued after the cancel is said.

libneutts is built in a CMake build of its own (`ExternalProject`) as a shared library that exports only `neutts_*`. It carries a patched ggml at another commit than the one Phonon, llama.cpp and whisper.cpp share, and that copy stays inside it. The library sits in `<build>/VASDK_3P_IMPL/NeuTTS/neutts-runtime/lib` (`bin` on Windows), and the build tree's rpath finds it. `cmake --install` puts `libneutts` beside the C library (`lib/`, `bin/` on Windows) and its data in `share/neutts-data`: an installed app sets `data_dir` to that folder.

## Tests

| Test | Kind | Needs | Run |
| --- | --- | --- | --- |
| `vasdk_neutts_synth` | unit: a sentence at 16 kHz int16 (and `neutts_test.wav`), a cancel that stops the audio, then a reply after it, a part in another voice | the model | `ctest --test-dir build -R vasdk_neutts_synth` |
| `vasdk_provider_options`, `vasdk_tts_prebuffer` | unit: the options message and the pre-buffer through the catalog | nothing | `ctest --test-dir build -R "provider_options\|tts_prebuffer"` |
| `vasdk_offline_conversation` (`NeuTTS`) | integration: a spoken booking over the C API, NeuTTS as the assistant's voice | the model, Silero, an STT, Phonon | `ctest --test-dir build -R offline_conversation` |
| `vasdk_eval_tts_neutts` | evaluation: FLEURS sentences synthesized, then recognized by a local STT ([Evaluation](../evaluation.md)): 1.2% of the words misheard (Parakeet) | the evaluation set, an STT | `ctest --test-dir build -L eval` |

A test that needs a model reports "skipped" without it.
