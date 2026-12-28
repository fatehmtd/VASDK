# LocalVQE

*Echo cancellation provider, config id `localvqe` (`providers.echo_cancellation`), target `vasdk_localvqe`, build flag `VASDK_BUILD_LOCALVQE` (on by default, off on Android). Source: [`VASDK_3P_IMPL/LocalVQE/`](../../VASDK_3P_IMPL/LocalVQE/). Interface: [`EchoCancellationProvider.h`](../../VASDK/include/VASDK/EchoCancellationProvider.h).*

Takes the assistant's own voice out of the microphone's audio, so a person at open speakers can interrupt the assistant and the assistant doesn't interrupt itself. [LocalVQE](https://github.com/localai-org/LocalVQE) is an adaptive filter followed by a small neural net (200 thousand weights, 2.9 MB), on the ggml that Phonon and llama.cpp already use. It runs on the CPU, uses about 11% to 14% of one core on an Apple M3 Pro while the assistant speaks, and adds 32 ms. It is built by default, except on Android, and a session uses it when its config names it. The example apps' configs do: `ECHO_CANCELLATION=none` turns it off there. With headphones, or in a browser (which cancels its own echo), leave it out.

## Platforms

| macOS | Linux | Windows | Android |
| --- | --- | --- | --- |
| on by default | on by default | on by default | opt-in |

On Android most devices cancel echo themselves in the voice-communication mode that [AAudio](aaudio.md) asks for, so LocalVQE isn't built there: try without it first. To add it, pass `-DVASDK_BUILD_LOCALVQE=ON` in the CMake arguments of `VASDK_ANDROID/app/build.gradle`, and put `localvqe.gguf` in the models folder.

## Options

In an engine config, `vasdk.providers.LocalVqeOptions`; in C++, `va::thirdparty::echo::LocalVqeOptions` ([`LocalVqeEchoCancellationProvider.h`](../../VASDK_3P_IMPL/LocalVQE/LocalVqeEchoCancellationProvider.h)). Every field is optional in a config.

| Config field | C++ field | Default | Meaning |
| --- | --- | --- | --- |
| `model_path` | `modelPath` | `<models_dir>/localvqe.gguf` (C++: none, required) | The model file. LocalVQE loads only files it released, by their SHA-256. |
| `threads` | `threads` | 1 | Threads ggml uses. 0: LocalVQE decides, up to 4. |

The microphone's format must be 16 kHz mono 16-bit, a session's default. With any other the session doesn't start, and the log says why.

## How well it does

The full tier of [the evaluation](../evaluation.md), in two simulated rooms. The word error rate (WER) is of the user talking over the assistant:

| Room | Assistant quieter by | Parakeet's WER: before, after | Whistle's WER: before, after |
| --- | --- | --- | --- |
| Small, the echo as loud as the user | 31 dB | 52%, 10% | 82%, 12% |
| Living room, the echo 10 dB louder | 35 dB | 98%, 33% | 105%, 40% |
| Nothing plays: the user alone | - | 2.8%, 3.0% | 8.3%, 8.1% |

On one recording of a MacBook's own speakers and microphone, the assistant was 18 dB quieter in the first 3 seconds and 30 dB after, and Silero took it for speech once instead of 14 times.

**What it can't do:**

- The first seconds of a conversation let some echo through, while it learns the room. Leave [`reject_echo`](../reference/engine-config.md#turn-taking) on, which ignores the assistant's own words after transcription, and set [`echo_cancellation { mute_first_ms: 3500 }`](../reference/engine-config.md#echo-cancellation) when the assistant speaks first: misheard echo gets past `reject_echo`.
- A speaker much louder than the user, or driven until it distorts, leaves words of the user unrecognized. Turn it down.
- It leaves background noise as it is. LocalVQE's other models also remove noise and reverberation, but Whistle and Parakeet did worse on what they leave in every condition measured.
- LocalVQE's authors warn that it may weaken distressed speech (screaming, crying). Don't rely on it in emergency or safety-critical use.

## Models and licenses

| Files | Source | License | Fetched by |
| --- | --- | --- | --- |
| `localvqe.gguf` | [LocalAI-io/LocalVQE](https://huggingface.co/LocalAI-io/LocalVQE) (revision `29ca3849`, `localvqe-v1.4-aec-200K-f32.gguf`) | Apache 2.0 | manifest id `localvqe`: `DownloadLocalVqeModel.cmake` (`VASDK_DOWNLOAD_LOCALVQE_MODEL`), `vasdk models pull localvqe` |

Library: [localai-org/LocalVQE](https://github.com/localai-org/LocalVQE) (commit `cf5bac96`, Apache 2.0) on [ggml](https://github.com/ggml-org/ggml) (MIT). Both, and what the model was trained on, are in [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md).

## Usage

In an engine config, with the session's own microphone and speaker:

```textproto
providers {
  audio_input { id: "miniaudio" }
  audio_output { id: "miniaudio" }
  echo_cancellation { id: "localvqe" }
}
```

An app that plays the speech itself also says what its speaker plays, with `vasdk_session_push_reference` ([Echo cancellation](../reference/engine-config.md#echo-cancellation)).

In a pipeline built by hand:

```cpp
#include "LocalVQE/LocalVqeEchoCancellationProvider.h"

va::thirdparty::echo::LocalVqeOptions options;
options.modelPath = modelsDir + "/localvqe.gguf";
auto provider = std::make_shared<va::thirdparty::echo::LocalVqeEchoCancellationProvider>(options);
provider->initialize(microphoneFormat);
auto echo = std::make_shared<va::pipeline::EchoCancellationProcessor>(provider, microphoneFormat);   // right after the input
```

## How it works

```mermaid
flowchart LR
    In["AudioFrame + what the speaker played"] --> Processor["EchoCancellationProcessor"]
    Processor -->|"cancelEcho(microphone, played)"| Provider["LocalVqeEchoCancellationProvider<br/>blocks of 256 samples"]
    Provider -->|"block"| Filter
    subgraph Engine["LocalVQE"]
        Filter["adaptive filter: finds the delay, learns the room"] --> Net["neural net: the echo the filter leaves"]
    end
    Net --> Provider
    Provider -->|"as many samples as came in"| Processor
    Processor --> Out["AudioFrame, 32 ms behind the microphone"]
```

LocalVQE works in blocks of 256 samples (16 ms) and is one block behind. The provider keeps what isn't a whole block for the next call, which costs one more block, so pieces of any size give the same output and the delay is always 32 ms. It runs on the pipeline's thread, one instance per session. Between replies the [processor](../reference/processors.md#echocancellationprocessor) rests it, and the user's voice passes untouched.

**The build** compiles four of LocalVQE's source files on VASDK's ggml, without its compact models, which need a patched ggml. CMake changes three things in them: their functions aren't exported, they don't look for ggml libraries in the program's folder, and they print nothing on standard output. LocalVQE's own messages about loading a model go to standard error.

## Tests

| Test | Kind | Needs | Run |
| --- | --- | --- | --- |
| `vasdk_localvqe` | model: pieces of any size, reset, a simulated echo, the user's voice, two at once, what it refuses | `localvqe.gguf` (skipped without) | `ctest --test-dir build -R vasdk_localvqe` |
| `vasdk_localvqe_session` | integration: its options through the registry, a C API session that hears its own speaker | the model (skipped without) | `ctest --test-dir build -R vasdk_localvqe_session` |
| `vasdk_eval_echo_localvqe` | evaluation: two simulated rooms ([Evaluation](../evaluation.md)) | the model, an STT and the evaluation set (skipped without) | `ctest --test-dir build -L eval -R echo` |
