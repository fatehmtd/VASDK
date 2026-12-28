#pragma once

#include "AgentStateProcessor.h"
#include "EchoCancellationProcessor.h"
#include "PlaybackReference.h"
#include "VADFrameProcessor.h"
#include "llm/LLMTypes.h"
#include "vasdk/engine/engine_config.pb.h"

#include <string>

// What a session reads from its engine config, as the settings its stages take. Fields the config
// leaves unset keep the stage's own default.
namespace va {
namespace engine {

/** Each turn_taking.backchannel value the config sets replaces the app's in `backchannel`. */
void applyBackchannel(const vasdk::engine::Backchannel& config, pipeline::BackchannelConfig& backchannel);

/** The preset's timings, then any turn_taking.voice_activity value set in the config. */
pipeline::VADConfig voiceActivityConfig(const vasdk::engine::TurnTaking& turnTaking);

/** How much audio from before the detected start of speech is kept, as a factor of the start time. */
float voiceActivityLookbackFactor(const vasdk::engine::TurnTaking& turnTaking);

/** How the echo cancellation engine is driven. */
pipeline::EchoCancellationOptions echoCancellationOptions(const vasdk::engine::EchoCancellation& config);

/** How what the speaker plays is lined up with what the microphone hears. */
audio::PlaybackReferenceOptions playbackReferenceOptions(const vasdk::engine::EchoCancellation& config);

/** Whether the config's `llm` is Anthropic's API, which needs no endpoint of its own. */
bool isAnthropic(const vasdk::engine::LlmConfig& config);
/** Whether an `llm_profiles` entry is: its own API, else that of `config`. */
bool isAnthropic(const vasdk::engine::LlmConfig& config, const vasdk::engine::LlmProfile& profile);

/** Whether the config's `llm` names a model that can be reached: an endpoint, or Anthropic's. */
bool namesLanguageModel(const vasdk::engine::EngineConfig& config);

/** The conversation's LLM, from the config's `llm`. */
llm::LLMConfig conversationConfig(const vasdk::engine::LlmConfig& config, const std::string& systemPrompt);

/** The LLM of the side tasks (understanding, barge-in decisions), from the config's `llm`: short, repeatable answers. */
llm::LLMConfig completionConfig(const vasdk::engine::LlmConfig& config);

/**
 * An `llm_profiles` entry: `base` (made from `config`) with what the profile sets. A profile of
 * another API starts from that API's defaults, not from the endpoint and model of `config`.
 */
llm::LLMConfig profileConfig(const vasdk::engine::LlmConfig& config, const vasdk::engine::LlmProfile& profile, llm::LLMConfig base);

/** How long an LLM rests after a request to it failed. */
long long retryAfterMilliseconds(const vasdk::engine::LlmConfig& config);

/** How long the agent waits for the LLM to say what the user means. */
int intentTimeoutMilliseconds(const vasdk::engine::LlmConfig& config);

/** Whether an endpoint is reached without the network: localhost, 127.x, ::1 (LM Studio, a llama.cpp server). */
bool isOnThisMachine(const std::string& endpoint);

} // namespace engine
} // namespace va
