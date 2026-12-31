<p align="center">
    <picture>
        <source media="(prefers-color-scheme: dark)" srcset="docs/assets/vasdk-logo-wordmark.svg">
        <img alt="VASDK" src="docs/assets/vasdk-logo-wordmark-dark.svg" width="512">
    </picture>
</p>

A C++17 framework for building voice assistants that listen, think, and talk back, running anywhere from a desktop, an Android device, a car head unit, etc... VASDK is not a wrapper around a single vendor's API. It's a pipeline runtime plus a set of interchangeable provider implementations for VAD, speech-to-text, turn-detection, LLM reasoning, tool calling and text-to-speech, and it can run the whole loop fully offline on ONNX models if you need it to.

## Demo

### Android app

![Android app demo](assets/videos/vasdk-android-demo.gif)

[Full video](https://github.com/fatehmtd/VASDK/raw/master/assets/videos/vasdk-android-demo.mp4)

### Call center pipeline

![Call center pipeline demo](assets/videos/vasdk-callcenter-demo.gif)

[Full video](https://github.com/fatehmtd/VASDK/raw/master/assets/videos/vasdk-callcenter-demo.mp4)

### Lip sync

![Lip sync demo: the character's mouth follows the assistant's voice](assets/videos/vasdk-lip-sync-demo.gif)

[Full video, with sound](https://github.com/fatehmtd/VASDK/raw/master/assets/videos/vasdk-lip-sync-demo.mp4). The mouth follows the voice, here in the WebRTC demo page, with [LipSyncNet](docs/providers/lipsync-net.md), our own 306 KB net. The voice is [Phonon](docs/providers/phonon.md), its English model.

### Browser calls over WebRTC

Build with `-DVASDK_BUILD_LIBDATACHANNEL_WEBRTC=ON`, then talk to an agent with an LLM behind it from your browser:

```bash
./build/VASDK_APP/VASDK_Pipeline --config VASDK_APP/config/engine.txtpb \
  --agent VASDK_APP/agents/garage-menu/agent.txtpb --env-file .env --webrtc-port 8080
```

Open `http://127.0.0.1:8080`: the browser becomes the mic and speaker, and the page shows the agent's state, the conversation and per-turn latency live. The agent answers what it understands (booking, prices, opening hours) and the LLM chats about everything else. See [VASDK_Pipeline](docs/apps/pipeline.md#an-agent-and-the-llm-together) and [WebRtcTransport](docs/reference/transports.md#webrtctransport).

## Why this exists

VASDK took shape while I was designing a production in-vehicle voice assistant. Strong voice-agent SDKs like Pipecat and LiveKit Agents exist, but they are Python-first and cloud-friendly, and an in-vehicle product has unreliable connectivity, strict latency budgets, ARM targets and no room for a Python interpreter in the critical path. VASDK keeps the idea that makes those frameworks pleasant to use (a pipeline of typed frames flowing through composable processors) and reimplements it natively in C++, assuming from day one that any stage might be a local ONNX or GGUF model instead of an HTTP call. Every backend is a separate CMake target: you link the ones you need and the rest never touch your binary.

The project is young and moving fast: [0.1.0](https://github.com/fatehmtd/VASDK/releases/tag/v0.1.0) is its first release. See [what's mature and what's moving](docs/overview.md#whats-mature-and-whats-moving). Treat headers as the source of truth over the docs.

## Use it in your project

VASDK ships as a C library, `vasdk_c`. It is one shared library with the [C API](docs/reference/c-api.md) and the providers built in, and exports nothing else ([what a new version may change](docs/reference/c-api.md#stability)). The full C++ API comes from source, or from an install built against installed dependencies (`find_package(VASDK COMPONENTS cpp)`). [Using VASDK in your project](docs/integrating.md) covers each path: targets, flavors, options and packages.

```cmake
# From source: the C++ API (VASDK::VASDK, VASDK::providers) or the C library (VASDK::c)
include(FetchContent)
FetchContent_Declare(VASDK GIT_REPOSITORY https://github.com/fatehmtd/VASDK.git GIT_TAG master)
set(VASDK_FLAVOR default)   # permissive licenses only; without it, NeuTTS and its license too
FetchContent_MakeAvailable(VASDK)
target_link_libraries(my_app PRIVATE VASDK::VASDK VASDK::providers)

# Installed (cmake --install, a release archive): the C library
find_package(VASDK REQUIRED)
target_link_libraries(my_app PRIVATE VASDK::c)
```

pkg-config (`pkg-config --cflags --libs vasdk`) works too, and C++ programs on the prebuilt library use the header-only `<VASDK/c/vasdk.hpp>`. Conan builds it with [the recipe in the repository](docs/integrating.md#conan). From 0.1.0, the first release, each one ships the C library as archives per platform and flavor on [GitHub](https://github.com/fatehmtd/VASDK/releases) ([Release archives](docs/integrating.md#release-archives)); Homebrew, PyPI and Maven Central (`com.vasdk`) are on the way ([Packages](docs/integrating.md#packages)).

No package ships model files. The `vasdk` command installed with the library downloads them, checks their SHA-256 and puts them where sessions look ([Models](docs/models.md)):

```bash
vasdk models pull --config engine.txtpb     # what the config's providers load
```

A config that names NeuTTS, as the sample apps' do, needs its license accepted: accept the terms on its [model page](https://huggingface.co/neuphonic/neutts-mini-1), set `HF_TOKEN` and add `--accept-license`. Without them `pull` still downloads the other models, and exits with an error.

## Quick start

You need CMake 3.21+, a C++17 compiler, git and a network connection. Everything else (C++ dependencies, libcurl and protobuf if they aren't installed, model files) is fetched at configure time. Details: [Building VASDK](docs/building.md).

```bash
git clone https://github.com/fatehmtd/VASDK.git
cd VASDK
cmake -B build -S . -DVASDK_BUILD_APPS=ON      # the SDK alone without the flag; the sample apps are optional
cmake --build build --config Release
```

[NeuTTS](docs/providers/neutts.md), the default voice, is gated on Hugging Face: before you configure, accept the [model's terms](https://huggingface.co/neuphonic/neutts-mini-1) and export `HF_TOKEN`. Without it, [PocketTTS](docs/providers/pocket.md) speaks instead. **NeuTTS's license allows commercial use only under 1 million USD of yearly revenue**, its audio included. To build without it, pass `-DVASDK_BUILD_NEUTTS=OFF`.

Then give it an LLM to talk to and run it:

```bash
cp .env.example .env   # fill in LLM_API_KEY (or OPENROUTER_API_KEY / OPENAI_API_KEY) and LLM_MODEL
./build/VASDK_APP/VASDK_Pipeline
```

Set `LLM_MODEL` too, not only the key: the default endpoint is OpenRouter, which expects `provider/model` names (`openai/gpt-4o`, `anthropic/claude-sonnet-4-5`, …). Without it the app starts but fails on the first LLM request. To stay fully offline, build llama.cpp instead and pass `--llm-model-path` ([VASDK_Pipeline guide](docs/apps/pipeline.md)).

That's a full voice loop: mic in, VAD, speaker tracking, transcription, LLM turn with tool calling, synthesis, speaker out. The repository has five apps to run and copy from. The three C++ ones build with `-DVASDK_BUILD_APPS=ON` (or `cmake --preset apps`) and are never part of a plain build or install:

| App | What it is | Run |
| --- | --- | --- |
| [VASDK_Pipeline](docs/apps/pipeline.md) | General-purpose desktop assistant: barge-in, tools, metrics, browser calls | `./build/VASDK_APP/VASDK_Pipeline` |
| [VASDK_CallCenter](docs/apps/callcenter.md) | A phone call answered by agent files: caller lookup, forms with read-backs, handoff to a person; runs with no LLM | `./build/VASDK_CALLCENTER_APP/VASDK_CallCenter` |
| [VASDK_Car](docs/apps/car.md) | In-car assistant built from ten verticals, with a live dashboard and proactive alerts | `./build/VASDK_CAR_APP/VASDK_Car` |
| [VASDK_PYTHON_APP](docs/apps/python.md) | Kitchen assistant on the [Python binding](bindings/python/README.md) | `python VASDK_PYTHON_APP/app.py --demo` |
| [Android](docs/apps/android.md) | The full stack on a phone, in Kotlin over JNI, with device tools | see the guide |

With Visual Studio or Xcode, binaries land under an extra `Release/` folder (e.g. `./build/VASDK_APP/Release/VASDK_Pipeline`).

To see how the local providers do on real speech (word error rates, VAD F1, turn accuracy, TTS intelligibility), configure with `-DVASDK_BUILD_TESTS=ON -DVASDK_DOWNLOAD_EVAL_DATA=ON` and run `ctest -L eval`, or `vasdk_provider_eval all --report <dir>` for a report ([Evaluation](docs/evaluation.md)).

Beyond C++, the [C API](docs/reference/c-api.md) has [Python](bindings/python/README.md) and [Kotlin](bindings/kotlin/README.md) (JVM and Android) bindings, level with the C++ API: agents, spoken sessions, every control, and providers and processors written in them. Both load the C library and are optional and off by default: `-DVASDK_BUILD_PYTHON_BINDING=ON`, `-DVASDK_BUILD_KOTLIN_BINDING=ON`.

## Architecture at a glance

Frames carry data, processors act on frames, a pipeline chains processors, and providers are the swappable backends a processor wraps. A voice turn flows left to right as typed frames; interrupts and errors race back right to left:

```mermaid
flowchart LR
    Ring["AudioRingBuffer (shared, lock-free)<br/>AudioFrames carry offsets into it, never samples"]

    subgraph Stages[" "]
        direction LR
        TIn["Transport input<br/>mic/ws/file/mock"]
        VAD["VAD processor<br/><i>Silero · Energy+ZCR</i>"]
        Turn["Turn detection<br/><i>turn-1-mini, SmartTurn v3</i>"]
        STT["STT processor<br/><i>Whistle · tinyasr · Parakeet · Cohere Transcribe<br/>Moonshine · Whisper.cpp · Gradium · Deepgram</i>"]
        LLM["LLM + Tool dispatch<br/><i>llama.cpp · OpenAI · Anthropic</i>"]
        TTS["TTS processor<br/><i>NeuTTS · PocketTTS · Phonon<br/>Gradium · Deepgram</i>"]
        TOut["Transport output<br/>speaker/ws/file"]

        TIn -->|AudioFrame| VAD
        VAD -->|VADStateFrame| Turn
        Turn -->|TurnStateFrame| STT
        STT -->|TranscriptionFrame| LLM
        LLM -->|"TextFrame,<br/>ToolCallFrame ⇄ ToolResultFrame"| TTS
        TTS -->|SynthesisFrame| TOut
    end

    Ring -.-> TIn
    Ring -.-> VAD
    Ring -.-> STT

    TOut -.->|"upstream: ErrorFrame (CRITICAL) · ControlFrame::INTERRUPT (barge-in) · SynthesisStateFrame"| TIn
```

Swapping a provider never touches processor or pipeline code. Read the reference in order: [frames](docs/reference/frames.md) (including [the audio ring buffer](docs/reference/frames.md#the-audio-ring-buffer)), [processors](docs/reference/processors.md), [pipeline](docs/reference/pipeline.md), [providers](docs/reference/providers.md).

## Natural turn-taking

- **Early end of turn, without cutting people off.** SmartTurn v3 scores the audio while the user pauses: a clearly finished turn ends at the pause, an uncertain one waits for real silence. [Details](docs/reference/processors.md#turndetectionprocessor)
- **Back-channels don't interrupt.** "Mm-hmm", "yeah" and "right" said over the agent duck its voice instead of stopping it; real interruptions still cut in. Optionally a small LLM decides with the context ("Tuesday, right" over a read-back is a confirmation, "is it in the garden?" a question), even while the agent thinks, per agent, page or part. [Details](docs/reference/processors.md#back-channels-speech-over-the-agent-that-isnt-an-interruption)
- **Follow-ups are one message.** If a pause ends the turn and the user keeps talking, the in-flight request is cancelled and both utterances go to the LLM together. [Details](docs/reference/llm.md#follow-ups)

## Providers

| Stage | Local / offline | Cloud |
| --- | --- | --- |
| Audio I/O | [MiniAudio](docs/providers/miniaudio.md), [SDL3](docs/providers/sdl.md) | - |
| VAD | [Silero](docs/providers/silero.md) (ONNX), [Energy+ZCR](docs/providers/energy-zcr-vad.md) | - |
| Turn detection | [turn-1-mini](docs/providers/turn-1-mini.md) (English), [SmartTurn v3](docs/providers/smartturn-v3.md) | - |
| Speaker identification | [pyannote](docs/providers/pyannote.md) (WeSpeaker ResNet34-LM, ONNX) | - |
| Lip sync (mouth shapes for an avatar) | [LipSyncNet](docs/providers/lipsync-net.md) (ONNX, any language), [HeadAudio](docs/providers/headaudio.md) (no model file, English) | - |
| Echo cancellation (open speakers) | [LocalVQE](docs/providers/localvqe.md) (GGUF; opt-in on Android, whose devices cancel echo themselves) | - |
| Noise suppression | [RNNoise](docs/providers/rnnoise.md) (not on Android) | - |
| Intent understanding | [all-MiniLM-L6-v2](docs/providers/minilm.md) sentence encoder (ONNX) | - |
| Entity finding | [GLiNER](docs/providers/gliner.md) (ONNX, opt-in), a tagger on MiniLM's word vectors | the agent's LLM |
| STT | [Whistle](docs/providers/whistle.md), [tinyasr](docs/providers/tinyasr.md) (73 languages), [Parakeet](docs/providers/parakeet.md), [Cohere Transcribe](docs/providers/cohere-transcribe.md), [Moonshine](docs/providers/moonshine.md), [Whisper.cpp](docs/providers/whispercpp.md) (WIP), [Voz](docs/providers/voz.md) (Android) | [Gladia](docs/providers/gladia.md) (WIP), [Gradium](docs/providers/gradium-stt.md), [Soniox](docs/providers/soniox-stt.md), [Deepgram](docs/providers/deepgram-stt.md), [Cartesia](docs/providers/cartesia-stt.md), [Fish Audio](docs/providers/fishaudio-stt.md) |
| TTS | [PocketTTS](docs/providers/pocket.md), [Phonon](docs/providers/phonon.md), [MOSS-TTS-Nano](docs/providers/moss.md), [Supertonic 3](docs/providers/supertonic.md), [NeuTTS Mini 1](docs/providers/neutts.md) | [Gradium](docs/providers/gradium-tts.md), [Soniox](docs/providers/soniox-tts.md), [Deepgram](docs/providers/deepgram-tts.md), [Cartesia](docs/providers/cartesia-tts.md), [Fish Audio](docs/providers/fishaudio-tts.md) |
| LLM | [llama.cpp](docs/providers/llamacpp.md), or any OpenAI-compatible local server | OpenAI, Anthropic |
| File / batch audio | [FFmpeg-backed file transport](docs/providers/ffmpeg.md) (not on Android) | - |
| WebRTC (browser calls) | [libdatachannel + Opus](docs/providers/webrtc.md) | - |

On by default: MiniAudio, Silero VAD, turn-1-mini, SmartTurn v3, pyannote, LipSyncNet, HeadAudio, MiniLM, Whistle, tinyasr, NeuTTS, PocketTTS, LocalVQE (not on Android), RNNoise and VizAnim. Each name links to the provider's own page. The [provider catalog](docs/provider-catalog.md) covers how apps pick between them, each provider's options and models, and every source and license. To write one, follow the [provider checklist](docs/reference/providers.md#writing-a-new-provider-the-checklist).

## Documentation

- [Documentation index](docs/README.md): where to start, by role (evaluating, building an app, writing a provider, extending the core).
- [Example apps](docs/apps/README.md) and [worked examples](docs/README.md#worked-examples).
- [Plain-language overview](docs/overview.md) for product and project people.
- [AGENTS.md](AGENTS.md) and [skills](skills/README.md) for coding agents and contributors: one skill per stage (VAD, STT, TTS, LLM, …), for new providers, core components, agents and apps, with the definition of done.

## License

Apache License 2.0. See [LICENSE](LICENSE).

The model weights the build downloads (and the three bundled in the Android app) carry their own upstream licenses. Some limit what you may do: NeuTTS, the default voice, allows commercial use only under 1 million USD of yearly revenue, and Phonon's default models none. [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists every model, its source, and its license.
