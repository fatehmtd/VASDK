# Engine config files

*Reference for engine config files. Source: [`engine_config.proto`](../../VASDK/proto/vasdk/engine/engine_config.proto), [`ProtoFileLoader.h`](../../VASDK/include/VASDK/engine/ProtoFileLoader.h), [`ProviderRegistry.h`](../../VASDK/include/VASDK/engine/ProviderRegistry.h), [`options.proto`](../../VASDK_3P_IMPL/ProviderCatalog/proto/vasdk/providers/options.proto) - the source of truth if this page and the code ever disagree.*

An engine config picks the VAD, STT, TTS and turn-detection providers and the LLM settings at run time, so switching from Whistle to Parakeet, or from PocketTTS to Cartesia, is a file edit instead of a rebuild. The schema is a protobuf message (`vasdk.engine.EngineConfig`); you write it as text proto.

```textproto
# proto-file: vasdk/engine/engine_config.proto
# proto-message: vasdk.engine.EngineConfig
providers {
  vad { id: "silero" }
  stt { id: "whistle" fallback: ["parakeet"] }
  tts {
    id: "cartesia"
    options { [type.googleapis.com/vasdk.providers.CartesiaTtsOptions] { api_key: "${CARTESIA_API_KEY}" } }
    fallback: ["pocket"]
  }
}
llm { endpoint: "${LLM_ENDPOINT:-https://openrouter.ai/api/v1/chat/completions}" model: "${LLM_MODEL}" }
```

Run it with `VASDK_Pipeline --config my-engine.txtpb`, or build an assistant from it in your own app with [`VAEngine`](engine.md). A commented example ships in [`VASDK_APP/config/engine.txtpb`](../../VASDK_APP/config/engine.txtpb).

## Formats

| Extension | Format | Typical writer |
| --- | --- | --- |
| `.txtpb`, `.textproto`, `.pbtxt` | Text proto | People |
| `.json` | [Proto3 JSON](https://protobuf.dev/programming-guides/json/) (`modelsDir`, `"@type"` for options) | Tools, web UIs |
| `.pb`, `.binpb` | Binary | Build steps, mobile apps |

Unknown fields, misspelled names and wrong types are errors. Text-proto errors give the line and column: a misspelled `providrs { }` on line 4 fails with `engine.txtpb:4:10: Message type "vasdk.engine.EngineConfig" has no field named "providrs".`

## Environment variables

Inside quoted strings, `${NAME}` is replaced with the environment variable `NAME`, and `${NAME:-fallback}` uses `fallback` when `NAME` is unset. An unset `NAME` with no fallback fails the load and names the variable and line. Comments are never expanded. Values are escaped, so a quote in a secret cannot end the string it lands in. VASDK_Pipeline loads `.env` first, so variables from it work here. Keep secrets in the environment, not in the file.

## Providers

Each `ProviderSpec` has:

- `id`: which provider to create. When empty, the first one built into the binary is used, in this order. VAD: `silero`. STT: `gradium`, `soniox`, `deepgram`, `cartesia`, `fishaudio`, `gladia`, `whistle`, `moonshine`, `parakeet`, `cohere-transcribe`, `tinyasr`. TTS: `gradium`, `soniox`, `neutts`, `supertonic`, `deepgram`, `cartesia`, `fishaudio`, `moss`, `phonon`, `pocket`. Turn: `turn-1-mini`, `smartturn-v3`; with no turn model built in, the VAD's silence ends the turn. A spec left empty altogether (no `options` or `fallback` either) goes on to the next ones in the list when that one can't be created, and for STT and TTS also when it doesn't start (its model or key is missing), each with a warning in the log.
- `options`: the provider's own options message, written with the `Any` syntax `[type.googleapis.com/<message>] { ... }`. Every field is optional. Unset fields fall back to the provider's environment variable (`SONIOX_API_KEY`, `PHONON_TTS_VOICE`, …), then to its default.

  | Message | Providers | Fields |
  | --- | --- | --- |
  | `vasdk.providers.SileroOptions` | `silero` | `model_path`, `threshold`, `window_frame_size_ms`, `min_silence_duration_ms`, `speech_pad_ms`, `min_speech_duration_ms` ([Silero](../providers/silero.md#options)) |
  | `vasdk.providers.GradiumSttOptions` | `gradium` (STT) | `api_key`, `model`, `language` |
  | `vasdk.providers.SonioxSttOptions` | `soniox` (STT) | `api_key`, `ca_bundle_path`, `model`, `endpoint_detection` |
  | `vasdk.providers.DeepgramSttOptions` | `deepgram` (STT) | `api_key`, `ca_bundle_path`, `model`, `language`, `interim_results`, `smart_format`, `endpointing_ms`, `utterance_end_ms` |
  | `vasdk.providers.CartesiaSttOptions` | `cartesia` (STT) | `api_key`, `ca_bundle_path`, `model`, `language` |
  | `vasdk.providers.FishAudioSttOptions` | `fishaudio` (STT) | `api_key`, `ca_bundle_path`, `language` |
  | `vasdk.providers.GladiaOptions` | `gladia` | `api_key`, `ca_bundle_path`, `region`, `endpointing_seconds`, `max_duration_without_endpointing_seconds` |
  | `vasdk.providers.WhistleOptions` | `whistle` | `model_dir`, `idle_timeout_ms`, `partial_interval_ms`, `language`, `engine_path`, `keywords`, `word_timestamps`, `min_new_samples_for_partial`, `min_new_samples_for_final` |
  | `vasdk.providers.MoonshineOptions` | `moonshine` | `model_dir`, `idle_timeout_ms`, `partial_interval_ms` |
  | `vasdk.providers.ParakeetOptions` | `parakeet` | `model_dir`, timings, and the decoder's tuning ([Parakeet](../providers/parakeet.md#options)) |
  | `vasdk.providers.CohereTranscribeOptions` | `cohere-transcribe` | `model_dir`, `language`, `transcript_mode`, timings, `threads`, `gpu_layers` and limits ([Cohere Transcribe](../providers/cohere-transcribe.md#options)) |
  | `vasdk.providers.TinyAsrOptions` | `tinyasr` | `model_dir`, `language`, `keywords`, `keyword_score`, `beam`, `threads`, `low_cpu`, `silence_padding_ms`, `second_pass_max_audio_ms`, `idle_timeout_ms` ([tinyasr](../providers/tinyasr.md#options)) |
  | `vasdk.providers.VozOptions` | `voz` (the Android app's) | `idle_timeout_ms`, `partial_interval_ms`, `min_new_samples_for_partial`, `min_new_samples_for_final` |
  | `vasdk.providers.GradiumTtsOptions` | `gradium` (TTS) | `api_key`, `voice_id`, `model` |
  | `vasdk.providers.SonioxTtsOptions` | `soniox` (TTS) | `api_key`, `voice`, `ca_bundle_path`, `language` |
  | `vasdk.providers.DeepgramTtsOptions` | `deepgram` (TTS) | `api_key`, `model` (the voice), `ca_bundle_path` |
  | `vasdk.providers.CartesiaTtsOptions` | `cartesia` (TTS) | `api_key`, `voice_id`, `ca_bundle_path`, `model`, `language` |
  | `vasdk.providers.FishAudioTtsOptions` | `fishaudio` (TTS) | `api_key`, `reference_id`, `ca_bundle_path`, `model` |
  | `vasdk.providers.SupertonicOptions` | `supertonic` | `model_dir`, `voice`, `language`, `steps`, `prebuffer_ms`, `speed`, `silence_duration_seconds`, `trim_margin` |
  | `vasdk.providers.MossOptions` | `moss` | `model_dir`, `voice`, `prebuffer_ms`, `threads`, `silence_duration_seconds`, `max_new_frames`, `max_chunk_tokens`, `text_normalization`, `pause_short_seconds`, `pause_long_seconds` |
  | `vasdk.providers.NeuttsOptions` | `neutts` | `model_dir`, `voice`, `language`, `data_dir`, `prebuffer_ms`, `threads`, `seed`, `clone_audio`, `clone_transcript` |
  | `vasdk.providers.PhononOptions` | `phonon` | `model_dir`, `voice`, `language`, `prebuffer_ms`, `normalization_rules`, `temperature`, `duration_delta`, `stream_chunk_frames`, `max_tokens_per_chunk`, `silence_duration_seconds` |
  | `vasdk.providers.PocketOptions` | `pocket` | `model_dir`, `voice`, `steps`, `prebuffer_ms`, `temperature`, `silence_duration_seconds`, `decoder_batch_frames`, `max_chunk_tokens`, `chunk_pause_seconds` |
  | `vasdk.providers.Turn1MiniOptions` | `turn-1-mini` | `model_path`, `threshold`, `post_audio_frames`, `evaluate_on_pause`, `pause_threshold` |
  | `vasdk.providers.SmartTurnOptions` | `smartturn-v3` | `model_path`, `threshold`, `max_audio_duration_seconds`, `post_audio_frames`, `evaluate_on_pause`, `pause_threshold` |
  | `vasdk.providers.MiniLmOptions` | `minilm` (`sentence_encoder`) | `model_dir`, `threads` |
  | `vasdk.providers.GlinerOptions` | `gliner` (`entity_model`) | `model_dir`, `threshold`, `threads` |
  | `vasdk.providers.LibDataChannelWebRtcOptions` | `libdatachannel` (`webrtc`) | `ice_servers`, `port` (8080), `host`, `page`, `gathering_timeout_ms`, `media_timeout_ms`, `max_concealed_packets` ([WebRTC](../providers/webrtc.md#options)) |
  | `vasdk.providers.MiniAudioOptions` | `miniaudio` (`audio_input`, `audio_output`) | `buffer_seconds` (microphone), `speaker_buffer_bytes` |
  | `vasdk.providers.AAudioOptions` | `aaudio` (`audio_input`, `audio_output`) | `buffer_bytes` |
  | `vasdk.providers.RNNoiseOptions` | `rnnoise` (`audio_dsp`) | `model_path`, `vad_threshold`, `normalize_output`, `normalization_multiplier` ([RNNoise](../providers/rnnoise.md#options)) |
  | `vasdk.providers.LocalVqeOptions` | `localvqe` (`echo_cancellation`) | `model_path`, `threads` ([LocalVQE](../providers/localvqe.md#options)) |
  | `vasdk.providers.PyannoteOptions` | `pyannote` (`speaker_embedding`) | `model_path` |
  | `vasdk.providers.LipSyncNetOptions` | `lipsync-net` (`lip_sync`) | `model_path`, `threads` |
  | `vasdk.providers.HeadAudioOptions` | `headaudio` (`lip_sync`) | `silence_sensitivity`, `gate_open_db`, `gate_close_db`, `minimum_hold_ms`, `ramp_ms`, `strength` ([HeadAudio](../providers/headaudio.md#options)) |
  | `vasdk.providers.LlamaCppOptions` | `llamacpp` (`llm`) | `model_path`, `chat_format`, `context_tokens`, `max_tokens`, sampling (`temperature`, `top_p`, `top_k`, `min_p`, `repetition_penalty`), `threads`, `gpu_layers`, `batch_tokens`, `chunker`, `chunker_min_bytes`, `native_library_dir` (Android), `answer_agent` ([llama.cpp](../providers/llamacpp.md#options)) |

  Each provider's page lists what every field does. The shared messages of configs written before each provider had its own, `CloudOptions` (cloud STT/TTS), `LocalSttOptions` (`whistle`, `moonshine`, `parakeet`, `cohere-transcribe`, `tinyasr`) and `LocalTtsOptions` (`supertonic`, `moss`, `phonon`, `pocket`, `neutts`), are still accepted. A config built in code (C++, [C](c-api.md), Python, Kotlin) packs the same messages.

  A recognizer's or voice's `language` is the provider's own setting: set it to match the agent's `locale` ([Languages](languages.md)), which the providers don't read.

- `webrtc` (a stage of its own): a browser brings the audio instead of the app. `providers { webrtc { id: "libdatachannel" } }` makes `VAEngine` (and the C API's and Python's sessions) talk over a [`WebRtcTransport`](transports.md#webrtctransport), serve the signaling and a demo page on its `port`, and send the agent's state to the page. The app's own transport, `vasdk_session_push_audio` and the audio callback then go unused. Needs `-DVASDK_BUILD_LIBDATACHANNEL_WEBRTC=ON`, and not SonioxPP beside it ([why](../providers/webrtc.md#options)).
- `audio_input` and `audio_output` (stages of their own, set together): the session opens the device's microphone and speaker itself, so an app (a C, Python or Kotlin one included) needs no audio code. `miniaudio` on macOS, Linux and Windows, [`aaudio`](../providers/aaudio.md) on Android. `providers { audio_input { id: "miniaudio" } audio_output { id: "miniaudio" } }`. The app's own transport, `vasdk_session_push_audio` and the audio callback then go unused; `webrtc`, when set, wins over them.
- `llm` (a stage of its own): the conversation's LLM from a provider instead of the [`llm`](#llm) endpoint: [`llamacpp`](../providers/llamacpp.md) on the device, or one an app wrote (the C API's `vasdk_providers_add_llm`, Python's `Providers.llm`, Kotlin's `Providers.llm`). Each session gets its own. When the provider also answers one-shot asks (llamacpp with `answer_agent`, every app-written one), it answers the agent's too. The `llm` block's other settings (`history`, `tool_filler_phrases`, `failure_replies`) still apply.
- `echo_cancellation` (a stage of its own): takes the assistant's own voice out of the microphone's audio, for open speakers ([Echo cancellation](#echo-cancellation)). It comes before `audio_dsp` and every other stage. [`localvqe`](../providers/localvqe.md) (built by default, except on Android), or one an app wrote (`vasdk_providers_add_echo_cancellation`, `Providers.echo_cancellation`, `Providers.echoCancellation`). Each session gets its own. Unset, or `none`: the microphone as it is. An engine that isn't built in, or doesn't start, stops the session from starting.
- `audio_dsp` (a stage of its own): processes the microphone's audio before anything hears it: noise suppression. Every stage after it (wake word, VAD, turn model, STT, speaker identification) and the `AfterInput` processors hear its output. [`rnnoise`](../providers/rnnoise.md) (not on Android), or one an app wrote (the C API's `vasdk_providers_add_audio_dsp`, Python's `Providers.audio_dsp`, Kotlin's `Providers.audioDsp`). Each session gets its own. Unset: the audio as it comes.
- `speaker_embedding` (a stage of its own): who is speaking. Each utterance's voice print is matched against the enrolled speakers, and the result is a `speaker_identified` event ([Speaker identification](#speaker-identification)). [`pyannote`](../providers/pyannote.md), or one an app wrote (`vasdk_providers_add_speaker_embedding`, `Providers.speaker_embedding`, `Providers.speakerEmbedding`). Unset: no speaker identification.
- `lip_sync` (a stage of its own): mouth movement for an avatar, as `lip_sync` events ([Lip sync](#lip-sync)). [`lipsync-net`](../providers/lipsync-net.md) or [`headaudio`](../providers/headaudio.md), or one an app wrote (`vasdk_providers_add_lip_sync`, `Providers.lip_sync`, `Providers.lipSync`). Unset: no lip sync.
- `fallback`: ids to try, in order, when `id` is not built into the binary or fails to start (a missing model file, or a cloud provider with no API key, for example), and to switch to when the network drops ([When the network drops](engine.md#when-the-network-drops)). `options` apply to `id`; a fallback gets its `fallback_options` entry (`fallback_options { key: "parakeet" value { [type.googleapis.com/vasdk.providers.ParakeetOptions] { model_dir: "models/parakeet" } } }`), or starts with its defaults. The log shows which provider was used and why the others were skipped.

## Activation

```textproto
activation { mode: WAKE_WORD follow_up { listen_ms: 8000 } }
providers { wake_word { id: "my-wake-word" } }
```

`mode` sets when the assistant listens:

| Mode | Before a conversation | After each reply, when the follow-up window closes |
| --- | --- | --- |
| `ALWAYS_ON` (default) | always listening | still listening |
| `WAKE_WORD` | asleep until the wake phrase; needs a `providers.wake_word` | asleep |
| `PUSH_TO_TALK` | listens while the app holds the button (`Session::pushToTalk`) | asleep |
| `HYBRID` | wake phrase or button | asleep |

`follow_up.listen_ms` keeps the mic open after **every** reply, so the user can answer without the wake phrase or button. The window starts once the reply has finished playing, or was interrupted. Speech that starts in it is a new turn. Unset: 8000 ms; `0` closes it at once; `-1` never closes it. `Session::setFollowUpListenMs()` changes it at run time, for example from a settings screen. An agent can set its own, per page or per reply ([Expected input](flows.md#expected-input)). Apps get `listening_window` events to drive a mic indicator.

No wake-word provider ships yet (milestone 28), so `WAKE_WORD` and `HYBRID` need one registered under `audio::WakeWordProvider`, as [`activation_test.cpp`](../../VASDK/tests/activation_test.cpp) does.

## Speaker identification

```textproto
providers { speaker_embedding { id: "pyannote" } }
speaker_identification { threshold: 0.3 min_speech_seconds: 1 }
```

With a `speaker_embedding`, the session embeds each utterance once its words are transcribed. It compares the voice print with the voice before (`new_speaker`, `tracked_similarity`) and with the enrolled speakers (`speaker_id`, `similarity`), and posts a `speaker_identified` event. Speakers are enrolled one at a time: the `enroll_speaker` command (`Session::enrollSpeaker`) makes the next utterance their voice print, and a `speaker_enrollment` event says `ENROLLED` or `FAILED`. Voice prints live as long as the session does. `Session::speakers()` gives them to keep (C: `vasdk_session_speakers_message`), and the `add_speaker` command restores them in the next one.

| `speaker_identification` field | Meaning | Default |
| --- | --- | --- |
| `threshold` | cosine similarity, 0 to 1, a voice print needs to match an enrolled speaker or the voice before | 0.3 (pyannote 3.1's clustering threshold) |
| `min_speech_seconds` | shorter utterances get no event | 1 |

## Echo cancellation

On open speakers the microphone hears the assistant too, so the assistant may interrupt itself, and the STT gets its words mixed with the user's. `echo_cancellation` takes the assistant's voice out of the audio before any other stage hears it:

```textproto
providers {
  audio_input { id: "miniaudio" }
  audio_output { id: "miniaudio" }
  echo_cancellation { id: "localvqe" }   # 16 kHz input, the default
}
```

```mermaid
flowchart LR
    Microphone["microphone"] --> Echo["echo_cancellation"]
    Speaker["speaker"] -->|"what it played"| Echo
    Echo --> DSP["audio_dsp (optional)"]
    DSP --> Stages["wake word, VAD, turn, STT, speaker identification"]
```

The engine has to know what the speaker played, and when:

| Who plays the speech | The reference |
| --- | --- |
| The session (`audio_input` and `audio_output`: `miniaudio`, `aaudio`) | Nothing to do: the device reports it. |
| The app (`vasdk_session_push_audio` and the audio callback) | The app calls `vasdk_session_push_reference` (Python `push_reference`, Kotlin `pushReference`) from its speaker's callback, with every block the speaker takes, silence included, at the output rate. Not when the speech arrives in the audio callback: that is before it plays. |
| A browser (`webrtc`) | None, and none needed: browsers cancel their own echo. |
| A C++ transport or sink that doesn't report it (SDL) | None: a warning in the log, and the microphone passes unchanged. |

An engine of the app's own, in Python; C and Kotlin have the same ([`vasdk_providers_add_echo_cancellation`](c-api.md#providers-written-in-the-app), `Providers.echoCancellation`), and C++ implements an [`EchoCancellationProvider`](providers.md#echocancellationprovider):

```python
@providers.echo_cancellation("mine")          # latency_samples=: how far its output is behind
class Mine:
    def __init__(self, sink, sample_rate):
        self.engine = SomeEchoCanceller(sample_rate)
    def cancel(self, microphone, played):     # 16-bit PCM, as many samples of each; in order
        return self.engine.process(microphone, played)
    def reset(self):                          # another session starts with this instance
        self.engine.reset()
```

The defaults suit most devices. To tune how the engine is driven and how what the speaker plays is [lined up](transports.md#the-playback-reference) with what the microphone hears:

```textproto
echo_cancellation { rest_after_ms: 1500 clock_report_seconds: 0 }   # beside providers, not in it
```

| `echo_cancellation` field | Meaning | Default |
| --- | --- | --- |
| `rest_after_ms` | the engine rests once the speaker has been silent this long; longer than the room's echo | 1000 |
| `warm_up_ms` | microphone audio from just before that the engine hears first when it is back from a rest | 100 |
| `mute_first_ms` | nothing is heard, the user included, while the speaker plays its first this much: an engine still learning the room lets echo through, and misheard echo passes for the user. 0: never | 0 |
| `longest_unread_ms` | played audio kept while the microphone doesn't read, at least 100 | 2000 |
| `clock_check_ms` | how often played audio that is always late is dropped, and the clocks compared | 2000 |
| `spare_ms` | played audio left waiting after that, for the threads' timing | 2 |
| `stall_ms` | a larger correction at once is a stalled device, not its clock | 20 |
| `clock_report_seconds` | how often the clocks' difference is logged; 0: never | 60 |

- The engine rests while nothing has played for `rest_after_ms`, so the user's voice is untouched then. If it fails, the microphone passes with its echo until the session ends, and the log says so.
- Leave [`reject_echo`](#turn-taking) on: it catches words an engine lets through, in the first seconds above all, while it learns the room. Words the STT misheard get past it: if the assistant answers its own greeting, set `mute_first_ms` (3500 for LocalVQE).
- To let a user with headphones turn it off, take the id from the environment: `echo_cancellation { id: "${ECHO_CANCELLATION:-localvqe}" }`, then `ECHO_CANCELLATION=none`.
- On Android, [`aaudio`](../providers/aaudio.md) opens the microphone in the voice-communication mode, where most devices cancel echo themselves: try without an engine first.

## Lip sync

```textproto
providers { lip_sync { id: "lipsync-net" } }
```

With a `lip_sync`, the session posts a `lip_sync` event for each piece of the assistant's speech, before that piece plays. It is made from the audio, so it works with every `tts`, local or cloud, and every language. The app draws the mouth:

- `shapes[i]` is due `delay_ms + i * step_ms` after the event. Its 15 `weights` are the mouth's shapes, 0 to 1, indexed by `LipSync.Viseme`: morph targets of the same names on most avatars.
- Blend from one shape to the next. Let `VISEME_PP` (lips closed) and `VISEME_FF` (lip on teeth) win over their neighbours: a mouth that doesn't close for "b" is what people notice.
- An event with no `shapes` means the reply ended or was cut off: close the mouth and drop every shape not yet shown.
- `provider` names the engine that made the shapes, for a session that runs several (VASDK_Pipeline does for its WebRTC page).

```python
def on_event(event):
    if event.WhichOneof("kind") == "lip_sync":
        mouth = event.lip_sync
        if not mouth.shapes:
            avatar.close_mouth()          # and forget what is scheduled
        for i, shape in enumerate(mouth.shapes):
            avatar.schedule(mouth.delay_ms + i * mouth.step_ms, shape.weights)
```

The WebRTC demo page's character view is an example of all three (`mouthShape` in [`index.html`](../../assets/webrtc/index.html)).

Limits: `delay_ms` assumes the audio plays as it comes. While speech over the agent is being judged with playback paused (`PendingPlaybackMode::Pause`), shapes already sent run ahead of the paused audio; the WebRTC page is told (`playback_paused`) and waits. Output at 8 kHz lacks the high frequencies that tell s, f and th apart.

## Understanding

`providers { sentence_encoder { id: "minilm" options { [type.googleapis.com/vasdk.providers.MiniLmOptions] { model_dir: "models/minilm" } } } }` lets agents understand paraphrases after their rules, and answer knowledge questions by meaning (see [Understanding](flows.md#understanding)). Without it, agents understand by their examples alone.

`understanding { min_confidence: 0.55 keyword_words: 6 chat_min_share: 0.25 }` (the defaults) sets how sure an agent's understanding must be. `llm_profile: "fast"` has a small model do the intent check ([Different LLMs for different tasks](#different-llms-for-different-tasks)). A stage's answer is taken from `min_confidence`. A matched word stands for a sentence of up to `keyword_words` words; in a longer one it counts for less, and the next stage (an LLM) is asked. Mid-chat with the LLM, a route takes the turn back only when it explains `chat_min_share` of the words. Measure them on what your users say with `vasdk_agentc eval --sweep` ([flows](flows.md)).

`providers { entity_model { id: "gliner" } }` finds where an agent's list entities are said: `gliner` (a zero-shot model on device, `GlinerOptions { model_dir threshold }`, built with `VASDK_BUILD_GLINER_NER`), `tagger` (trained from the agent's placeholder examples on the sentence encoder's word vectors; needs `sentence_encoder`) or `llm` (the agent's understanding LLM). With one, a value's misspellings count only inside the words it marks as that entity. Each, with what it costs, in [Entity models](flows.md#entity-models). With a `sentence_encoder`, an agent's rules match intents exactly; misspellings are the encoder's to understand.

`sentence_encoder_cache: "garage.embeddings"` (in `providers`, relative to `models_dir`) keeps the encoder's vectors of the agent's examples and knowledge questions in a file. A session reads it when it starts, encodes only what isn't in it, and writes the file again when it encoded anything. So only the first start encodes, and later starts (a phone app's) read the file; an app can also ship one made on a desktop. A file made by another encoder is ignored.

## Turn-taking

```textproto
turn_taking { preset: SNAPPY streaming_transcription: true }
```

`preset` sets how quickly the assistant decides the user has finished speaking:

| Preset | Speech to start / minimum speech / pause within speech / silence to end (ms) | For |
| --- | --- | --- |
| `BALANCED` (default) | 250 / 250 / 500 / 250 | a desktop assistant |
| `SNAPPY` | 150 / 150 / 200 / 150 | phone calls (VASDK_CallCenter) |
| `PATIENT` | 250 / 400 / 500 / 600 | people who stop to think |

In every preset, interrupting the assistant needs only 150 ms of speech: echo cancellation turns the user's voice down while the assistant talks.

`streaming_transcription` runs the STT while the user speaks, so partial results arrive before the turn ends. Speculative firing needs it.

Any timing can be set on its own; the others keep the preset's values:

```textproto
turn_taking {
  preset: BALANCED
  voice_activity { end_silence_ms: 800 pause_ms: 700 }    # let people pause longer
  backchannel { pending_playback: PAUSE commit_after_ms: 400 interrupt_words: ["stop", "wait", "cancel"] }
  interrupt_timeout_ms: 800
}
```

| `voice_activity` field | Meaning | `VADConfig` field |
| --- | --- | --- |
| `start_ms` | voice this long before speech may start | `vadThresholdMs` |
| `min_speech_ms` | speech this long before it counts; shorter blips are dropped | `minSpeechDurationMs` |
| `pause_ms` | silence this long inside speech is a pause | `maxSpeechPauseDurationMs` |
| `end_silence_ms` | after a pause, silence this long ends the speech | `maxSpeechEndDurationMs` |
| `resume_silent_frames` | silent frames while resuming before it's a pause again (default 3) | `resumingSilenceFramesToPause` |
| `barge_in_min_speech_ms` | `min_speech_ms` while the assistant speaks (default 150; 0: same as `min_speech_ms`) | `bargeInMinSpeechDurationMs` |
| `lookback_factor` | audio kept from before the detected start, as a multiple of the start window (default 3 for `BALANCED`, 5 otherwise) | `VADFrameProcessor` constructor |

`backchannel` decides whether speech over the assistant is a back-channel ("yeah", "mm-hmm") or an interruption. Each field replaces the same value in `Session::Options::backchannel` (`pipeline::BackchannelConfig`), so a value set in the file wins over the app's: `enabled`, `pending_playback` (`DUCK`, `PAUSE`, `CONTINUE`), `history` (`DROP`, `APPEND_TO_HISTORY`), `tail_overlap` (`TREAT_AS_TURN`, `CLASSIFY`), `duck_gain_db`, `duck_ms`, `commit_after_ms`, `final_transcription_wait_ms`, `tail_overlap_ms`, `max_backchannel_words`, `min_interrupt_confidence`, `low_confidence_max_words`, `phrases`, `interrupt_words`, `reject_echo`, `echo_min_share`, `echo_words_wait_ms`, `barge_in_decision`, `barge_in_llm_profile`, `barge_in_model_timeout_ms` and `barge_in_while_thinking`. The two lists replace the agent's languages' back-channels and interruptions when set ([Languages](languages.md)); without an agent, VASDK's built-in en-US ones. `min_interrupt_confidence` unset is the recognizer's own (`GenericTranscriptionProvider::minInterruptConfidence()`: 0.2 for tinyasr, 0.6 for the others), and follows a switch to a fallback.

**Who decides: the word rules, or a model.** `barge_in_decision` chooses: `WORD_RULES_ONLY` (the default: the lists, counts and durations above), `MODEL_WHEN_RULES_UNSURE` (an interrupt word or only back-channel phrases decide at once; a model judges the rest), or `MODEL_FOR_EVERY_OVERLAP` (a model judges all speech with words). The model is told what the assistant is saying, what the user said over it, and the user's last turn. `barge_in_llm_profile` names the `llm_profiles` entry it is (else `understanding.llm_profile`, else `llm`); `barge_in_model_timeout_ms` (default 800) is how long a decision waits for it, then the rules decide. `barge_in_while_thinking: true` judges speech while the assistant thinks too: an acknowledgement or a noise keeps the coming reply, words that add to the request cancel it (default: any speech then cancels it at once). An agent, its pages and their parts can choose their own mode ([Rich replies](flows.md#rich-replies)). How each mode works, with examples: [processors](processors.md#who-decides-the-word-rules-or-a-model-with-the-context).

```textproto
llm_profiles { name: "system1" endpoint: "http://127.0.0.1:8081/v1/chat/completions" model: "qwen3-0.6b" }   # small, local
turn_taking {
  backchannel {
    barge_in_decision: MODEL_WHEN_RULES_UNSURE
    barge_in_llm_profile: "system1"
    barge_in_model_timeout_ms: 800
    barge_in_while_thinking: true
  }
}
```

**Echo from speakers.** Without [echo cancellation](#echo-cancellation) (a laptop's own mic and speakers; browsers over WebRTC cancel it themselves), the mic hears the assistant, and that can pause or cut its reply. With `reject_echo` (the default), speech over the assistant that is mostly its own words (2 or more, `echo_min_share` of them, default 0.8, and no interrupt word) is treated as echo: the reply goes on, and the words aren't a user turn. It needs words: by default, speech longer than `commit_after_ms` still interrupts before any arrive. `echo_words_wait_ms: 600` waits that much longer for them, so echo is caught with an STT whose words come late, but every real interruption then waits as long too.

`interrupt_timeout_ms` is how long the assistant waits in `INTERRUPTED` for the TTS to confirm it stopped before listening anyway (default 500).

`min_pause_ms` is how long a pause must last before the turn model may end the turn in it, whichever model it is (`TurnDetectionProcessor::setMinPauseMs`, default 0: at once). A model that scores pauses (turn-1-mini, SmartTurn v3) can call the turn over a moment into a breath mid-sentence. With `min_pause_ms: 400`, that call is held until the pause has lasted 400 ms. If the user speaks again first, it's dropped and the VAD's end ends the turn. Every turn that ends in a pause then ends up to that much later.

```textproto
turn_taking { min_pause_ms: 400 }   # a breath isn't the end
```

## Audio

```textproto
audio {
  input  { sample_rate: 16000 encoding: PCM_16 channels: 1 }   # what the VAD, turn model, wake word and STT receive
  output { sample_rate: 24000 encoding: PCM_16 channels: 1 }   # what the TTS produces
  frame_ms: 100                                                 # the grid VAD and turn decisions run on
  tts_prebuffer_ms: 250                                         # TTS audio gathered before each text plays
}
```

`tts_prebuffer_ms` is how much audio a local voice (pocket, moss, phonon, supertonic, neutts) makes before each text starts playing, so a slow piece isn't heard as a gap: more is smoother on a slow CPU, less starts speaking sooner. Unset, each voice uses its own default of 250 ms; 0 plays at once. A voice's own `prebuffer_ms` (in its options message) overrides it. Cloud voices ignore it: they play audio as it arrives.

These replace `Runtime::Options` / `VAEngine::Options` `inputAudio`, `outputAudio` and `frameSize`, value by value. Encodings: `PCM_16` (default), `PCM_8`, `PCM_32`, `FLOAT_32`. Providers resample from their own model rates to these, and the transport is configured with them. Changing only the input rate keeps the frame's duration. Out-of-range values (a rate outside 8000–192000 Hz, 0 channels, `frame_ms` outside 10–1000, `tts_prebuffer_ms` outside 0–5000) fail `create()` with the field's name.

An app that opens its audio devices before creating the engine calls `va::engine::applyAudioConfig(config.audio(), ...)` first, so the devices use the same formats; VASDK_Pipeline does.

## LLM

```textproto
llm {
  endpoint: "${LLM_ENDPOINT}" model: "${LLM_MODEL}" api_key: "${LLM_API_KEY}"
  history: 12
  speculative_firing: true speculative_min_words: 3
  tool_filler_phrases: ["One moment.", "Let me check that."]
}
```

| Field | Meaning |
| --- | --- |
| `endpoint`, `model`, `api_key` | An OpenAI-compatible chat endpoint. Without an endpoint (and no LLM passed in code), there is no LLM. |
| `history` | Messages kept in the conversation; default 10. |
| `speculative_firing`, `speculative_min_words` | Start the request on the partial at a pause of at least `speculative_min_words` words (default 3); the reply is held until the final transcript matches. Needs `streaming_transcription`. |
| `tool_filler_phrases` | Said in turn while a tool runs, so the caller doesn't hear silence. |
| `max_tool_call_depth` | Rounds of tool calls the conversation's LLM may ask for in one turn, so it can't loop forever. Default 5. |
| `retry_after_ms` | With an agent: after a request that fails, the LLM isn't asked again for this long, so each turn doesn't wait out the timeout of an LLM that can't be reached. Default 30000; 0 asks every time. |
| `intent_timeout_ms` | With an agent: how long a turn waits for the LLM's intent check (asked only when the rules and the on-device model aren't sure). After that the rules' guess stands. A late answer doesn't rest the LLM. Default 1500; 0 or less waits up to the LLM's own 8 s. `vasdk_agentc` always waits. |
| `api` | `OPENAI_COMPATIBLE` (default): chat completions, as OpenAI, OpenRouter, LM Studio, vLLM, a llama.cpp server or Ollama speak it. `ANTHROPIC`: Claude through the Messages API (`anthropic-version: 2026-10-21`), for the conversation and the agent; `endpoint` defaults to `https://api.anthropic.com/v1/messages` and `model` to `claude-opus-5-5`. No sampling settings are sent on that API version. On models that have one, a request a safety classifier declines is retried on another model (`fallbacks: "default"`). |
| `effort` | Reasoning effort (`none`, `low`, `medium`, `high`) for the agent's requests, and for the conversation's on OpenAI-compatible endpoints (sent as `reasoning_effort`). `none` makes a thinking model (in LM Studio, say) answer at once, as a voice turn needs. Unset: `low` for the agent on current Claude models; the endpoint's own default otherwise. |
| `failure_replies` | Said in turn when a request for a user's turn fails or times out before anything was said, so the user doesn't wait in silence. Not when the user cut it off. Default: "Sorry, I couldn't get an answer just now. Could you ask me again?" |
| `offline_replies` | Said in turn for a turn that would go to the LLM while the network is down (`Session::setNetworkAvailable(false)`), so the user hears why there's no answer. Only for an endpoint elsewhere: one on this machine (`localhost`, `127.x`) or an app's own transport (llama.cpp) still answers. With an agent, it answers what it can first. Default: "I can't reach the internet right now, so I can't answer that. Please try again in a moment." |

Claude directly:

```textproto
llm { api: ANTHROPIC api_key: "${ANTHROPIC_API_KEY}" }
```

An agent can also ask a model run on the device: `VASDK_Pipeline --agent-llm-model-path qwen2.5-1.5b-instruct-q4_k_m.gguf` (or `va::thirdparty::llm::LlamaCppCompletion` in `Session::Options::llmCompletion`) answers its questions with llama.cpp in-process, with no network.

These apply also when the app passes its own LLM transport in code, as VASDK_CallCenter does with `--llm-endpoint`.

### Different LLMs for different tasks

A car command or a menu choice is a rule and asks no LLM. For the rest, `llm_profiles` names more LLMs, and each task can say which one answers it:

```textproto
llm { endpoint: "${LLM_ENDPOINT}" model: "${LLM_MODEL}" api_key: "${LLM_API_KEY}" }   # chat, tools: the default
llm_profiles { name: "fast"  model: "liquid/lfm2.5-1.2b" }                            # same endpoint, a small model
llm_profiles { name: "smart" api: ANTHROPIC api_key: "${ANTHROPIC_API_KEY}" }         # Claude
understanding { llm_profile: "fast" }
```

| Task | Answered by |
| --- | --- |
| The intent check (what the rules aren't sure of), form answers the slots can't read | `understanding.llm_profile`, else `llm` |
| An `llm` step, a generative page | its `profile`, else `understanding.llm_profile`, else `llm` |
| A turn a route hands to the LLM (`target: "LLM"`) | the route's `llm_profile`, and the turns after it that nothing understood (a quiz's answers), until a route answers one |
| Any other turn the agent doesn't understand, or with no agent | `llm` |
| Whether speech over the assistant, or while it thinks, is a back-channel or an interruption (`turn_taking.backchannel.barge_in_decision`) | `barge_in_llm_profile`, else `understanding.llm_profile`, else `llm` |

- **A profile only says what differs.** Each field left unset is `llm`'s, so `llm_profiles { name: "fast" model: "..." }` is another model on the same endpoint. A profile of another `api` starts from that API's defaults.
- **The conversation is one, whichever model answers.** It keeps a single history, and a tool round trip is answered by the turn's model. It can switch only between profiles of `llm`'s `api`; a profile of another API is the agent's only, as the session logs at start.
- **An unknown name** in an agent is answered by the default, with a warning.
- **They run at once.** Each profile is its own client: the barge-in question is asked on its own thread while the reply plays or is being written, so it never waits for the conversation's LLM. A cloud `llm` with a small local profile for the side tasks is the usual split. The in-process llama.cpp (`providers.llm`) is one model, the conversation's: a local side model is a second server (`llama-server` on another port, named by its `endpoint`). With no `barge_in_llm_profile` and an in-process `providers.llm`, the barge-in question shares that model with the reply, and waits for it.
- **On one machine,** each tier must stay loaded. LM Studio, for one, unloads a model to load another, and a request that arrives meanwhile fails (`failure_replies` is said).

`models_dir` sets the base directory for local model files. When it is unset, VASDK_Pipeline uses the `models/` folder it finds next to the executable. A relative path is resolved from the current directory.

## Security

What agents' tools may reach. Secrets live here, never in agent files, which fail to load with one.

```textproto
security {
  http_allow: ["https://api.acme.example/*"]
  max_response_kb: 256
  timeout_ms: 8000
  secrets { key: "acme_api" value: "${ACME_API_KEY}" }
}
```

| Field | Meaning |
| --- | --- |
| `http_allow` | URLs an agent's HTTP tools may call; `*` matches anything. End a host with `/*`: `https://api.acme.example*` would also match `https://api.acme.example.evil.example`. None listed: no HTTP tool works. |
| `max_response_kb` | A longer reply fails the call; default 256. |
| `timeout_ms` | A tool, C++ or HTTP, still running after this fails; default 8000. |
| `secrets` | Read by tool headers as `$secrets.<name>`. Use `${ENV}` here so the values stay out of the file too. |

See [Tools and security](flows.md#tools-and-security).

## Remote control

Watch a running session from a browser, and with `mode: CONTROL` drive it, over HTTP:

```textproto
remote_control { enabled: true token: "${VASDK_RC_TOKEN}" mode: CONTROL }   # bind: "127.0.0.1:8765" by default
```

| Request | What |
|---|---|
| `GET /` | A page with the live trace (what the user said, the replies, page changes, state changes) and a box to type as the user. Open `http://127.0.0.1:8765/?token=<token>`. |
| `GET /events` | Every [event](engine.md#events) as Server-Sent Events, one JSON object each (`{"pageChanged": {...}}`). The last `kept_events` (512 unless set) come first, then the live ones. |
| `POST /command` | A `vasdk.engine.Command` as JSON: `{"injectText": "book"}`, `{"selectChoice": 0}`, `{"say": "Hello"}`, `{"interrupt": true}`, `{"fireTrigger": {"name": "car-ready", "payload": {...}}}`, `{"setSessionParam": {"name": "tier", "value": "gold"}}`. |

- **Every request** (but the page) needs the token: `Authorization: Bearer <token>`, or `?token=<token>`, since a browser's `EventSource` can't send headers. A wrong token gets 401.
- **Without a token** the session doesn't start.
- **`OBSERVE` (the default)** streams events and refuses commands (403).
- **The bind** is this machine only unless you set another address; port 0 picks a free one.
- **Beyond this machine, use TLS:** `tls { cert_file: "rc.crt" key_file: "rc.key" }` (PEM) serves HTTPS instead, so the token and the conversation travel encrypted. Desktop builds have it (cpp-httplib with OpenSSL); the Android build doesn't. A bind beyond this machine over plain HTTP is logged as a warning.
- **Sensitive values** are masked in the events as everywhere else.
- **Example:**

  ```
  curl -N -H "Authorization: Bearer $VASDK_RC_TOKEN" http://127.0.0.1:8765/events
  curl -H "Authorization: Bearer $VASDK_RC_TOKEN" -d '{"injectText": "what are your hours"}' http://127.0.0.1:8765/command
  ```

  Over HTTPS, with a certificate made for the test (a real one needs no `--insecure`):

  ```
  openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj "/CN=assistant.local" -keyout rc.key -out rc.crt
  # remote_control { enabled: true bind: "0.0.0.0:8765" token: "${VASDK_RC_TOKEN}" tls { cert_file: "rc.crt" key_file: "rc.key" } }
  curl -N --insecure -H "Authorization: Bearer $VASDK_RC_TOKEN" https://assistant.local:8765/events
  ```

`engine::RemoteControl::start(session, config)` starts one from code. It needs the build's HTTP server (`VASDK_ENABLE_WEBSOCKET_SERVER`, on by default).

## Diagnostics

Debugging aids, all off by default. They write the user's voice to disk, so never turn them on in production.

```textproto
diagnostics { stt_audio_dir: "stt-audio" }   # created if missing
```

- **`stt_audio_dir`** saves each speech segment sent to STT as a WAV file: `stt-<session start>-<n>.wav`, for example `stt-20261119-191500-0001.wav`.
  - **What's in it:** exactly the audio the recognizer got, in its format (16-bit PCM, its sample rate and channels). With `streaming_transcription`, that's the voice detector's lookback and every frame fed while the user spoke. Without it, it's the one block sent when they stopped.
  - **What's skipped:** speech dropped as too short is never transcribed, so it isn't written. A private answer (a card number) is never written either.
  - **Matching a file to its words:** the log names each file (`Saved the STT's audio: …`) just before the transcription it produced.
  - **Uses:** play a file to hear what the recognizer heard: cut-off starts, noise, a low level. Or feed the files to another STT, or to an evaluation set ([Evaluation](../evaluation.md)).
- From code: `TranscriptionFrameProcessor::setAudioDumpDirectory(directory)`.

## Using it from C++

```cpp
#include <VASDK/engine/ProtoFileLoader.h>
#include <VASDK/engine/ProviderRegistry.h>
#include "ProviderCatalog/ProviderCatalog.h"   // link vasdk_provider_catalog

vasdk::engine::EngineConfig config;
std::string error;
if (!va::engine::loadEngineConfig("engine.txtpb", config, &error)) { spdlog::error(error); return 1; }

va::engine::ProviderRegistry registry;
va::thirdparty::registerAllProviders(registry);         // every provider built into this binary

va::engine::ProviderContext input{"models", inputAudioConfig, frameSize};
auto stt = registry.create<va::audio::GenericTranscriptionProvider>(config.providers().stt(), input, &error);
```

To make your own provider selectable by id, register a factory. Give it a typed options message if it has settings:

```cpp
registry.add<va::audio::GenericVoiceSynthesisProvider, acme::MyTtsOptions>("acme",
    [](const acme::MyTtsOptions& options, const va::engine::ProviderContext& context) {
        auto tts = std::make_shared<AcmeTts>(options.voice());
        tts->setAudioConfiguration(context.audio);
        return tts;
    });
```

The options message has to be compiled into the binary, so the loader can resolve its `[type.googleapis.com/acme.MyTtsOptions]` name.

A provider that moves to a message of its own can keep taking the older one: give `add` a third type and a converter, and a config with either works (the catalog does this for the shared `CloudOptions`, `LocalSttOptions` and `LocalTtsOptions`):

```cpp
registry.add<va::audio::GenericVoiceSynthesisProvider, acme::MyTtsOptions, acme::OldTtsOptions>("acme",
    [](const acme::MyTtsOptions& options, const va::engine::ProviderContext& context) { /* as above */ },
    [](const acme::OldTtsOptions& old) { acme::MyTtsOptions own; own.set_voice(old.voice()); return own; });
```

A config built in code instead of read from a file goes to `VAEngine::create` / `Runtime::create` as it is; a provider's options are its own message packed into the spec (`spec.mutable_options()->PackFrom(phonon)`). Use `loadProtoFile()` for other messages; it expands `${...}` only when asked.

## Build

Engine config files need protobuf. Configure uses an installed protobuf (Homebrew `protobuf`, or a system package with CMake config files) and otherwise builds v36.2 from source. The option `VASDK_ENABLE_ENGINE_CONFIG` defaults to ON on desktop and OFF on Android, where the size cost is still being evaluated. VASDK_Pipeline requires it.
