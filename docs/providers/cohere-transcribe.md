# Cohere Transcribe STT

*Speech-to-text provider, config id `cohere-transcribe`, target `vasdk_cohere_transcribe`, build flag `-DVASDK_BUILD_COHERE_TRANSCRIBE=ON`. Source: [`VASDK_3P_IMPL/CohereTranscribe/`](../../VASDK_3P_IMPL/CohereTranscribe/). Interface: [`GenericTranscriptionProvider.h`](../../VASDK/include/VASDK/GenericTranscriptionProvider.h).*

Cohere Transcribe 2.0 Nano on llama.cpp: 450 million parameters, 14 languages (Arabic, Chinese, Dutch, English, French, German, Greek, Italian, Japanese, Korean, Polish, Portuguese, Spanish, Vietnamese), punctuation and capitals, 473 MB of model under Apache 2.0. Of the local recognizers measured here it makes the fewest mistakes in English and French ([Evaluation](../evaluation.md#results)). It runs on the CPU, or on the GPU where the build has a backend for it (Metal on macOS).

Its limits:

- **No word timestamps.**
- **No context hints:** it can't favour the words the agent expects, as Whistle does.
- **Set `language` for a conversation.** Left to detect it, the model errs more on utterances under 4 seconds, and the result doesn't say which language it found.
- **It transcribes whole utterances.** A partial result transcribes the utterance so far again, so partials cost more as it grows.
- **It always expects speech.** Silence, steady noise and clicks give no text, but voices in the background can give words nobody said: keep a VAD in front of it, as every session does.

## Platforms

| macOS | Linux | Windows | Android |
| --- | --- | --- | --- |
| yes | yes | yes | yes |

## Options

In C++, `va::thirdparty::stt::CohereTranscribeOptions` (in [`CohereTranscribeProvider.h`](../../VASDK_3P_IMPL/CohereTranscribe/CohereTranscribeProvider.h)). In an engine config, its own `CohereTranscribeOptions` message ([options.proto](../../VASDK_3P_IMPL/ProviderCatalog/proto/vasdk/providers/options.proto)) fills them: a field the config leaves unset falls back to its environment variable, then to the struct's default.

| Field | Config field | Default | Meaning |
| --- | --- | --- | --- |
| `modelDir` | `model_dir` | `<models_dir>/cohere_transcribe` | Folder holding the two GGUF files. |
| `language` | `language`, or `COHERE_TRANSCRIBE_LANGUAGE` | detected | `ar`, `de`, `el`, `en`, `es`, `fr`, `it`, `ja`, `ko`, `nl`, `pl`, `pt`, `vi` or `zh`; `auto` detects it in each utterance. Any other fails to start, so a `fallback` takes over. |
| `transcriptMode` | `transcript_mode` | `VERBATIM` | `VERBATIM`: every word, hesitations and repetitions included. `CLEAN`: without "um", repeated words and false starts. |
| `threads` | `threads` | 0 | CPU threads. 0: the machine's, less two, from 2 to 8. |
| `gpuLayers` | `gpu_layers` | 99 | Layers run on the GPU, when the build has a backend for it. 0: everything on the CPU. |
| `idleTimeoutMs` | `idle_timeout_ms` | 550 | Silence after the last audio that ends the utterance when no end of speech arrives. |
| `partialIntervalMs` | `partial_interval_ms` | 400 | Shortest time between two partial results. |
| `minNewSamplesForPartial` | `min_new_samples_for_partial` | 4000 | New audio needed before another partial (4000: 250 ms). |
| `minNewSamplesForFinal` | `min_new_samples_for_final` | 1600 | Below this much new audio since the last partial, that partial is the final result (1600: 100 ms). |
| `minAudioMs` | `min_audio_ms` | 200 | Shorter audio gives an empty result: the model invents words for a click. |
| `maxTokens` | `max_tokens` | 400 | Longest text for one stretch of audio (30 to 35 s), in tokens; stops a decoder that repeats itself. |

## Models and licenses

| Files | Source | License | Fetched by |
| --- | --- | --- | --- |
| `cohere-transcribe-2.0-nano-Q8_0.gguf` (decoder, 90 MB), `mmproj-cohere-transcribe-2.0-nano-Q8_0.gguf` (audio encoder, 383 MB) | [ggml-org/cohere-transcribe-2.0-nano-GGUF](https://huggingface.co/ggml-org/cohere-transcribe-2.0-nano-GGUF) | Apache 2.0 | `VASDK_3P_IMPL/cmake/DownloadCohereTranscribeModel.cmake`, or `vasdk models pull` |

Runtime: [llama.cpp](https://github.com/ggml-org/llama.cpp) and its `mtmd` library, MIT, on the [ggml every provider shares](../building.md#one-ggml).

All of them, and what `mtmd` compiles in, are listed in [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) and in [Providers, sources and licenses](../provider-catalog.md#sources-and-licenses). An app that ships this provider ships these licenses with it ([vasdk-app](../../skills/vasdk-app/SKILL.md#licenses-ship-with-the-app)).

## Usage

From an engine config:

```textproto
providers {
  stt {
    id: "cohere-transcribe"
    options { [type.googleapis.com/vasdk.providers.CohereTranscribeOptions] { language: "ar" } }
    fallback: "whistle"
  }
}
```

From C++:

```cpp
#include "CohereTranscribe/CohereTranscribeProvider.h"

va::thirdparty::stt::CohereTranscribeOptions options;
options.modelDir = "...";
options.language = "ar";
auto provider = std::make_shared<va::thirdparty::stt::CohereTranscribeProvider>(options);
// TranscriptionFrameProcessor(provider); setAudioConfiguration() (16 kHz mono) before the pipeline starts
```

## How it works

```mermaid
flowchart LR
    In["AudioFrame while the user speaks"] --> Processor["TranscriptionFrameProcessor"]
    Processor -->|"writeAudioData() / commitEndOfSpeech()"| Provider["CohereTranscribeProvider<br/>(its own thread)"]
    Provider -->|"the utterance so far"| Encoder["audio encoder<br/>(mtmd)"]
    Encoder -->|"cross attention"| Decoder["text decoder<br/>(llama.cpp)"]
    Prompt["prompt: punctuation,<br/>verbatim or clean, language"] --> Decoder
    Decoder -->|"most likely token, until the end of the text"| Provider
    Provider -->|"partial, final"| Processor
    Processor --> Out["TranscriptionFrame"]
```

- **Long audio:** the decoder attends to at most 35 seconds. `mtmd` cuts longer audio at quiet points, each stretch is transcribed on its own, and the texts are joined.
- **Silence:** Cohere's own feature extractor adds faint noise to the audio, and `mtmd` doesn't. Without it the model writes words for digital silence, so the provider adds it.
- **Confidence** is the mean probability the model gave the tokens it chose.
- **llama.cpp's messages:** only its errors are logged, through spdlog. llama.cpp has one log handler per process, so this also holds for the local LLM until its transport sets its own.

**Speed** (Apple M3 Pro, a 6.6 s utterance, without loading): 0.27 s on 8 CPU threads, 0.37 s on 4, 0.72 s on 2, 0.12 s on the GPU. The first utterance on the GPU takes longer, while Metal compiles its shaders. It uses about 750 MB of memory. Not measured on a phone.

## Tests

| Test | Kind | Needs | Run |
| --- | --- | --- | --- |
| `vasdk_cohere_transcribe` | unit: a known utterance in one call and streamed, a cleared buffer, silence and clicks, audio over 35 s, the detected language, refused options | the model, the evaluation set's clips | `ctest --test-dir build -R vasdk_cohere_transcribe` |
| `vasdk_offline_conversation` | integration: its `CohereTranscribe` case, a spoken booking | the models | `ctest --test-dir build -R "vasdk_offline_conversation.*CohereTranscribe"` |
| `vasdk_eval_stt_cohere_transcribe_oneshot`, `vasdk_eval_stt_cohere_transcribe_streaming` | evaluation: LibriSpeech and FLEURS speech against what was said ([Evaluation](../evaluation.md)): WER 2.4% English, 4.9% French | the evaluation set (skipped without) | `ctest --test-dir build -L eval` |

A test that needs a model reports "skipped" without it.
