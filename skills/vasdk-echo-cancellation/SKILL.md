---
name: vasdk-echo-cancellation
description: Echo cancellation in VASDK - taking the assistant's own voice out of the microphone on open speakers (EchoCancellationProcessor, the playback reference from sink to microphone frame, vasdk_session_push_reference), and implementing a new EchoCancellationProvider. Use when the assistant hears or interrupts itself, or when adding an echo engine or making a sink or transport report what it plays.
---

# Echo cancellation

**What it does:** removes what the speaker played from what the microphone heard, before any other stage. It is a stage of its own, not an audio DSP, because it needs a second signal that is aligned in time. The transport brings that signal, `EchoCancellationProcessor` owns the frames, the silence and failures, and an `EchoCancellationProvider` is only the algorithm.

| | |
| --- | --- |
| Interface | `VASDK/include/VASDK/EchoCancellationProvider.h`, [contract](../../docs/reference/providers.md#echocancellationprovider) |
| Processor | `VASDK/include/VASDK/EchoCancellationProcessor.h`, [notes](../../docs/reference/processors.md#echocancellationprocessor) |
| The reference | `VASDK/include/VASDK/PlaybackReference.h`, `enablePlaybackReference()` in `VASDK/include/VASDK/Transport.h`, [how it works](../../docs/reference/transports.md#the-playback-reference) |
| Config | `providers.echo_cancellation`, [engine config](../../docs/reference/engine-config.md#echo-cancellation) |
| Behind it | `reject_echo` ignores the assistant's own words after transcription: keep it on |

## Built in

LocalVQE (`VASDK_3P_IMPL/LocalVQE/`, id `localvqe`, built by default except on Android, and named by the example apps' configs): an adaptive filter and a small neural net on ggml, 16 kHz only, 32 ms behind the microphone ([its page](../../docs/providers/localvqe.md)). It leaves noise alone on purpose: its joint echo and noise models made recognition worse in every condition measured. An app can write its own engine in C, Python or Kotlin (`vasdk_providers_add_echo_cancellation`, `Providers.echo_cancellation`, `Providers.echoCancellation`).

Sinks that report what they play: MiniAudio and AAudio. SDL doesn't, and WebRTC needn't (the browser cancels its echo). An app that plays the speech itself calls `vasdk_session_push_reference`.

## Contract pitfalls

- **Take the reference at the device**, never from TTS frames: speech waits in the sink's queue for seconds, and a copy taken earlier misses ducks, pauses and the fade of an interruption.
- **Silence counts.** The two signals are matched by sample count, so a block of silence not reported shifts everything after it.
- `played` is what sounded *during* the microphone's samples. Its echo comes tens to hundreds of milliseconds later, and the engine finds that delay.
- Pieces come in any size and `cancelEcho()` writes exactly `numSamples` each time. A fixed block size becomes a fixed delay, reported by `getLatencySamples()`.
- The processor stops calling the engine after a second of silence (`restAfterMs`) and replays the last 100 ms (`warmUpMs`, or its latency) when speech returns: don't build a second bypass into the engine.
- `reset()` must leave nothing of the last conversation: a runtime reuses instances.

## Adding one

1. The steps, files and code rules in [vasdk-provider](../vasdk-provider/SKILL.md); category `va::thirdparty::echo`, template `VASDK_3P_IMPL/LocalVQE/`.
2. In the catalog it registers as `EchoCancellationProvider`; the runtime calls `initialize()` with the session's input format. Refuse a format it can't work with, and say why in the log.
3. Measure it with `vasdk_provider_eval echo --provider <id>` ([Evaluation](../../docs/evaluation.md)): echo reduction with only the assistant speaking, word error rate with both speaking, and the user alone, who must come through unchanged.

## Tests

How to write, label and register them: [vasdk-testing](../vasdk-testing/SKILL.md).

- Core: `VASDK/tests/echo_cancellation_test.cpp` (pairing, clock drift, rest, failure, formats) and `VASDK/tests/echo_cancellation_session_test.cpp` (a simulated room: the assistant doesn't interrupt itself, the user still can).
- A provider's own (`VASDK_3P_IMPL/LocalVQE/tests/localvqe_test.cpp`, and a session in `VASDK_3P_IMPL/ProviderCatalog/localvqe_session_test.cpp`): pieces of any size, a simulated echo reduced, the user's speech kept, `reset()`, two instances at once.
- A sink: `VASDK_3P_IMPL/MiniAudio/tests/miniaudio_sink_test.cpp`.

## Done when

The [definition of done](../../AGENTS.md#definition-of-done) and the [vasdk-provider](../vasdk-provider/SKILL.md#done-when) checks hold, and someone has talked over it on open speakers with `reject_echo` off.
