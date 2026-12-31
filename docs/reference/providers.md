# Provider interfaces

*Reference for every provider (backend) interface in the core library. Headers under [`VASDK/include/VASDK/`](../../VASDK/include/VASDK/) are the source of truth if this page and the code ever disagree.*

A **provider** is the swappable engine behind a pipeline stage: the thing that actually detects speech, transcribes it, synthesizes a voice, or runs the model. Processors orchestrate; providers compute. Every provider interface is a plain abstract C++ class - implement it, hand it to the matching processor, and the rest of the pipeline neither knows nor cares what's behind it.

Every provider has `getName()`. It defaults to the class name without namespaces (`SileroVAD`, via `va::shortTypeName`), so a custom provider needs no extra code to show up in logs and on the WebRTC page.

```mermaid
flowchart LR
    subgraph Processors["processors (orchestration - core library)"]
        VADP["VADFrameProcessor"]
        STTP["TranscriptionFrameProcessor"]
        TTSP["TTSFrameProcessor"]
        ECP["EchoCancellationProcessor"]
        DSPP["AudioDSPProcessor"]
        TDP["TurnDetectionProcessor"]
        SIP["SpeakerIdentificationProcessor"]
        LSP["LipSyncProcessor"]
        LT["LocalTransport"]
    end
    subgraph Providers["provider interfaces (this page)"]
        VAD["VADProvider"]
        STT["GenericTranscriptionProvider"]
        TTS["GenericVoiceSynthesisProvider"]
        EC["EchoCancellationProvider"]
        DSP["GenericAudioDSPProvider"]
        TD["TurnDetectionProvider"]
        SE["SpeakerEmbeddingProvider"]
        LS["LipSyncProvider"]
        SRC["GenericAudioSource"]
        SNK["GenericAudioSink"]
    end
    subgraph Impls["implementations (VASDK_3P_IMPL - pick per build)"]
        I1["Silero · Energy+ZCR"]
        I2["Whistle · tinyasr · Parakeet · Cohere Transcribe · Moonshine · Whisper.cpp · Gladia · Soniox · Deepgram · Cartesia · Fish Audio · Gradium"]
        I3["Supertonic · PocketTTS · Phonon · MOSS-TTS-Nano · NeuTTS · Soniox · Deepgram · Cartesia · Fish Audio · Gradium"]
        I9["LocalVQE"]
        I4["RNNoise"]
        I5["turn-1-mini · SmartTurn v3"]
        I7["pyannote (WeSpeaker ResNet34)"]
        I8["LipSyncNet · HeadAudio"]
        I6["MiniAudio · SDL3 · FFmpeg"]
    end
    VADP --> VAD --> I1
    STTP --> STT --> I2
    TTSP --> TTS --> I3
    ECP --> EC --> I9
    DSPP --> DSP --> I4
    TDP --> TD --> I5
    SIP --> SE --> I7
    LSP --> LS --> I8
    LT --> SRC & SNK --> I6
```

Sources, GitHub links, and licenses for every implementation: [Providers, "Sources and licenses"](../provider-catalog.md#sources-and-licenses).

Common conventions across all provider interfaces:

- **`AudioConfig`** (`CommonAudioUtils.h`) describes the audio format everywhere: `sampleRate`, `format` (`BYTE`/`SHORT`/`INT`/`FLOAT`), `channels`; `getSampleSizeInBytes()` = size of one sample × channels. Providers receive it at initialization and must handle (or reject) what they're given.
- **Buffers are raw `char*` bytes** in the configured format; offsets and lengths are in **samples**, not bytes, unless a parameter says otherwise.
- **Async providers report through listener interfaces** (STT, TTS) fired from the provider's own thread - implementations must make their listener calls thread-safe from the consumer's perspective, and consumers must not block inside a callback.
- **Optional capabilities default to safe no-ops** (`clearAudioBuffer()`, `cancelSynthesis()`, `waitForData()`, …). You can implement a provider incrementally: the pure-virtual core first, the quality-of-life overrides when you need them. New optional methods are added in this style specifically so existing providers keep compiling - expect the interfaces to grow this way.

---

## Audio I/O

### GenericAudioSource

([`GenericAudioSource.h`](../../VASDK/include/VASDK/GenericAudioSource.h)) Where microphone (or file) audio comes from. Consumed by `LocalTransport`'s capture thread.

| Member | Contract |
| --- | --- |
| `initializeAudioSource(config)` / `releaseAudioSource()` | Acquire/free the device. |
| `startAudioSource()` / `stopAudioSource()` / `isAudioSourceStarted()` | Begin/end capture. |
| `isAudioSourceReady()` | Device usable? |
| `readAudio(buffer, offset, length)` | Fill `buffer` (offset/length in **samples**); return samples read, `-1` on error. |
| `getAvailableAudioSamples()` | Samples ready to read; `-1` = streaming/unknown (default). A microphone reports it, so that [the playback reference](transports.md#the-playback-reference) lines up when the first read comes late. |
| `waitForData(timeoutMs)` *(optional)* | Block until data is available. Default returns `true` immediately (polling-compatible); override with a condition variable to eliminate capture-thread sleeps and dropped frames under CPU load. |

### GenericAudioSink

([`GenericAudioSink.h`](../../VASDK/include/VASDK/GenericAudioSink.h)) Where playback audio goes. The barge-in-related members are what distinguish a good implementation:

| Member | Contract |
| --- | --- |
| `initializeAudioSink(config)` / `releaseAudioSink()` / `startAudioSink()` / `stopAudioSink()` / `isAudioSinkStarted()` / `isAudioSinkReady()` | Lifecycle, mirroring the source. |
| `writeAudio(buffer, offset, length)` | Queue samples for playback; return samples written, `-1` on error. |
| `getPendingAudioBytes()` *(optional)* | Bytes queued but not yet played (default 0). Used by drain logic to know when playback truly finished. |
| `flushAudio()` *(optional)* | Instantly discard queued audio (barge-in). |
| `fadeAndFlush()` *(optional)* | Ramp down then discard - prevents the audible click of a hard cut. Default falls back to `flushAudio()`. |
| `holdPlayback(mode, held, duckGainDecibels)` *(optional)* | Duck or pause playback while a barge-in is pending classification as a [back-channel](processors.md#back-channels-speech-over-the-agent-that-isnt-an-interruption); `held = false` releases it. Pause must keep queued audio so it resumes from the same sample. Default no-op. The MiniAudio, SDL and AAudio sinks implement it; pull-model sinks can reuse the header-only `PlaybackHoldEnvelope`. |
| `setPlaybackCallback(cb)` *(optional)* | Fired per block actually sent to hardware; for playback-synchronized visualization. |
| `setReferenceCallback(callback)` *(optional)* | Every block given to the device, silence, ducks and pauses included, on the device's thread: what [echo cancellation](#echocancellationprovider) needs. A skipped block would shift the reference in time. Returns `false` when the sink can't (the default); MiniAudio and AAudio do it, SDL doesn't. |

---

## VADProvider

([`VADProvider.h`](../../VASDK/include/VASDK/VADProvider.h)) Answers one question per audio block: *where is speech in this buffer?* Stateless from the caller's perspective.

```cpp
struct VADResult { size_t offset; size_t length; float confidence; }; // samples, samples, 0–1

virtual bool initialize(const AudioConfig&, int bufferSize) = 0;
virtual void release() = 0;
virtual std::vector<VADResult> detectVoiceActivity(const char* buffer,
                                                   size_t offset, size_t numSamples) const = 0;
```

Return one `VADResult` per detected speech region (empty vector = silence). All the temporal logic - debouncing, hesitation vs. end-of-utterance, lookback - belongs to `VADFrameProcessor`, **not** the provider; keep implementations pure per-buffer classifiers. Implementations: Silero (ONNX), Energy+ZCR (no ML, embedded-friendly).

## GenericTranscriptionProvider

([`GenericTranscriptionProvider.h`](../../VASDK/include/VASDK/GenericTranscriptionProvider.h)) Speech-to-text. The largest interface, because it supports both streaming and batch models behind one contract.

**Results** arrive via `TranscriptionResultListener` (set with `setTranscriptionResultListener()`): `onTranscriptionStarted/Stopped`, `onPartialTranscription`, `onFinalTranscription`, `onTranscriptionError`. A `TranscriptionResult` carries text + confidence + segment timing, optional word-level detail (per-word timing/confidence/alternatives), and `languageTags` for detected languages, ordered by first appearance - multiple tags mean code-switching.

**Two feeding modes** - implement whichever fits the model, or both:

| Mode | Method | Fits |
| --- | --- | --- |
| Streaming | `writeAudioData(data, size)` - buffer continuously, emit partials/finals via listener | Cloud STT (Gladia, Soniox, Deepgram, Cartesia, Gradium), local streaming models (Moonshine, tinyasr), models with internal endpointing |
| Batch | `writeFullAudioData(data, size)` - one complete VAD-segmented utterance in, one `TranscriptionResult` back | Local encoder-decoder models (Parakeet, Cohere Transcribe, Whisper; Moonshine and tinyasr support both modes), REST-only cloud STT (Fish Audio) |

`writeFullAudioData` **throws by default** - a provider that doesn't override it is streaming-only, and `TranscriptionFrameProcessor` must run with `setStreamingMode(true)`.

| Optional member | Purpose |
| --- | --- |
| `commitEndOfSpeech()` | VAD says the utterance ended - finalize buffered audio now instead of waiting for an idle timeout. |
| `clearAudioBuffer()` | Barge-in: discard in-progress audio (it may contain the assistant's own voice as echo). Keep prior-turn context at your discretion. |
| `minInterruptConfidence()` | The confidence below which a word or two said over the assistant doesn't interrupt it (default 0.6). Return a lower one if your correct short answers score low, as tinyasr does (0.2). |
| `setTimingObserver(observer)` | Report per-stage inference latency (e.g. `"encoder"`, `"decoder"`) into the metrics system. |

Plus lifecycle (`initializeTranscriptionProvider`, `start/stopTranscriptionProvider`, `isTranscriptionProviderRunning`, `releaseTranscriptionProvider`) and audio config get/set.

## GenericVoiceSynthesisProvider

([`GenericVoiceSynthesisProvider.h`](../../VASDK/include/VASDK/GenericVoiceSynthesisProvider.h)) Text-to-speech. Audio streams back through `VoiceSynthesisResultListener::onAudioDataReceived(data, size)` chunk by chunk, bracketed by `onSynthesisStarted`/`onSynthesisCompleted` (or `onSynthesisError`).

```cpp
virtual bool synthesizeSpeech(const std::string& text) = 0;
virtual void cancelSynthesis() {}   // optional but important - see below
virtual bool supportsSsml() const { return false; }   // true: synthesizeSpeech() may get a <speak> document
// A part of a reply in another voice or at another pace (say { voice speed }); by default, as synthesizeSpeech()
virtual bool synthesizeStyledSpeech(const std::string& text, const SpeechStyle& style);
```

The **`cancelSynthesis()` contract** is what makes barge-in work: it must be non-blocking, stop audio emission promptly, and still fire `onSynthesisCompleted()` (or `onSynthesisError()`) once cancellation is confirmed - that completion is what lets `TTSFrameProcessor` emit `SynthesisStateFrame{INTERRUPTED}` upstream and unblock the agent state machine. A provider that can't cancel leaves the assistant talking over the user.

Implementations: Supertonic, PocketTTS and MOSS-TTS-Nano (local ONNX), Phonon and NeuTTS (local GGUF on ggml), Soniox, Deepgram, Cartesia, Fish Audio, and Gradium (cloud).

**A voice that runs on this machine** derives from [`QueuedVoiceSynthesisProvider`](../../VASDK/include/VASDK/QueuedVoiceSynthesisProvider.h), as the four local voices do. It covers the whole interface. It queues the texts and speaks them on a worker thread, and sends the started and completed events. A cancel drops only what was queued before it, so a reply sent right after a cancel is still said. It delivers the audio: resampled to the pipeline's rate, converted to its format, optionally pre-buffered. The voice only implements two functions:

```cpp
bool loadEngine() override;                          // on start: load the model
bool synthesizeOne(const std::string& text) override; // on the worker: one text, true when said in full
```

In `synthesizeOne()`, `style()` is the voice and pace the text is to be said in (an agent's `say { voice speed }`); the default style is the voice's own. A model that can't change its pace itself can make the part whole and pass it through `va::audio::timeStretch(samples, count, sampleRate, style().speed)` (same header: WSOLA, same pitch, speed 0.5 to 2), as NeuTTS does. It passes audio to `handoffAudio(pcm, sampleRate)` and ends with `return finishHandoff();`. A delivery thread plays each piece while the next one is synthesized. An engine that streams audio on a thread of its own calls `handoffAudio()` from that thread, as Phonon does. `Delivery::Direct` with `deliverAudio()` also exists, but it skips the pre-buffer (`setPreBufferedSamplesMS()`), so any slow piece is heard as a gap. `onCancel()` stops the engine early; `cancelFlag()` is there for an engine that checks between steps. The provider's destructor calls `stopVoiceSynthesisProvider()`.

## EchoCancellationProvider

([`EchoCancellationProvider.h`](../../VASDK/include/VASDK/EchoCancellationProvider.h)) Takes the assistant's own voice, as the speaker played it, out of what the microphone heard. A provider is only the algorithm: the transport pairs the two signals ([`PlaybackReference`](../../VASDK/include/VASDK/PlaybackReference.h)), and [`EchoCancellationProcessor`](processors.md#echocancellationprocessor) owns the frames, the silence between replies and failures.

```cpp
virtual bool initialize(const AudioConfig& microphone) = 0;     // the format of all three buffers; false: can't work with it
virtual bool cancelEcho(const char* microphone, const char* played, char* output, size_t numSamples) = 0;
virtual size_t getLatencySamples() const { return 0; }          // how far output is behind the input
virtual void reset() {}                                         // another session starts with this instance
```

- `played` is what the speaker played *during* these samples. Its echo comes later, by the devices' latency and the room (tens to hundreds of milliseconds). Finding that delay is the engine's work.
- Pieces come in order and in any size. An engine with a fixed block size keeps what isn't a whole block, writes exactly `numSamples` every time, and reports the delay that causes in `getLatencySamples()`.
- `false` from `cancelEcho()` means it failed: the microphone then passes, echo included, for the rest of the session.
- One instance per session, called from one thread.

[LocalVQE](../providers/localvqe.md) is built in (config id `localvqe`). An app can write its own in C++ (a `ProviderRegistry` factory for `EchoCancellationProvider`), C, Python or Kotlin: [Echo cancellation](engine-config.md#echo-cancellation) has an example.

## GenericAudioDSPProvider

([`GenericAudioDSPProvider.h`](../../VASDK/include/VASDK/GenericAudioDSPProvider.h)) In-line audio processing - noise suppression, dynamic-range compression. Echo cancellation also needs what the speaker plays, so it is [an interface of its own](#echocancellationprovider). The simplest provider interface:

```cpp
virtual std::string getName() const = 0;                        // e.g. "RNNoise"
virtual bool initialize(const AudioConfig&) = 0;
virtual void release() = 0;
virtual size_t processAudio(const char* input, char* output, size_t numSamples) = 0;
```

`processAudio` must write exactly `numSamples` samples of output in the same format as the input - the caller (`AudioDSPProcessor`) advances the clean ring buffer in lock-step with the raw one, so a provider that changes the sample count would desynchronize every downstream offset. Any internal format conversion (e.g. RNNoise wanting floats from 16-bit PCM) is the implementation's job, both directions.

## TurnDetectionProvider

([`TurnDetectionProvider.h`](../../VASDK/include/VASDK/TurnDetectionProvider.h)) Decides when a conversational turn starts or ends - the difference between "the audio went quiet" and "they're done talking; answer now."

```cpp
struct TurnEvaluation {
    Decision decision;    // NONE | TURN_START | TURN_END
    float    confidence;  // 0–1
    transport::TurnStateFrame::TurnActor actor;  // USER | SYSTEM
    transport::TurnStateFrame::TurnType  type;   // NORMAL | INTERRUPT | OVERLAP
};

virtual TurnEvaluation evaluate(const std::shared_ptr<transport::Frame> frame,
                                bool agentIsSpeaking) = 0;
```

`evaluate()` is called per frame (VAD state frames and others); return `NONE` to stay silent, or a `TURN_START`/`TURN_END` decision and `TurnDetectionProcessor` emits the corresponding `TurnStateFrame`. `agentIsSpeaking` is how you classify `INTERRUPT` (user barged in over TTS) vs `NORMAL`. The built-in fallback (no provider) maps VAD `STARTING`→start, `ENDED`→end at VAD confidence; the SmartTurn v3 and turn-1-mini implementations in `VASDK_3P_IMPL` add an end-of-turn model (turn-1-mini streams every audio frame through its state; SmartTurn re-reads the turn), thresholds, rolling averages, and minimum-duration suppression. By default SmartTurn scores a few frames after VAD `ENDED`; `setEvaluateOnPause(true)` (on the `TurnDetectionProvider` base, like `setPauseThreshold`) also scores each frame while the VAD is `PAUSED`/`ENDING`, and a `TURN_END` there - which needs `pauseThreshold()` confidence, default 0.85, since a pause is often just a breath - makes `TurnDetectionProcessor` end the VAD segment early (one inference per paused frame). A `TURN_START` returned on VAD `STARTING` is held by the processor until the VAD confirms speech.

## BargeInClassifier

([`BargeInClassifier.h`](../../VASDK/include/VASDK/BargeInClassifier.h)) Decides, with the conversation's context, whether speech over the agent (or while it thinks) is a back-channel or a real interruption. `AgentStateProcessor` asks it when its [decision mode](processors.md#who-decides-the-word-rules-or-a-model-with-the-context) says so.

```cpp
struct BargeInContext {
    std::string heard;            // the user's words so far
    bool isFinal; float confidence;
    bool agentIsThinking;         // true: does it add to the request, or is it an acknowledgement or a noise?
    std::string agentReply;       // the reply being spoken, private values masked; empty while thinking
    std::string lastUserTurn;     // the request being answered
    std::string conversationSummary;   // empty until a summary is kept
};
virtual BackchannelVerdict classify(const BargeInContext& context) const = 0;   // Backchannel | Interrupt | Undecided
```

`classify()` may block: the processor calls it on a worker thread of its own, one call at a time, and holds the decision for up to `modelTimeoutMs` of audio. `Undecided` (no answer, a failure) leaves it to the word rules. One object may serve several sessions, so it must be thread-safe. The built-in [`LlmBargeInClassifier`](../../VASDK/include/VASDK/llm/LlmBargeInClassifier.h) asks an LLM (`llm::Completion`, any `llm_profiles` entry) for one word: `BACKCHANNEL` or `INTERRUPT`, while thinking `ACKNOWLEDGES` or `ADDS`. A dedicated on-device classifier would implement the same interface.

## SpeakerEmbeddingProvider

([`SpeakerEmbeddingProvider.h`](../../VASDK/include/VASDK/SpeakerEmbeddingProvider.h)) Turns one utterance into a fixed-size voice print. Enrollment and matching (cosine similarity) live in `SpeakerIdentificationProcessor`, so a provider only wraps the model.

```cpp
virtual std::vector<float> computeEmbedding(const float* samples, size_t numSamples) = 0;  // mono, [-1, 1]
AudioConfig getAudioConfig() const;  // format of the pipeline audio, set by the implementation's initialize()
```

Return an empty vector on failure. The `PyannoteSpeaker` implementation in `VASDK_3P_IMPL` (`-DVASDK_BUILD_PYANNOTE_SPEAKER=ON`) runs the embedding model of [pyannote/speaker-diarization-3.1](https://huggingface.co/pyannote/speaker-diarization-3.1) (WeSpeaker ResNet34-LM, ONNX export downloaded at configure time) with a Kaldi fbank front end matched to torchaudio; it needs 16 kHz mono.

## LipSyncProvider

([`LipSyncProvider.h`](../../VASDK/include/VASDK/LipSyncProvider.h)) Turns the assistant's speech into mouth shapes. It hears audio and never sees the text, so it works with every voice, local or cloud, and every script. `LipSyncProcessor` owns the frames, the timing against playback and interrupts.

```cpp
virtual bool initialize(const AudioConfig& audioConfig) = 0;                                 // the speech's sample rate
virtual std::vector<VisemeWeights> process(const float* samples, size_t numSamples) = 0;     // mono, [-1, 1], pieces of any size
virtual int frameStepMs() const = 0;                                                         // the audio each shape covers
virtual int latencyMs() const { return 0; }                                                  // how late a shape is against its sound
virtual void reset() = 0;                                                                    // a new reply, or this one was cut off
```

A `VisemeWeights` is 15 numbers, 0 to 1, indexed by `Viseme`: the shapes avatars are commonly rigged for (`Silence PP FF TH DD KK CH SS NN RR AA E I O U`). They are mouth shapes, not letters or one language's sounds, and they blend: Mandarin's "ü" is `U` and `I` at once. `process()` returns one per completed step and keeps the rest of the audio for the next call. Report smoothing or look-ahead in `latencyMs()`: the processor shows the shapes that much earlier. One instance per session, called from one thread; throwing ends the mouth movement, never the reply. Implementations: [LipSyncNet](../providers/lipsync-net.md) (`lipsync-net`) and [HeadAudio](../providers/headaudio.md) (`headaudio`).

## Understanding: SentenceEncoder and EntityExtractor

Two providers help an [agent](flows.md) understand what was said. An engine config chooses them by id (`providers { sentence_encoder { id } entity_model { id } }`), and a `Session` hands them to the agent. Both are shared by every session, so they must be thread-safe.

### SentenceEncoder

([`EmbeddingNluProvider.h`](../../VASDK/include/VASDK/nlu/EmbeddingNluProvider.h)) Turns a sentence into a vector, so intents can be found by meaning: `EmbeddingNluProvider` compares it with each intent example.

```cpp
virtual std::string name() const = 0;
virtual std::vector<float> encode(const std::string& sentence) const = 0;   // normalized to length 1; empty on failure
virtual std::vector<std::vector<float>> encodeWords(const std::vector<std::string>& words) const;   // optional: one vector per word
```

`encodeWords` is what the `tagger` entity model reads. An encoder without it can't be used for one. `MiniLmSentenceEncoder` (all-MiniLM-L6-v2, id `minilm`) implements both.

### EntityExtractor

([`EntityExtractor.h`](../../VASDK/include/VASDK/nlu/EntityExtractor.h)) An [entity model](flows.md#entity-models): it finds which words say which of the agent's list entities. `EntityCatalog` then resolves those words to values, and lets misspellings count only inside them.

```cpp
virtual std::string name() const = 0;
virtual std::vector<EntitySpan> extract(const std::vector<std::string>& words,     // flow::entityWords(text): lowercased words
                                        const std::vector<EntityLabel>& labels,    // {entity, label, description, examples}
                                        bool sensitive) const = 0;
```

- **Labels:** each one comes from an entity type's `matching { label }` (default: its name) and up to 12 of its values.
- **Spans:** return `{entity, start, length, score}`, indexing `words`, with `score` from 0 to 1 and no two overlapping. `nlu::nonOverlapping(spans)` keeps the best of overlapping ones.
- **`sensitive`:** the words may be a secret answer. An extractor that sends them off the device returns nothing.

Implementations: `GlinerEntityExtractor` in `VASDK_3P_IMPL/GlinerNer` (id `gliner`, `GlinerOptions`), and in the core `TaggerEntityExtractor` and `LlmEntityExtractor`. The ids `tagger` and `llm` are built by `Session` itself, so give yours another id:

```cpp
registry.add<va::nlu::EntityExtractor, acme::MyNerOptions>("myner",
    [](const acme::MyNerOptions& options, const va::engine::ProviderContext& context)
        -> std::shared_ptr<va::nlu::EntityExtractor> {
        auto ner = std::make_shared<MyNer>(context.modelsDir + "/myner", options.threshold());
        if (!ner->initialize()) return nullptr;   // the Runtime fails with "Entity model: ..."
        return ner;
    });
```

Compare it with the others with `eval … --engine-config`, in a copy of the agent tool given your registry (`runAgentTool(argc, argv, registry, &providers)`, see [Checking and testing](flows.md#checking-and-testing-vasdk_agentc)). Don't confuse it with `FlowRegistry::addEntityExtractor`, which finds the values of one `code` entity, such as a database lookup.

---

## Writing a new provider: the checklist

1. **Pick the interface** above and implement the pure-virtual core. Leave the optional overrides for later - the defaults are safe.
2. **Respect `AudioConfig`.** Validate what you're given at initialize time and fail loudly (return `false`) rather than misinterpreting the byte stream.
3. **Own your threads.** If your engine is async, results go out through the listener from your thread - document that, don't block in callbacks, and make `stop*()` join cleanly.
4. **Make it a separate CMake target** under `VASDK_3P_IMPL/` linking against `VASDK`, guarded by a `VASDK_BUILD_<NAME>` option (which defines `VASDK_HAS_<NAME>` for the catalog), so apps opt in per build like every existing provider. Model files, if any, get an entry in the model manifest (`VASDK_3P_IMPL/models/generate_manifest.py`) and a `Download<Name>Model.cmake` script with a `VASDK_DOWNLOAD_*` switch that downloads that entry ([Models](../models.md)).
5. **Follow the third-party code rules:** `namespace va::thirdparty::<category>` (`vad`, `stt`, `tts`, ...), no `static` variables in source files, one options struct with a default for every field (mirrored in the catalog's `options.proto`), and every platform (macOS, Linux, Windows, Android), or a CMake warning, a runtime warning and a note in the docs and README where one can't work.
6. **Register it and document it.** Register it in the provider catalog so an engine config can pick it by id, give it its own page with its options, a usage example and a mermaid flow, and add it to the [provider catalog](../provider-catalog.md) and the root README's provider table.
7. **Record the license.** Add the implementation and its model(s) to [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md).
8. **Test it twice:** a unit test of the provider on its own, and an integration test through the catalog in a real session; both exit 77 ("skipped") without their model or API key. Without hardware, [`MockTransport`](transports.md#mocktransport) injects `AudioFrame`s and asserts on emitted frames - see [testing-with-mock-transport.md](../examples/testing-with-mock-transport.md).

Every file a provider touches (16 of them, from the CMake option to Android), with templates to copy and the commands to verify it: the [`vasdk-provider`](../../skills/vasdk-provider/SKILL.md) skill, plus the skill for its stage (for example [`vasdk-tts`](../../skills/vasdk-tts/SKILL.md)). They are written for coding agents and people alike.
