# tinyasr STT

*Speech-to-text provider, config id `tinyasr`, target `vasdk_tinyasr`, build flag `-DVASDK_BUILD_TINYASR=ON` (on by default). Source: [`VASDK_3P_IMPL/TinyASR/`](../../VASDK_3P_IMPL/TinyASR/). Interface: [`GenericTranscriptionProvider.h`](../../VASDK/include/VASDK/GenericTranscriptionProvider.h).*

[tinyasr](https://github.com/dkaraush/tinyasr)'s small speech models, run by [tiny-asr-pp](https://github.com/fatehmtd/tiny-asr-pp) on the CPU: 73 languages in 38 packs of 30 to 40 MB, with punctuation, word times and partial results while the user speaks. There is no runtime library beside it, and everything is Apache 2.0. Pick it for a language [Whistle](whistle.md) doesn't have, or for French, where it makes fewer than half of Whistle's mistakes ([Evaluation](../evaluation.md#results)). [Parakeet](parakeet.md) and [Cohere Transcribe](cohere-transcribe.md) make fewer still, with models more than ten times the size.

A session uses it when its config names it: with no config, Whistle comes first.

Its limits:

- **One language per session, and no detection.** Set `language`: the default is English.
- **Its confidence says little about short answers.** A correct "Yes" or "Cancel" often scores under 0.6, and a misheard word scores as high. So nearly any word over the assistant that isn't a back-channel phrase [interrupts it](#short-answers-and-interruptions).
- **Arabic needs a sensitive voice detector.** Its authors use Silero thresholds of 0.10 to start and 0.06 to stop. In VASDK, lower Silero's [`threshold`](silero.md#options). Not measured here.
- **Only English and French were measured in VASDK.** Try the others on your own speech before you rely on them.

## Platforms

| macOS | Linux | Windows | Android |
| --- | --- | --- | --- |
| yes | yes | yes | yes |

## Languages and packs

Each pack is one file, `<pack>.tzf.gz`. `language` takes any code of the pack; a region it doesn't list falls back to the base language (`en-US` is `en`).

| Pack | Languages |
| --- | --- |
| `en-es-it-pt` (default) | English `en`, Spanish `es`, Italian `it`, Portuguese `pt` |
| `am` | Amharic `am` |
| `ar` | Arabic `ar`, and by region: `ar-EG` `ar-Levantine` `ar-Gulf` `ar-IQ` `ar-MA` `ar-DZ` `ar-TN` `ar-LY` `ar-SD` `ar-YE` `ar-MR` |
| `be` | Belarusian `be` |
| `bg-sr-hr-bs-sl-mk` | Bulgarian `bg`, Serbian `sr` (Cyrillic) `sr_latn` (Latin), Croatian `hr`, Bosnian `bs`, Slovenian `sl`, Macedonian `mk` |
| `bn` | Bengali `bn` |
| `el` | Greek `el` |
| `en-fa` | English `en`, Persian `fa` |
| `en-km` | English `en`, Khmer `km` |
| `en-ru-uk` | English `en`, Russian `ru`, Ukrainian `uk` |
| `fa` | Persian `fa` |
| `fr-de` | French `fr`, German `de` |
| `gu-bn-pa-si-or-as` | Gujarati `gu`, Bengali `bn`, Punjabi `pa`, Sinhala `si`, Odia `or`, Assamese `as` |
| `he` | Hebrew `he` |
| `hi-mr-ur` | Hindi `hi` `hi-Deva`, Marathi `mr` `mr-Deva`, Urdu `ur` |
| `hu-fi-et` | Hungarian `hu`, Finnish `fi`, Estonian `et` |
| `id-ms` | Indonesian `id`, Malay `ms` |
| `ja` | Japanese `ja`, in Hiragana `ja-Hira`, in Katakana `ja-Kana` |
| `ka-hy` | Georgian `ka`, Armenian `hy` |
| `kk-ky` | Kazakh `kk`, Kyrgyz `ky` |
| `ko` | Korean `ko` |
| `ku` | Kurdish: `ku-Kurmanji` `ku-Sorani` |
| `lt-lv` | Lithuanian `lt`, Latvian `lv` |
| `mn` | Mongolian `mn` |
| `my` | Burmese `my` |
| `nl-sv-no-da-is-af` | Dutch `nl`, Swedish `sv`, Norwegian `no-Bokmål` `no-Nynorsk`, Danish `da`, Icelandic `is`, Afrikaans `af` |
| `pl-cs-sk` | Polish `pl`, Czech `cs`, Slovak `sk` |
| `ro-sq` | Romanian `ro`, Albanian `sq` |
| `ta-te-kn-ml` | Tamil `ta`, Telugu `te`, Kannada `kn`, Malayalam `ml` |
| `tg` | Tajik `tg` |
| `th-lo` | Thai `th`, Lao `lo` |
| `tk` | Turkmen `tk` |
| `tr-az` | Turkish `tr`, Azerbaijani `az` |
| `tt-ba` | Tatar `tt`, Bashkir `ba` |
| `uz` | Uzbek `uz-Latn` (Latin), `uz-Latin-Russian` (mixed), `uz-Cyrl` (Cyrillic), English `en` |
| `vi` | Vietnamese `vi` |
| `yue` | Cantonese `yue` |
| `zh` | Chinese, simplified `zh-Hans` and traditional `zh-Hant` |

### Choosing packs

A source build downloads the English pack only. `TINYASR_MODELS` lists the packs to download:

```bash
cmake -B build                                         # English (with Spanish, Italian, Portuguese): 32 MB
cmake -B build -DTINYASR_MODELS="en-es-it-pt;fr-de"    # and French, German
cmake -B build -DTINYASR_MODELS=all                    # all 38: 1.4 GB
cmake -B build -DVASDK_DOWNLOAD_TINYASR_MODEL=OFF      # none
cmake -B build -DVASDK_BUILD_TINYASR=OFF               # without the provider
```

A name that isn't a pack stops the configure and lists the valid ones. A pack taken off the list stays on disk.

Without a source build, pull packs by id: `tinyasr` for the default one, `tinyasr_<pack>` with underscores for the others.

```bash
vasdk models pull tinyasr tinyasr_fr_de
```

`vasdk models pull --config engine.txtpb` takes the pack for the `language` in the config's options, the first one that has it, else for `TINYASR_LANGUAGE` in the environment, or the default pack when neither is set. The command doesn't read a `.env` file: export the variable, or set the language in the config.

Downloaded packs sit side by side in one folder, and `language` finds the right one by its file name: `fr` is in `fr-de.tzf.gz`. When several packs have the language, the first by name is used; to choose another, make `model_dir` the path of its file. When none has it, the provider doesn't start, and the `fallback` takes over.

The packs load compressed, as they are downloaded. Unpacking one (`gunzip fr-de.tzf.gz`) halves its load time, from about 0.29 s to 0.14 s, and the memory needed while loading, from 140 MB to 70 MB. The provider takes both forms, but the model store and CMake then see the compressed file as missing and download it again.

## Options

In C++, `va::thirdparty::stt::TinyAsrOptions` (in [`TinyAsrTranscriptionProvider.h`](../../VASDK_3P_IMPL/TinyASR/TinyAsrTranscriptionProvider.h)). In an engine config, its own `TinyAsrOptions` message ([options.proto](../../VASDK_3P_IMPL/ProviderCatalog/proto/vasdk/providers/options.proto)) fills them: a field the config leaves unset falls back to its environment variable, then to the struct's default.

| Field | Config field | Default | Meaning |
| --- | --- | --- | --- |
| `modelDir` | `model_dir` | `<models_dir>/tinyasr` | Folder of packs, or the path of one. |
| `language` | `language`, or `TINYASR_LANGUAGE` | `en` | The language spoken, a code of the table above. |
| `beam` | `beam` | 0 | Hypotheses kept while decoding. 0: the library's default, 4. 1 is the fastest, and ignores keywords and hints. |
| `threads` | `threads` | 1 | CPU threads. |
| `lowCpu` | `low_cpu` | false | Decodes partials less often, for a slow device. |
| `keywords` | `keywords` | none | Names and jargon to favour, always. The words the agent expects are added to them. |
| `keywordScore` | `keyword_score` | 0 | How strongly they are favoured. 0: the library's default, 1.3. |
| `silencePaddingMs` | `silence_padding_ms` | 500 | Silence put before and after each utterance. Without it, words said alone are often missed. |
| `secondPassMaxAudioMs` | `second_pass_max_audio_ms` | 3000 | One-shot mode only: when nothing is heard in audio up to this long, a second, slower pass tries. 0: never. |
| `idleTimeoutMs` | `idle_timeout_ms` | 550 | Silence after the last audio that ends the utterance when no end of speech arrives. |

## Models and licenses

| Files | Source | License | Fetched by |
| --- | --- | --- | --- |
| `<pack>.tzf.gz` | [TelegramMessenger/TinyASR](https://huggingface.co/TelegramMessenger/TinyASR), by the authors of [tinyasr](https://github.com/dkaraush/tinyasr) | Apache 2.0 | `VASDK_3P_IMPL/cmake/DownloadTinyAsrModel.cmake`, or `vasdk models pull` |

Library: [tiny-asr-pp](https://github.com/fatehmtd/tiny-asr-pp), Apache 2.0, fetched at a pinned commit and linked in, with [miniz](https://github.com/richgel999/miniz)'s decompressor (MIT) inside. All are listed in [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) and in [Providers, sources and licenses](../provider-catalog.md#sources-and-licenses). An app that ships this provider ships these licenses with it ([vasdk-app](../../skills/vasdk-app/SKILL.md#licenses-ship-with-the-app)).

## Usage

From an engine config, in French:

```textproto
providers {
  stt {
    id: "tinyasr"
    options { [type.googleapis.com/vasdk.providers.TinyAsrOptions] { language: "fr" } }
    fallback: "whistle"
  }
}
```

From C++:

```cpp
#include "TinyASR/TinyAsrTranscriptionProvider.h"

va::thirdparty::stt::TinyAsrOptions options;
options.modelDir = "...";
options.language = "fr";
auto provider = std::make_shared<va::thirdparty::stt::TinyAsrTranscriptionProvider>(options);
// TranscriptionFrameProcessor(provider); setAudioConfiguration() (16 kHz mono) before the pipeline starts
```

### Short answers and interruptions

Over the assistant's voice, a final of one or two words that scores too low is taken for a back-channel, and the assistant carries on. For most recognizers too low is under 0.6. tinyasr brings its own threshold, 0.2 (`minInterruptConfidence()`), because its correct short answers score low. The config's value wins over it:

```textproto
turn_taking {
  backchannel { min_interrupt_confidence: 0.6 }   # fewer false interruptions, and most one-word answers ignored
}
```

Its score doesn't tell a right answer from a wrong one, so 0.2 lets nearly everything through. Measured in one-shot mode on 18 answers and 10 back-channels ("yeah", "mm-hmm") in four macOS voices, each alone and with another voice behind it at 10 and 0 dB:

| Finals of one or two words | Score 0.6 or more | Score 0.2 or more |
| --- | --- | --- |
| Answers heard right | 53 of 138 | 138 of 138 |
| Back-channels heard wrong ("God did." for "got it") | 9 of 23 | 23 of 23 |

A back-channel heard wrong can then interrupt the assistant, unless what was heard is a back-channel phrase too. If that happens often, let a model decide with [`barge_in_decision: MODEL_WHEN_RULES_UNSURE`](../reference/engine-config.md#turn-taking).

Measured on 18 short answers ("yes", "cancel", times, names) in four synthesized voices, through whole sessions:

| | Heard right, one-shot | Heard right, streaming | Median confidence |
| --- | --- | --- | --- |
| tinyasr | 67 of 72 | 67 of 72 | 0.49 |
| Whistle | 63 of 72 | 66 of 72 | 0.9 |

Four of tinyasr's five misses never reached it: the voice detector dropped them. Real recordings of short answers weren't measured.

## How it works

```mermaid
flowchart LR
    In["AudioFrame while the user speaks"] --> Processor["TranscriptionFrameProcessor"]
    Processor -->|"writeAudioData() / commitEndOfSpeech()"| Provider["TinyAsrTranscriptionProvider<br/>(its own thread)"]
    Hints["setContextHints()<br/>and keywords"] --> Provider
    Provider -->|"silence, the utterance, silence"| Session["tinyasrpp session<br/>(one per utterance)"]
    Pack["pack that has the language<br/>(.tzf.gz)"] --> Session
    Session -->|"sentences so far"| Provider
    Provider -->|"partials, one final"| Processor
    Processor --> Out["TranscriptionFrame"]
```

- **One final per utterance:** the library finishes sentence by sentence. The provider collects the sentences and sends one final when the end of speech is committed, or after `idleTimeoutMs` without audio. When nothing was said, the final is empty.
- **Clearing** drops the utterance in progress. One that was already committed still gets its final.
- **Hints** apply from the next utterance on.
- **One-shot mode** (`writeFullAudioData()`) runs on the caller's thread, with a state of its own.
- **Confidence** is the mean of the words' own scores, as the library gives them.
- **Audio** must be 16 kHz mono; anything else refuses to start.

**Speed** (Apple M3 Pro, one thread): live transcription takes about a third of a core while the user speaks, and one-shot runs about 50x faster than real time. In a session, the final arrives about 0.27 s after a short answer ends (median). An evaluation run with one pack loaded peaked at 174 MB of memory. Each session loads its own copy of the pack. Not measured on a phone.

## Tests

| Test | Kind | Needs | Run |
| --- | --- | --- | --- |
| `vasdk_tinyasr` | unit: a known utterance in one call and streamed, one final for several sentences, a word said alone, a cleared buffer, silence, hints, finding the pack, refused languages and audio | the model and the evaluation set's clips; finding the pack needs neither | `ctest --test-dir build -R vasdk_tinyasr` |
| `vasdk_provider_options` | unit: every config field reaches the provider | nothing | `ctest --test-dir build -R vasdk_provider_options` |
| `vasdk_offline_conversation` | integration: its `TinyAsr` case, a spoken booking | the models | `ctest --test-dir build -R "vasdk_offline_conversation.*TinyAsr"` |
| `vasdk_eval_stt_tinyasr_<mode>_<language>`: `oneshot` or `streaming`, `en_US` or `fr_FR` | evaluation: speech against what was said ([Evaluation](../evaluation.md)): WER 6.1% one-shot and 6.0% streaming in English, 8.8% and 8.4% in French | the evaluation set, and for French the `fr-de` pack (skipped without) | `ctest --test-dir build -L eval` |

A test that needs a model reports "skipped" without it.
