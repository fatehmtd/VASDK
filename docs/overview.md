# VASDK in plain language

*This page is for people evaluating or planning around VASDK. No C++ knowledge needed. SWEs should start at the [documentation index](README.md) instead.*

## What it is

VASDK is a software toolkit for building **voice assistants that hold a spoken conversation**: a user talks, the system understands, decides what to do (including taking real actions like looking up an account or scheduling a callback), and talks back. It is written in C++ so it can run on hardware where Python-based frameworks don't fit - car head units, embedded devices, phones - and it can run **entirely offline**, with every component (speech recognition, language model, speech synthesis) executing on the device itself.

Think of it as the plumbing between a microphone and a speaker, with interchangeable "brain/ears/mouth/senses" in the middle.

## What you can build with it

- **In-vehicle voice assistants** - the original motivation. The [VASDK_Car app](apps/car.md) is a working one: climate, music, calls, texts, navigation and driver profiles answered instantly on the device, the car speaking first when a call comes in or fuel runs low, and a language model, when there is one, for questions, stories and requests nobody scripted.
- **Call center or goal-oriented agents** - an [agent file](reference/flows.md) turns the assistant from a chatbot into a task-completer: it finds out why someone is calling, collects the required information field by field (with validation), confirms before acting, and hands off to a person when stuck, with or without an LLM. The [VASDK_CallCenter app](apps/callcenter.md) is a working demonstration. The LLM-driven `goal/` layer is the other way to build one.
- **On-device mobile assistants** - the [Android app](apps/android.md) runs the full stack on a phone, including a local language model, and gives the assistant real device capabilities: placing calls, sending texts, reading the calendar, taking photos, with spoken confirmation before anything sensitive.
- **Assistants written in Python** - the [VASDK_PYTHON_APP](apps/python.md) is a kitchen assistant in Python: the same on-device speech, agents and language models, with its actions written in Python.
- **Desktop / kiosk assistants** - the [VASDK_Pipeline app](apps/pipeline.md) is the general-purpose reference: full voice loop with barge-in (you can talk over it), tool calling, and live metrics.

## Key concepts

**Everything is swappable.** Speech recognition, voice detection, turn-detection, the language model, speech synthesis - each is a "provider" behind a common interface. You can start with cloud services and later swap to on-device models (or mix: local speech recognition + cloud language model) without rewriting the application. This is the core hedge against a fast-moving AI vendor landscape.

**Offline is a first-class option, not a fallback.** Every stage has at least one implementation that runs locally on open models. That matters for privacy (audio never leaves the device), for connectivity (works in a tunnel), and for unit economics (no per-minute API fees).

**It's a pipeline.** Audio flows through a chain of stages - noise cleanup, "is someone speaking?", "what did they say?", "what should I answer?", "say it out loud" - each on its own thread, each replaceable. Urgent events (the user interrupting, an error) travel backwards through the same chain and take priority.

**Rules where they work, a language model where it helps.** The assistant's own commands ("I'm cold", "call Sam", "take me home") are written as rules in an agent file: instant, offline, predictable and testable. What the rules don't cover goes to a language model, which can use the same actions. The agent decides which words are the model's ("tell me a story"), so a command in the middle of a story still works, and a story never takes over the controls.

**The right model for each task.** Picking which command was meant needs a small, fast model; a story or a question about the world deserves a capable one; most turns need none. The engine config names several models, and each part of the assistant says which one it uses. Changing a model is a configuration change, not a code change.

**Any language, written by you.** The engine has no English built into its code. The words it understands (numbers, dates, "yes", "cancel") and the way it says things ("Tuesday, November 10th") come from a language file. English ships with it; another language, or a regional variant, is a file you write, with no change to the software. One assistant can understand several languages at once. See [Languages](reference/languages.md).

**Built from parts.** A large assistant is split into self-contained features, each with its own conversation, code and tests. Adding or removing a feature doesn't touch the others.

**Multiplatform from the get go.** You can build your pipeline and logic once and run it everywhere. Integration and End to End testing can be implemented without having to run on the target hardware.

```mermaid
flowchart LR
    Mic(["user speaks"]) --> Clean["clean up audio"] --> Detect["detect speech"] --> Understand["speech → text"] --> Think["LLM decides:<br/>answer or act"] --> Speak["text → speech"] --> Out(["assistant replies"])
    Think -.->|"calls tools:<br/>look up account, book callback, turn on the flash-light, send a web request, …"| Act[("your systems")]
```

## What's mature and what's moving

| Area | Status |
| --- | --- |
| Core pipeline (audio → VAD → STT → LLM → TTS) | Stable in daily use across five showcase apps |
| Python binding (agents, and spoken sessions) | Working; tested in `ctest`, no wheel published yet |
| Agents (rules, forms, triggers, handing turns to an LLM, a model per task) | Working and tested in every app; new features land often |
| Local/offline providers (Silero, Parakeet, llama.cpp, …) | Working; models and parameters still being tuned. Whisper.cpp is WIP |
| Cloud providers (Gladia, Soniox, Deepgram, Cartesia, Fish Audio, Gradium, OpenAI, Anthropic) | Working; APIs evolve, pin a commit. Gladia is WIP |
| Goal-oriented call center layer (`goal/`) | Newest, most ambitious, fastest-moving |
| Android app | Growing quickly from wrapper to full assistant |
| Metrics/observability | Solid base for basic visibility; not production-hardened |
| Tagged releases | The first is [0.1.0](https://github.com/fatehmtd/VASDK/releases/tag/v0.1.0). Until 1.0, a new minor version (0.2, 0.3) may change the C API and the bindings ([versions](integrating.md#versions-and-compatibility)) |

## Licensing in one paragraph

VASDK's own code is **Apache 2.0** - permissive, commercial-friendly. The AI models it downloads and runs each carry their **own** licenses, some of which need review before shipping a product (attribution requirements, responsible-AI clauses, custom commercial terms). [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) is the authoritative list of every model and dependency with its license.

## Where to go next

- **SWE starting point** → the [documentation index](README.md), then the root [README quick start](../README.md#quick-start).
- **Call center example: a call flow in agent files** → [VASDK_CallCenter guide](apps/callcenter.md).
- **All the example apps, and which to start from** → [Example apps](apps/README.md).
- **In-car example: features in parts, triggers from the car's sensors, rules and a language model together** → [VASDK_Car guide](apps/car.md).
- **Full Android Example** → [Android guide](apps/android.md).
- **Third party notices** → [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).
