# NeuTTS Mini 1

*Text-to-speech provider, config id `neutts`, target `vasdk_neutts`, build flag `-DVASDK_BUILD_NEUTTS=ON` (on by default without a flavor). Source: [`VASDK_3P_IMPL/NeuTTS/`](../../VASDK_3P_IMPL/NeuTTS/). Interface: [`GenericVoiceSynthesisProvider.h`](../../VASDK/include/VASDK/GenericVoiceSynthesisProvider.h).*

Neuphonic's NeuTTS Mini 1: a 37M-parameter GGUF speech model and a 10.7M-parameter decoder, run on CPU by Neuphonic's own ggml runtime (libneutts), streaming 24 kHz speech in nine languages with 22 stock voices. It is small (80 MB with the voices) and quick: first audio after about 0.05 s and a real-time factor of 0.04 on an Apple M-series CPU. libneutts spells numbers, dates, prices and symbols out by itself. It is the default voice of a source build and of the sample apps; without its gated model, their fallback, PocketTTS, speaks. Check its license first: **commercial use is licensed only under 1 million USD of yearly revenue** (below).

## Platforms

| macOS | Linux | Windows | Android |
| --- | --- | --- | --- |
| yes | yes (x86-64 needs AVX2, FMA and F16C) | yes, with clang-cl | yes (Chinese needs one more file) |

- **Windows:** libneutts builds only with clang-cl. With a Visual Studio generator the build uses the ClangCL toolset (Visual Studio's "C++ Clang tools" component); with another generator it looks for `clang-cl`. Without it, CMake prints `NeuTTS: not supported on Windows without clang-cl: ...` and turns the provider off.
- **x86-64:** on a CPU without AVX2 and FMA, libneutts refuses to open the model: the provider doesn't start, and the spec's `fallback` speaks.
- **Android:** `arm64-v8a` (a CPU with the dot product and half precision, as VASDK's other ggml engines there) and `x86_64` (AVX2). `libneutts.so` is packed into the APK. Push or download the model folder (manifest id `neutts_mini`) to the phone; its word lists stand in for `data_dir`.
  - **Chinese on Android** also needs `zh_g2p.bin` (14 MB) in the model folder: copy it from a desktop build's `neutts-runtime/share/neutts-data`. It isn't in the download, because upstream publishes it only compressed. Without it the Chinese voices don't open, and the spec's `fallback` takes over.
  - **ICU's data.** libneutts's build makes it with a program that has to run on the building machine, which a cross-build can't do. The Android build uses [`icu/icudt78l.tar.xz`](../../VASDK_3P_IMPL/NeuTTS/icu/), the same file made by a desktop build (`vasdk_neutts_icu_data` checks that they match). After a libneutts update that changes it, run `cmake -E tar cJf <repository>/VASDK_3P_IMPL/NeuTTS/icu/icudt78l.tar.xz icudt78l.dat` in `<build>/VASDK_3P_IMPL/NeuTTS/neutts-external/src/neutts_external-build/icu`.

## Options

In C++, `va::thirdparty::tts::NeuttsVoiceSynthesisOptions` (in [`NeuttsVoiceSynthesisProvider.hpp`](../../VASDK_3P_IMPL/NeuTTS/NeuttsVoiceSynthesisProvider.hpp)). Every field has a default.

| Field | Default | Meaning |
| --- | --- | --- |
| `modelDir` | `""` | Folder with `neutts-backbone-q8_0.gguf`, `neutts-decoder-q8_0.gguf` and `voices/` (`voices.json` and one `<name>.mtv` per voice). |
| `dataDir` | `""` | The text front-end's data (word lists, the Chinese pronunciation table); empty: the folder this build of libneutts made (`<build>/VASDK_3P_IMPL/NeuTTS/neutts-runtime/share/neutts-data`), or `modelDir` where that folder doesn't exist (Android, an installed app). `modelDir` has the word lists but not Chinese's `zh_g2p.bin`. |
| `voice` | `"amelia"` | A voice in `voices/voices.json`. An unknown one falls back to the first voice, with a warning. |
| `language` | `""` | ISO 639-1 code of the text: `en`, `en-GB` (British dates and numbers), `fr`, `de`, `es`, `pt`, `it`, `ko`, `zh`, `ja`; empty: the voice's own. |
| `threads` | `0` | Threads libneutts runs on; 0: its default for this device. |
| `seed` | `0` | The same seed gives the same audio for the same text and voice. |
| `prebufferMs` | `250` | Audio made before playback starts, against generation jitter on slow CPUs; 0 streams at once. |
| `cloneAudio` | `""` | A WAV recording to make the default voice from (below); empty: the stock `voice`. |
| `cloneTranscript` | `""` | Every word said in `cloneAudio`. Required with it. |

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
| `clone_audio`, `clone_transcript` | - | `cloneAudio`, `cloneTranscript` |

**Voices.** English: amelia, oscar. German: lena, jonas, felix. Spanish: lucia, carmen, diego. French: camille, chloe, louis. Italian: giulia, marco. Korean: minji, junho. Portuguese: rafael, beatriz. Chinese: wei, mei, hao. Japanese: haruka, kenji. A voice speaks best in its own language, and reads only text its language can say: a reply with nothing it can say (Japanese to an English voice) is logged as a warning and stays silent, without an error, so the engine keeps the voice. A reply part in another voice (`say { voice: "oscar" }`, [flows](../reference/flows.md#rich-replies)) uses that voice for its text only. A part at another pace (`say { speed: 1.2 }`) is made whole, then stretched to that pace at the same pitch (`va::audio::timeStretch`, WSOLA, speed 0.5 to 2): its first audio comes once the part is made (about 0.04 s per second of speech), not as it streams.

**Your own voice.** Set `clone_audio` to a WAV recording of one person (little noise, 3 to 20 s of speech; 5 to 8 s sound most like them) and `clone_transcript` to every word they say in it. At start the provider makes the voice with the voice encoder and writes it beside the recording as `<recording>.mtv`; later starts reuse that file while it is newer than the recording. The voice is the default one, named after the file's stem, in `language` (empty: `en`). Making it needs `neutts-voice-encoder-q8_0.gguf` in the model folder: `-DVASDK_DOWNLOAD_NEUTTS_CLONING=ON` (manifest id `neutts_voice_encoder`, 49 MB). Opening a made voice doesn't. Short, long or noisy recordings are logged as warnings. **Only clone a voice you have the right to use.**

```textproto
options { [type.googleapis.com/vasdk.providers.NeuttsOptions] {
  clone_audio: "voices/me.wav"
  clone_transcript: "Hello, this is my own voice, recorded for the assistant to speak with."
} }
```

**Japanese** (haruka, kenji) needs Open JTalk's dictionary (the `japanese/` folder of the model repository, 107 MB): `-DVASDK_DOWNLOAD_NEUTTS_JAPANESE=ON` (manifest id `neutts_japanese`) puts it in the model folder, where libneutts looks for it.

**Long text.** One libneutts call speaks at most 30 s. A text longer than about 20 s of speech (300 letters; a CJK character counts as three) is cut into pieces, at sentence ends first, then clauses, then spaces (`neutts::splitText` in [`NeuttsTextSplitter.hpp`](../../VASDK_3P_IMPL/NeuTTS/NeuttsTextSplitter.hpp)), and the pieces are said one after another. `TTSFrameProcessor` already sends one sentence at a time, so this is for very long sentences.

## Models and licenses

| Files | Source | License | Downloaded by |
| --- | --- | --- | --- |
| `neutts-backbone-q8_0.gguf`, `neutts-decoder-q8_0.gguf`, `LICENSE` | [neuphonic/neutts-mini-1](https://huggingface.co/neuphonic/neutts-mini-1) (revision `0d00c585`), gated: accept its terms, then `HF_TOKEN` | NeuTTS Open License 1.1 | manifest id `neutts_mini`: `DownloadNeuttsModels.cmake` (`VASDK_DOWNLOAD_NEUTTS_MODELS`), `vasdk models pull neutts_mini` |
| `japanese/` (optional) | the same repository and revision | BSD-3-Clause (Open JTalk's dictionary 1.11: NAIST Japanese Dictionary and UniDic; `japanese/COPYING`) | manifest id `neutts_japanese`: `VASDK_DOWNLOAD_NEUTTS_JAPANESE`, `vasdk models pull neutts_japanese` |
| `neutts-voice-encoder-q8_0.gguf` (optional) | the same repository and revision | Apache-2.0 (the encoder of Qwen3-TTS-Tokenizer-12Hz) | manifest id `neutts_voice_encoder`: `VASDK_DOWNLOAD_NEUTTS_CLONING`, `vasdk models pull neutts_voice_encoder` |
| `<language>/acronyms.txt`: the text front-end's word lists | [neuphonic/neutts](https://github.com/neuphonic/neutts/tree/4041ce56190932e061ba9103e3175ddc9f29e868/runtime/src/runtime/text/resources) | NeuTTS Open License 1.1 | same as the model |
| `voices/*.mtv`, `voices/voices.json` | [neuphonic/neutts](https://github.com/neuphonic/neutts/tree/4041ce56190932e061ba9103e3175ddc9f29e868/neutts/voices), made from Mozilla Common Voice (CC0 1.0) and FLEURS (CC BY 4.0) recordings | NeuTTS Open License 1.1 | same |

Library: [neuphonic/neutts](https://github.com/neuphonic/neutts) `runtime/` (commit `4041ce56`), NeuTTS Open License 1.1, built with ggml (MIT) and ICU (Unicode license) inside it.

**The NeuTTS Open License 1.1 is not an open-source license.** It grants use, change and redistribution, and it licenses **commercial use only to a licensee whose yearly revenue is under 1 million USD**. Its "Output" includes the audio. Redistributing it means shipping the license with it. A non-profit may use it for non-commercial work or research. The model files include parts of Qwen3-TTS (Apache 2.0). Read [the license](https://github.com/neuphonic/neutts/blob/main/LICENSE) before you ship it. For that reason the manifest marks the model `requires_acceptance`, and of the [flavors](../integrating.md#flavors) only `full` has the provider. A source build without a flavor has it too: `-DVASDK_BUILD_NEUTTS=OFF` or `-DVASDK_FLAVOR=default` leaves it out.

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
    Provider -->|"splitText: pieces of at most ~20 s"| Pieces["one neutts_synthesize_stream per piece (worker thread)"]
    Pieces --> Engine["libneutts: text front-end, backbone, decoder"]
    Engine -->|"24 kHz chunks, callback"| Provider
    Provider -->|"say { speed }: timeStretch the whole piece"| Provider
    Provider -->|"resampled, onAudioDataReceived, onSynthesisCompleted"| Processor
    Processor --> Out["SynthesisFrame (audio to play)"]
```

A `QueuedVoiceSynthesisProvider`. `synthesizeSpeech()` queues the text and returns. The worker thread opens the voice the first time it's used, cuts a long text into pieces, and runs `neutts_synthesize_stream()` for each. libneutts calls back on that thread with each chunk of audio as it's made. Each chunk is resampled to the pipeline's rate and handed to the delivery thread, which keeps the pre-buffer and converts it to the pipeline's format. A part at another pace is gathered whole, stretched, then handed over. `cancelSynthesis()` raises the cancel flag, and the next callback returns 0, which stops libneutts at once. A reply queued after the cancel is said.

libneutts is built in a CMake build of its own (`ExternalProject`) as a shared library that exports only `neutts_*`. It is the one exception to [VASDK's one ggml](../building.md#one-ggml): it replaces files of ggml's CPU backend with its own and adds its own kernels, for one ggml commit, so it carries that patched copy, which stays inside it. The library sits in `<build>/VASDK_3P_IMPL/NeuTTS/neutts-runtime/lib` (`bin` on Windows), and the build tree's rpath finds it. `cmake --install` puts `libneutts` beside the C library (`lib/`, `bin/` on Windows) and its data in `share/neutts-data`: an installed app sets `data_dir` to that folder if it speaks Chinese; for the other languages the model folder has what is needed.

## Tests

| Test | Kind | Needs | Run |
| --- | --- | --- | --- |
| `vasdk_neutts_synth` | model: a sentence at 16 kHz int16 (and `neutts_test.wav`), a cancel that stops the audio, then a reply after it, a part in another voice, a part at speed 1.5, a reply over 30 s said in pieces; Japanese and a voice made from a recording when their downloads are on | the model (Japanese: `neutts_japanese`; cloning: `neutts_voice_encoder`) | `ctest --test-dir build -R vasdk_neutts_synth` |
| `vasdk_neutts_text_splitter` | unit: where long text is cut (sentences, clauses, spaces, unspaced CJK), within the limit, nothing lost | nothing | `ctest --test-dir build -R vasdk_neutts_text_splitter` |
| `vasdk_neutts_icu_data` | packaging: the ICU data the Android build uses is what this build made | nothing | `ctest --test-dir build -R vasdk_neutts_icu_data` |
| `vasdk_time_stretch` | unit: the core pace change keeps the pitch and the level, the length follows the speed | nothing | `ctest --test-dir build -R vasdk_time_stretch` |
| `vasdk_provider_options`, `vasdk_tts_prebuffer` | unit: the options message and the pre-buffer through the catalog | nothing | `ctest --test-dir build -R "provider_options\|tts_prebuffer"` |
| `vasdk_offline_conversation` (`NeuTTS`) | integration: a spoken booking over the C API, NeuTTS as the assistant's voice | the model, Silero, an STT, Phonon | `ctest --test-dir build -R offline_conversation` |
| `vasdk_eval_tts_neutts` | evaluation: FLEURS sentences synthesized, then recognized by a local STT ([Evaluation](../evaluation.md)): 1.2% of the words misheard (Parakeet) | the evaluation set, an STT | `ctest --test-dir build -L eval` |

A test that needs a model reports "skipped" without it. On a phone or an emulator, [`run-tests-on-device.sh`](../apps/android.md) pushes the model and runs `vasdk_neutts_synth` there.
