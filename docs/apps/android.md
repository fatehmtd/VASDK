# VASDK on Android

`VASDK_ANDROID/` is a Kotlin app (Jetpack Compose) running the full VASDK pipeline natively on-device through a JNI boundary. The same core library and providers that power the desktop apps are cross-compiled per ABI by the Android Gradle Plugin's CMake integration; nothing is reimplemented in Java or Kotlin.

## How it's layered

```mermaid
flowchart TB
    subgraph Kotlin["Kotlin app (Jetpack Compose)"]
        UI["MainScreen / MainViewModel<br/>VoiceOrb · ExpectationBanner · ModelInfoOverlay"]
        Tools["tools/: camera, location, media,<br/>notifications, communication, web, …"]
    end
    subgraph Engine["VasdkEngine.kt"]
        Lifecycle["lifecycle: init → start → stop → release"]
        Listener["Listener: transcripts, LLM chunks, status,<br/>audio features, download progress, tool calls"]
    end
    subgraph JNI["JNI - vasdk_jni.cpp"]
        Bridge["builds the pipeline, bridges callbacks both ways<br/>(incl. nativeGetPromptPreview for model info)"]
    end
    subgraph Native["VASDK core + providers (C++, per-ABI)"]
        Providers["AAudio mic and speaker · SileroVAD · turn-1-mini or SmartTurnV3 · pyannote speaker<br/>STT: Whistle · tinyasr · Parakeet · Cohere Transcribe · Voz · Soniox · Deepgram · Gladia · Gradium · Cartesia · Fish Audio<br/>TTS: PocketTTS · Phonon · MOSS · NeuTTS · Soniox · Deepgram · Gradium · Cartesia · Fish Audio<br/>llama.cpp (local LLM)"]
    end

    Kotlin <--> Engine
    Engine <--> JNI
    JNI <--> Native
```

The native side is the same CMake tree as the desktop build (`externalNativeBuild` points at [`CMakeLists.txt`](../../VASDK_ANDROID/CMakeLists.txt), with `-DVASDK_BUILD_APP=OFF` so only the library and providers are compiled). It runs on [VAEngine](../reference/engine.md), as the desktop app does:
- `VasdkEngine` builds an [engine config](../reference/engine-config.md) from the settings, as the generated protobuf messages (`vasdk.engine` and `vasdk.providers`, Kotlin lite): which providers, their keys and model folders, audio formats, always-on listening, turn-taking and the cloud LLM.
- `nativeInit` receives it serialized and parses it (binary, full protobuf).
- It creates the providers by id from the shared provider catalog, plus the app's own `voz` ([`VozProvider.cpp`](../../VASDK_ANDROID/app/src/main/cpp/VozProvider.cpp)).
- It runs one `Session`. Events from the session feed the `Listener`.
- The local LLM (llama.cpp, `providers.llm` with `LlamaCppOptions`) and speaker tracking (`providers.speaker_embedding` with `PyannoteOptions`) are in the config, so the runtime makes them as it does the other providers. It adds the Android tools and the visualiser to the session; mic and speaker are AAudio, set up by hand for the visualiser's playback hook. ABIs are `arm64-v8a` and `x86_64`; `armeabi-v7a` was dropped because llama.cpp's NEON fallback collides with the NDK's `arm_neon.h` on the 32-bit target, and no realistic test device is armv7-only.

## The Kotlin API surface

`VasdkEngine` is the single entry point: a thin singleton wrapper over the native pipeline with an `init / start / stop / release` lifecycle and a `Listener` interface for everything coming back up: transcripts (partial and final), streamed LLM response chunks (with an `isExpecting` flag when the LLM's reply is itself a question awaiting a spoken answer), agent status changes, pipeline errors, VizAnim audio feature vectors for UI animation, and model download progress.

`setBackchannelConfig(enabled, pendingPlaybackMode, historyMode, tailOverlapMode, duckGainDecibels, duckDurationMs)`, called after `init` and before `start` (it is ignored otherwise), chooses how speech over the assistant is handled ([back-channels](../reference/processors.md#back-channels-speech-over-the-agent-that-isnt-an-interruption)). The defaults are on, `DUCK`, `DROP`, `TREAT_AS_TURN` and a −12 dB duck lasting at least 2500 ms, so a "mm-hmm" ducks the assistant instead of cutting it off. `AAudioSink` applies the duck and pause on the audio callback thread.

`getModelInfo()` returns a `ModelInfo` snapshot (which model is loaded, its chat format, the current system prompt, every tool currently registered with its parameters, and a raw preview of the actual prompt/request payload) for the in-app "model info" screen:

```mermaid
sequenceDiagram
    participant UI as MainScreen
    participant VM as MainViewModel
    participant Engine as VasdkEngine.kt
    participant JNI as vasdk_jni.cpp
    participant Native as PromptTemplate / LLMTransport

    UI->>VM: request model info
    VM->>Engine: getModelInfo()
    Engine->>JNI: nativeGetPromptPreview()
    JNI->>Native: render preview (local: PromptTemplate::create,<br/>cloud: previewRequestPayload())
    Native-->>JNI: system prompt, tools, raw prompt
    JNI-->>Engine: JSON blob
    Engine-->>VM: ModelInfo(isLocal, modelName, chatFormat,<br/>systemPrompt, tools, rawPrompt)
    VM-->>UI: ModelInfoOverlay renders it
```

## An agent before the LLM

`VasdkEngine.agentAsset` names an [agent](../reference/flows.md) in the app's assets. It answers what it understands, and everything else goes on to the LLM as before. The app ships [`agents/phone/agent.txtpb`](../../VASDK_ANDROID/app/src/main/assets/agents/phone/agent.txtpb): "call mom" finds the contact by name in the phone book, asks "Call Mom?", and calls on a yes. "Turn on the flashlight" (or "flashlight off", "turn the torch on", "lights on", …, every sentence its [patterns](../reference/flows.md#patterns-and-phrase-sets) spell, with the verbs from the pack beside it, [`phrases.txtpb`](../../VASDK_ANDROID/app/src/main/assets/agents/phone/phrases.txtpb)) switches it at once with the app's `set_flashlight` tool and says "Flashlight on." or, on a phone without a flash, "I couldn't use the flashlight.". "Louder", "quieter" and "set the volume to 8" move the music volume, a [bounded number](../reference/flows.md#bounded-numbers-and-enums) from 0 to the phone's own maximum (`get_volume`), and say "That's as loud as it goes." at the top. "Brighter", "dimmer" and "set the screen to half" move the screen's brightness through four levels, an enum (dim, low, mid, high); changing it needs the app's "Modify system settings" access, and without it the agent says so. Device commands like these belong in the agent: they work every time, while a small on-device model sometimes answers in words instead of calling its tool. The same conversation runs on the desktop in `ctest` (`vasdk_agent_android_phone`, cases in [`agent-tests/phone/`](../../VASDK_ANDROID/agent-tests/phone/)).

An agent in another language lists its pack in `language_files` ([Languages](../reference/languages.md)). Put the pack beside `agent.txtpb` in the agent's assets folder: the files there are copied with it, but its subfolders aren't.

| Call | Use |
| --- | --- |
| `registerAgentTool(name) { argsJson -> resultJson }` | A tool for the agent's `call_tool` steps, written in Kotlin (`place_call`, `set_flashlight`, `get_volume`, `set_volume` and `set_screen_brightness` here). Declare it in the agent with no `http` (`tools { name: "place_call" }`), so lint and tests know it. |
| `registerAgentStep(paramsType) { params, turn -> stepOutcome { ... } }` | A step for `custom { [type.googleapis.com/<paramsType>] { ... } }`. It gets its params serialized (parse them with the type's class, `Points.parseFrom(params)`) and the turn's text, flow and page (`AgentTurn`), and returns a [`StepOutcome`](../../VASDK/proto/vasdk/flow/step_outcome.proto) message: values to set, texts to say, a target. |
| `setEntityValues(name, valuesJson)` | Replaces a dynamic entity's values: `ContactsEntity.values(context)` gives the phone book as `@contact` (number as the value, the name as spoken and said). |
| `events` | A `SharedFlow<Event>` of every engine event, each a [`vasdk.engine.Event`](../../VASDK/proto/vasdk/engine/events.proto): `engine.events.collect { if (it.hasAgentReply()) show(it.agentReply.text) }`. |

For example, a step that reads its params and sets a session value, and the agent's replies shown as they come:

```kotlin
import com.google.protobuf.Struct
import com.google.protobuf.value
import kotlinx.coroutines.launch
import vasdk.flow.stepOutcome

engine.agentAsset = "agents/phone/agent.txtpb"
// custom { [type.googleapis.com/google.protobuf.Struct] { fields { key: "points" value { number_value: 120 } } } }
engine.registerAgentStep("google.protobuf.Struct") { params, turn ->
    val points = Struct.parseFrom(params).fieldsMap["points"]?.numberValue ?: 0.0
    stepOutcome {
        set["\$session.points"] = value { numberValue = points }
        say += "You have ${points.toInt()} points."
    }
}
scope.launch {
    engine.events.collect { event ->
        if (event.hasAgentReply()) show(event.agentReply.text)
    }
}
```

Register tools and steps, and set `agentAsset`, before `init()`. They run on a native thread and may block. The app's build generates Kotlin lite classes from VASDK's `.proto` files (the `com.google.protobuf` Gradle plugin, `protobuf-kotlin-lite`), the same messages the native side uses; tools take and give JSON, as their arguments are an LLM's.

The agent can also hand a topic to the LLM with a route's `target: "LLM"`; its steps are the offline answer ([With an LLM](../reference/flows.md#with-an-llm)). Not in the app yet:
- the engine config that `VasdkEngine` builds has a single LLM, so `llm_profiles` ([a model per task](../reference/engine-config.md#different-llms-for-different-tasks)) aren't in its settings;
- the session has no `Options::context`, so `{context}` in the system prompt isn't filled in.

## Triggers while the app is in the background

The agent's triggers work while the app isn't in front. The code is in [`TriggerBridge.kt`](../../VASDK_ANDROID/app/src/main/kotlin/com/vasdk/android/services/TriggerBridge.kt).

- **Schedule triggers.** While the engine runs, it checks schedule triggers every second.
  - Every minute and on `stop()`, the engine saves its trigger state. It also sets an AlarmManager alarm for the next due time: an exact alarm if the user allowed "Alarms & reminders", otherwise within Doze's window. A reboot sets the alarm again.
  - If the engine is running when the alarm rings, it says the reminder itself.
  - If it isn't, a notification asks the user to open the app, because Android 14+ doesn't let an app in the background start the microphone. The restarted engine restores the saved state and says the reminder at its first check, once.
- **Notifications.** With notification access granted, every notification another app posts, except ongoing ones, fires the agent's `notification` app event. `$trigger.payload` holds `{"package", "title", "text", "category"}`:

  ```
  triggers { name: "message" source { app_event { name: "notification" } }
             condition: "$trigger.payload.package = 'com.whatsapp'"
             action { say { text: "A message from $trigger.payload.title." } } }
  ```

Apps that keep their own state can call `Session::nextScheduledTrigger()`, `triggerState()` and `restoreTriggerState()` directly; the JNI uses the same calls.

## Tools and tool confirmation

Tool calls cross the JNI boundary too: when the LLM requests a tool, the native side calls `VasdkEngine.onToolCall` synchronously from a native worker thread, which dispatches into [`tools/`](../../VASDK_ANDROID/app/src/main/kotlin/com/vasdk/android/tools/) against real Android APIs. This is the piece that turns the assistant from a chatbot into something that can act on the device.

| Kotlin file | Native bridge header | Tools |
| --- | --- | --- |
| - | `android_tools.h` | `get_current_datetime`, `generate_random_number`, `convert_units` (pure C++, no JNI round trip) |
| `SystemTools.kt` | `system_tools.h` | `get_battery_status`, `get_device_info`, `get_wifi_info`, `get_network_status`, `get_storage_info`, `get_screen_brightness`, `set_screen_brightness`, `set_ringer_mode`, `get_installed_apps` |
| `MediaTools.kt` | `media_tools.h` | `get_volume`, `set_volume`, `set_flashlight` (its bridge is in `camera_tools.h`), `media_play`, `media_pause`, `media_play_pause`, `media_next_track`, `media_prev_track`, `get_now_playing` |
| `NotificationTools.kt` | `notification_tools.h` | `send_notification`, `set_alarm_or_timer` |
| `CommunicationTools.kt` | `communication_tools.h` | `get_contacts`, `get_call_logs`, `make_phone_call`\*, `get_calendar_events`, `add_calendar_event`, `send_sms`\* |
| `LocationTools.kt` | `location_tools.h` | `get_location`, `navigate_to` |
| `WebTools.kt` | `web_tools.h` | `web_search`, `fetch_url`: the cloud LLM only |
| `WeatherTools.kt` | `web_tools.h` | `get_weather` |
| `CameraTools.kt` | `camera_tools.h` | `capture_photo`, `scan_qr_code` |

\* confirmation-gated, see below.

Not every tool is offered to the LLM. Small on-device models choose tools less reliably as the list grows, so `nativeInit` registers groups (`ToolRegistry`): communication, notifications and alarms, calendar, camera, and `get_weather` for every LLM, plus `web_search` and `fetch_url` for a cloud one. `get_weather` looks the place up with Open-Meteo's geocoding API, then reads its current conditions (no API key). The data is CC BY 4.0, credited in Settings. `web_search` reads DuckDuckGo's Instant Answer API, which answers encyclopedic questions, not live ones such as the weather. `set_alarm_or_timer` used to be two separate tools (`set_alarm`/`set_timer`); they were merged because a small on-device model reliably mishandled the arithmetic ("an alarm in five seconds" became hour=5, minute=0). The merged tool forwards the time expression close to verbatim and does the classification/parsing deterministically in Kotlin instead of asking the model to do it.

Sensitive actions (`make_phone_call`, `send_sms`) aren't blocked behind a UI dialog - there's no one to tap it in a voice-only flow. Instead the tool itself asks the LLM to get a *spoken* confirmation, and re-validates that the confirmed call matches what was actually offered before it fires:

```mermaid
sequenceDiagram
    participant LLM
    participant Tool as CommunicationTools.kt
    participant Signal as ConfirmationSignal
    participant VM as MainViewModel
    participant UI as ExpectationBanner

    LLM->>Tool: make_phone_call / send_sms (confirmed=false)
    Tool->>Tool: cache PendingAction(tool, number, message)
    Tool->>Signal: notifyAwaiting(true)
    Signal->>VM: onAwaitingConfirmationChanged(true)
    Tool-->>LLM: requires_confirmation=true (ask the user out loud)
    LLM->>LLM: speaks the confirmation question (TTS)
    Note over VM: SYNTHESIS_COMPLETED starts the countdown
    VM->>UI: show ExpectationBanner (progress countdown)
    Note over LLM: user replies verbally, turn continues
    LLM->>Tool: same tool, confirmed=true
    Tool->>Tool: isConfirmedMatch(tool, number, message)?
    Tool->>Signal: notifyAwaiting(false)
    Signal->>VM: onAwaitingConfirmationChanged(false)
    Tool-->>LLM: action result (call placed / SMS sent)
```

If `confirmed=true` doesn't match the cached `PendingAction` (a small model can emit `confirmed=true` without ever actually asking), the tool re-issues a fresh confirmation request instead of trusting the flag. The same `ExpectationBanner` also fires for the LLM's own `isExpecting` flag on ordinary spoken questions, not just tool confirmations - `awaitingResponse` in `MainViewModel`'s UI state is the single source of truth either way.

## Merged turns in the chat

When the user pauses mid-sentence, the end-of-turn model can end the turn early. If they go on, the SDK answers both parts as one turn ([Follow-ups](../reference/llm.md#follow-ups)). The chat shows that: each part's final transcript first appears as its own message, then the follow-up transcript (`is_follow_up`, `replaces_transcripts`) folds them into one. The merged message takes the place of the first part, flashes briefly and is labelled "merged · N parts". A reply the assistant had begun to the first part is retracted, since the SDK dropped it. Grey bars sweep over its words, then pulse in place of the thinking bubble. The answer to the merged turn then streams into that same bubble, which resizes to fit, so the void reply turns into the one that replaces it. If no answer comes before the user speaks again, the retracted bubble animates out. Back-channels ("mm-hmm") are dimmed, labelled "not answered", and left out of the merge.

```mermaid
sequenceDiagram
    participant J as vasdk_jni.cpp
    participant V as MainViewModel
    participant C as Chat
    J->>V: onTranscriptReceived("Book a flight", final)
    V->>C: user message, thinking
    J->>V: onTranscriptReceived("to Paris", final)
    V->>C: user message, thinking
    J->>V: onTranscriptReceived("Book a flight to Paris", final, isFollowUp, replaces 2)
    V->>C: mergeFollowUp: one message "merged · 2 parts", thinking
```

The merge is `mergeFollowUp` in [`FollowUpMerge.kt`](../../VASDK_ANDROID/app/src/main/kotlin/com/vasdk/android/FollowUpMerge.kt), a pure function. `MainViewModel` keeps the retracted reply as the placeholder, and `RedactedText` in `MessageItems.kt` draws the bars. The JVM tests (`./gradlew :app:testDebugUnitTest`) are [`FollowUpMergeTest`](../../VASDK_ANDROID/app/src/test/kotlin/com/vasdk/android/FollowUpMergeTest.kt) and [`MainViewModelFollowUpTest`](../../VASDK_ANDROID/app/src/test/kotlin/com/vasdk/android/MainViewModelFollowUpTest.kt). `VasdkEngine` loads its native library when an engine is made, so they run without it.

A false start (the VAD starts on a cough or a door, then falls quiet) arrives as `user_speech` `CANCELLED`. The JNI layer turns it into `SPEECH_CANCELLED`, which takes away the "speaking" bubble and the mic waveform.

## Voice orb and waveform visualization

`VoiceOrb.kt` renders a ChatGPT-style animated orb - five per-band blobs (bass through treble) plus three additively-blended combination blobs - driven by `level` (overall loudness) and `bars` (per-band magnitudes), with a `thinking` mode that swaps the audio-driven energy for a metronome pulse while the LLM is still generating. It uses a blue palette while the mic is live and a red palette while the assistant is speaking. The older five-bar `WaveformIndicator` is still in the codebase but disabled (`USE_WAVEFORM_BARS = false`) in favor of the orb.

`MainViewModel` tracks *which* stream currently owns the waveform, since mic and TTS-output magnitudes differ by orders of magnitude and can't share smoothing state:

```mermaid
stateDiagram-v2
    [*] --> NONE
    NONE --> MIC: onSpeechStarted
    NONE --> SYNTH: agent starts speaking
    MIC --> NONE: hideWaveform() (~210ms fade)
    SYNTH --> NONE: hideWaveform() (~210ms fade)
    MIC --> SYNTH: agent starts speaking
    SYNTH --> MIC: onSpeechStarted

    state MIC {
        [*] --> FALLBACK_M
        FALLBACK_M --> DATA_DRIVEN_M: first onAudioFeatures(MIC, ...)
    }
    state SYNTH {
        [*] --> FALLBACK_S
        FALLBACK_S --> DATA_DRIVEN_S: first onAudioFeatures(SYNTH, ...)
    }
```

`showWaveform(source)` resets to `FALLBACK` (an idle animation) whenever the owning source changes, and `onAudioFeatures(source, features)` only applies incoming native audio features - promoting the mode to `DATA_DRIVEN` - when the frame's source still matches the current owner, so a late frame from the stream that just lost ownership can't corrupt the other one's display.

## Settings and provider switching

`Header.kt` exposes four actions beyond the status pill: animation test (`GraphicEq`), model info (`Info`), new conversation (`RestartAlt`), and settings (`Settings`) - the LLM mode toggle that used to live directly in the header was folded into the settings overlay instead. `SettingsOverlay.kt` lets you swap STT/TTS/end-of-turn/LLM providers at runtime, no rebuild required:

- **Speech-to-Text** - `SttProvider`: `PARAKEET` · `WHISTLE` (on-device, arm64 only) · `VOZ` (on-device, through the Desert Ant Labs Kotlin SDK `ai.desertant:voz`, which downloads its own model; Settings shows the attribution its license requires) · `COHERE_TRANSCRIBE` (on-device, [Cohere Transcribe 2.0 Nano](../providers/cohere-transcribe.md), 14 languages, a 470 MB download) · `TINYASR` (on-device, [tinyasr](../providers/tinyasr.md), English in the app, a 32 MB download) · `SONIOX` · `DEEPGRAM` · `GLADIA` · `CARTESIA` · `FISHAUDIO` · `GRADIUM` (cloud), plus a streaming/one-shot toggle.
- **Text-to-Speech** - `TtsProvider`: `POCKET` · `PHONON` (on-device, `gradium/phonon-31m-en`, Apache 2.0) · `MOSS` (on-device, MOSS-TTS-Nano) · `NEUTTS` (on-device, [NeuTTS Mini 1](../providers/neutts.md), English voice amelia; its license allows commercial use only under 1 million USD of yearly revenue) · `SONIOX` · `DEEPGRAM` · `CARTESIA` · `FISHAUDIO` · `GRADIUM` (cloud).
- **End of turn** - `TurnProvider`: `TURN1MINI` (turn-1-mini, English, the default) · `SMARTTURN` (SmartTurn v3, any language). Both models are bundled in `res/raw`; `init()` extracts and loads only the selected one.
- **Language Model** - on-device/cloud toggle; on-device exposes the same presets as `VasdkEngine.LOCAL_LLM_MODELS`.

"Apply Config" tears down and re-initializes the native pipeline with the newly selected providers. `sttModelDir`/`ttsModelDir` (`parakeet/`, `whistle/`, `voz/`, `cohere_transcribe/` or `tinyasr/`, `pocket_tts/`, `phonon_tts/`, `moss_tts/` or `neutts_mini/` under `cacheDir`) are only meaningful for the currently selected on-device provider - the native side ignores them when a cloud provider is active instead. Choices persist across restarts via `ProviderPreferences`.

## Local LLM on-device

The app runs GGUF models on-device through llama.cpp. Models aren't bundled in the APK; `ModelDownloadService` (a foreground service with notification progress) downloads them on first run, driven by `VasdkEngine`'s download callbacks, alongside the on-device STT (Parakeet/Whistle/Cohere Transcribe/tinyasr) and TTS (PocketTTS/Phonon/MOSS) model files and the pyannote speaker-embedding model (`pyannote/`, always on once downloaded: `engineConfig()` names it, and the session's `SpeakerIdentificationProcessor` logs SAME/NEW speaker per utterance) - VAD (Silero) and turn detection (SmartTurn v3) ship embedded as raw resources instead and are extracted to disk at `init()`. The default model is `LFM2_5Meta` (LFM2.5 230M, chat format `"lfm2.5"`); `Llama-3.2-1B-Instruct` (`"llama3"`), `Qwen2.5-1.5B-Instruct` (`"chatml"`), and `google_gemma-3-1b-it` (`"gemma"`) are also declared as presets in `VasdkEngine.Companion`. The engine needs to know the model's chat format (`LlamaCppOptions.chat_format` in the config) so it renders prompts and tool descriptions correctly for that model; cloud mode (`useLocalLLM = false`) always reports `"openai"` regardless of the actual backing model.

## Building

Open `VASDK_ANDROID/` in Android Studio, or:

```bash
cd VASDK_ANDROID
./gradlew assembleRelease
```

Requirements: compileSdk 35, minSdk 33, NDK 28 (NDK 26 crashes compiling protobuf 36), CMake 3.22+. The native code is generated from the `.proto` files with the build machine's `protoc` 36.2 (Homebrew's, say); without that version, the build downloads it. The Kotlin lite classes come from the Gradle protobuf plugin's own `protoc` (4.29.5, from Maven). The first build downloads the native dependency graph (ONNX Runtime, llama.cpp, sentencepiece, curl, and the rest) per ABI, so expect it to take a while.

For a cloud LLM instead of (or alongside) the local one, provide credentials at build time; they're injected into `BuildConfig`:

- `.env.local` at the repository root (`LLM_API_KEY`, `LLM_ENDPOINT`, `LLM_MODEL`), or
- `local.properties` in `VASDK_ANDROID/` (`llm.apiKey`, `llm.endpoint`, `llm.model`).

`LLM_REASONING_EFFORT` (or `llm.reasoningEffort`) becomes the config's `llm.effort`. Set it to `none` so a thinking model answers at once.

To use the cloud LLM, turn **On-device** off under Language model in Settings.

**An LLM server on the development machine**, such as LM Studio at `LLM_ENDPOINT=http://127.0.0.1:1234/v1/chat/completions`: on the device, 127.0.0.1 is the device itself. Tunnel the port, on an emulator or a USB phone:

```bash
adb reverse tcp:1234 tcp:1234
```

Run it again after the emulator or adb restarts.

**Typing instead of talking**, for testing: [`TestInputReceiver`](../../VASDK_ANDROID/app/src/main/kotlin/com/vasdk/android/services/TestInputReceiver.kt) takes a user turn from adb, as if it was spoken. The reply is spoken and logged:

```bash
adb shell am broadcast -a com.vasdk.android.SAY --es text "what's the capital of France" \
  -n com.vasdk.android/.services.TestInputReceiver
adb logcat | grep -E "LLMProcessor|Synthesizing"
```

Only adb can send it: the receiver requires `android.permission.DUMP`, which apps can't hold.

For the cloud STT/TTS providers (Soniox, Deepgram, Gladia, Cartesia, Fish Audio, Gradium) selectable from the in-app Settings overlay, add their keys the same way:

- `.env.local` (`SONIOX_API_KEY`, `DEEPGRAM_API_KEY`, `GLADIA_API_KEY`, `CARTESIA_API_KEY`, `FISHAUDIO_API_KEY`, `GRADIUM_API_KEY`), or
- `local.properties` (`soniox.apiKey`, `deepgram.apiKey`, `gladia.apiKey`, `cartesia.apiKey`, `fishaudio.apiKey`, `gradium.apiKey`).

Cartesia, Fish Audio and Gradium also take a voice: `CARTESIA_VOICE_ID`, `FISHAUDIO_VOICE_ID`, `GRADIUM_VOICE_ID` (or `cartesia.voiceId`, `fishaudio.voiceId`, `gradium.voiceId`).

All of these are optional at build time - the providers are compiled in regardless, and a missing key only matters if that provider is actually selected at runtime. `.env.local` wins when both are present. Neither file is committed.

NeuTTS's model is gated on Hugging Face: accept its terms there, then set `HF_TOKEN` (or `hf.token` in `local.properties`). Like the other keys, the token ends up inside the APK: use a read-only one, and don't ship that APK. An app for users should get the model another way.

### The Kotlin binding as an AAR

The [Kotlin binding](../reference/kotlin.md) builds as an Android library, `:vasdk`: the sources of `bindings/kotlin`, VASDK's messages, JNA, and `libVASDK.so` (the C API and every provider) per ABI. It's optional, and this app doesn't use it yet:

```bash
cd VASDK_ANDROID
./gradlew -Pvasdk.kotlinBinding=true :vasdk:assembleRelease          # vasdk/build/outputs/aar/vasdk-release.aar
./gradlew -Pvasdk.kotlinBinding=true :vasdk:connectedAndroidTest     # the JVM tests, on a device or emulator
```

An app depends on the AAR and names the device's audio in its engine config (`providers { audio_input { id: "aaudio" } audio_output { id: "aaudio" } }`), or pushes its own. On a device the garage test is skipped: the agent's files aren't there.

### Tests on a device

The native suite, the same `ctest` cases as on the desktop, runs on a device or emulator through adb:

1. Build the tests for the device's ABI with the NDK, then run them:

   ```bash
   cmake -S VASDK_ANDROID -B build/android-x86_64 -G Ninja \
     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
     -DANDROID_ABI=x86_64 -DANDROID_PLATFORM=android-33 -DCMAKE_BUILD_TYPE=Release -DVASDK_BUILD_TESTS=ON
   cmake --build build/android-x86_64
   ANDROID_NDK=... sh VASDK_ANDROID/run-tests-on-device.sh build/android-x86_64 build/VASDK_3P_IMPL/models
   ```

2. [`run-tests-on-device.sh`](../../VASDK_ANDROID/run-tests-on-device.sh) does the rest:
   - It pushes each test and runs it as ctest would. Golden files, entity packs and test commands keep the paths they had at build time.
   - With a models folder, the offline spoken conversation runs. It uses Silero, SmartTurn, Pocket and Phonon (and turn-1-mini in its own run), with Whistle for STT where its engine is built (arm64), or Parakeet otherwise.
   - `vasdk_neutts_synth` runs with `neutts_mini` from the same folder (Japanese and cloning too, when their files are in it).
   - From macOS or Linux, three tests fail (`vasdk_entity`, `vasdk_language`, `vasdk_phrase_set_scopes`): they open source files by the absolute path compiled into them, which a device can't have. From Windows those paths are relative on the device, and resolve.
   - It deletes each binary once its test has run: they're statically linked, and an emulator fills up.
   - On an x86_64 emulator (API 33, 6 GB), all 52 cases pass or skip. The skips are tests whose models weren't pushed: MOSS, a GGUF.
