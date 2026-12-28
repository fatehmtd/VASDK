#include "SessionSettings.h"

#include <algorithm>

namespace va {
namespace engine {

namespace {

constexpr const char* anthropicEndpoint = "https://api.anthropic.com/v1/messages";
constexpr const char* anthropicModel = "claude-opus-5-5";

uint32_t notNegative(int32_t value) { return static_cast<uint32_t>(std::max(0, value)); }

/** How the reply plays while it isn't known yet whether the user interrupts. */
void applyPendingPlayback(const vasdk::engine::Backchannel& config, pipeline::BackchannelConfig& backchannel) {
    using Config = vasdk::engine::Backchannel;
    if (config.has_pending_playback())
        backchannel.pendingPlaybackMode = config.pending_playback() == Config::PAUSE ? transport::PendingPlaybackMode::Pause
            : config.pending_playback() == Config::CONTINUE ? transport::PendingPlaybackMode::Continue
            : transport::PendingPlaybackMode::Duck;
    if (config.has_duck_gain_db()) backchannel.duckGainDecibels = config.duck_gain_db();
    if (config.has_duck_ms()) backchannel.duckDurationMs = notNegative(config.duck_ms());
}

/** When speech over the reply is decided on, and what becomes of it. */
void applyDecision(const vasdk::engine::Backchannel& config, pipeline::BackchannelConfig& backchannel) {
    using Config = vasdk::engine::Backchannel;
    if (config.has_history())
        backchannel.historyMode = config.history() == Config::APPEND_TO_HISTORY
            ? pipeline::BackchannelHistoryMode::AppendToHistory : pipeline::BackchannelHistoryMode::Drop;
    if (config.has_tail_overlap())
        backchannel.tailOverlapMode = config.tail_overlap() == Config::CLASSIFY
            ? pipeline::TailOverlapMode::Classify : pipeline::TailOverlapMode::TreatAsTurn;
    if (config.has_tail_overlap_ms()) backchannel.tailOverlapMs = notNegative(config.tail_overlap_ms());
    if (config.has_commit_after_ms()) backchannel.commitAfterPendingMs = notNegative(config.commit_after_ms());
    if (config.has_final_transcription_wait_ms())
        backchannel.finalTranscriptionWaitMs = notNegative(config.final_transcription_wait_ms());
    if (config.has_barge_in_decision())   // the same order: transport::BargeInDecisionMode
        backchannel.decisionMode = static_cast<transport::BargeInDecisionMode>(config.barge_in_decision());
    if (config.has_barge_in_model_timeout_ms()) backchannel.modelTimeoutMs = notNegative(config.barge_in_model_timeout_ms());
    if (config.has_barge_in_while_thinking()) backchannel.judgeWhileThinking = config.barge_in_while_thinking();
}

/** Which words are a back-channel, an interruption or the assistant's own echo. */
void applyWordRules(const vasdk::engine::Backchannel& config, pipeline::BackchannelConfig& backchannel) {
    if (config.has_max_backchannel_words()) backchannel.maxBackchannelWords = notNegative(config.max_backchannel_words());
    if (config.has_min_interrupt_confidence()) backchannel.minInterruptConfidence = config.min_interrupt_confidence();
    if (config.has_low_confidence_max_words()) backchannel.lowConfidenceMaxWords = notNegative(config.low_confidence_max_words());
    if (config.phrases_size() > 0) backchannel.backchannelPhrases.assign(config.phrases().begin(), config.phrases().end());
    if (config.interrupt_words_size() > 0)
        backchannel.interruptWords.assign(config.interrupt_words().begin(), config.interrupt_words().end());
    if (config.has_reject_echo()) backchannel.rejectEcho = config.reject_echo();
    if (config.has_echo_min_share()) backchannel.echoMinShare = config.echo_min_share();
    if (config.has_echo_words_wait_ms()) backchannel.echoWordsWaitMs = notNegative(config.echo_words_wait_ms());
}

pipeline::VADConfig presetVoiceActivityConfig(vasdk::engine::TurnTaking::Preset preset) {
    pipeline::VADConfig settings;
    switch (preset) {
    case vasdk::engine::TurnTaking::SNAPPY:
        settings.vadThresholdMs = 150, settings.minSpeechDurationMs = 150;
        settings.maxSpeechPauseDurationMs = 200, settings.maxSpeechEndDurationMs = 150;
        break;
    case vasdk::engine::TurnTaking::PATIENT:
        settings.vadThresholdMs = 250, settings.minSpeechDurationMs = 400;
        settings.maxSpeechPauseDurationMs = 500, settings.maxSpeechEndDurationMs = 600;
        break;
    default:
        settings.vadThresholdMs = 250, settings.minSpeechDurationMs = 250;
        settings.maxSpeechPauseDurationMs = 500, settings.maxSpeechEndDurationMs = 250;
        break;
    }
    // Echo cancellation turns the user's voice down while the assistant talks: confirm sooner then.
    settings.bargeInMinSpeechDurationMs = 150;
    return settings;
}

} // namespace

void applyBackchannel(const vasdk::engine::Backchannel& config, pipeline::BackchannelConfig& backchannel) {
    if (config.has_enabled()) backchannel.enabled = config.enabled();
    applyPendingPlayback(config, backchannel);
    applyDecision(config, backchannel);
    applyWordRules(config, backchannel);
}

pipeline::VADConfig voiceActivityConfig(const vasdk::engine::TurnTaking& turnTaking) {
    auto settings = presetVoiceActivityConfig(turnTaking.preset());
    const auto& voice = turnTaking.voice_activity();
    if (voice.has_start_ms()) settings.vadThresholdMs = notNegative(voice.start_ms());
    if (voice.has_min_speech_ms()) settings.minSpeechDurationMs = notNegative(voice.min_speech_ms());
    if (voice.has_pause_ms()) settings.maxSpeechPauseDurationMs = notNegative(voice.pause_ms());
    if (voice.has_end_silence_ms()) settings.maxSpeechEndDurationMs = notNegative(voice.end_silence_ms());
    if (voice.has_resume_silent_frames()) settings.resumingSilenceFramesToPause = std::max(1, voice.resume_silent_frames());
    if (voice.has_barge_in_min_speech_ms()) settings.bargeInMinSpeechDurationMs = notNegative(voice.barge_in_min_speech_ms());
    return settings;
}

float voiceActivityLookbackFactor(const vasdk::engine::TurnTaking& turnTaking) {
    if (turnTaking.voice_activity().has_lookback_factor()) return std::max(0.0f, turnTaking.voice_activity().lookback_factor());
    return turnTaking.preset() == vasdk::engine::TurnTaking::BALANCED ? 3.0f : 5.0f;
}

pipeline::EchoCancellationOptions echoCancellationOptions(const vasdk::engine::EchoCancellation& config) {
    pipeline::EchoCancellationOptions options;
    if (config.has_rest_after_ms()) options.restAfterMs = config.rest_after_ms();
    if (config.has_warm_up_ms()) options.warmUpMs = config.warm_up_ms();
    if (config.has_mute_first_ms()) options.muteFirstMs = config.mute_first_ms();
    return options;
}

audio::PlaybackReferenceOptions playbackReferenceOptions(const vasdk::engine::EchoCancellation& config) {
    audio::PlaybackReferenceOptions options;
    if (config.has_longest_unread_ms()) options.longestUnreadMs = config.longest_unread_ms();
    if (config.has_clock_check_ms()) options.clockCheckMs = config.clock_check_ms();
    if (config.has_spare_ms()) options.spareMs = config.spare_ms();
    if (config.has_stall_ms()) options.stallMs = config.stall_ms();
    if (config.has_clock_report_seconds()) options.clockReportSeconds = config.clock_report_seconds();
    return options;
}

bool isAnthropic(const vasdk::engine::LlmConfig& config) { return config.api() == vasdk::engine::LlmConfig::ANTHROPIC; }

bool isAnthropic(const vasdk::engine::LlmConfig& config, const vasdk::engine::LlmProfile& profile) {
    return (profile.has_api() ? profile.api() : config.api()) == vasdk::engine::LlmConfig::ANTHROPIC;
}

bool namesLanguageModel(const vasdk::engine::EngineConfig& config) {
    return config.has_llm() && (!config.llm().endpoint().empty() || isAnthropic(config.llm()));
}

llm::LLMConfig conversationConfig(const vasdk::engine::LlmConfig& config, const std::string& systemPrompt) {
    llm::LLMConfig settings;
    settings.endpoint = config.endpoint().empty() ? anthropicEndpoint : config.endpoint();
    settings.apiKey = config.api_key();
    settings.model = config.model().empty() && isAnthropic(config) ? anthropicModel : config.model();
    settings.systemPrompt = systemPrompt;
    settings.temperature = 0.1f;
    settings.maxTokens = 8000;
    settings.nCtx = 64000;
    settings.timeoutMs = 30000;
    settings.streaming = true;
    settings.reasoningEffort = config.effort();   // "none": a thinking model answers at once
    return settings;
}

llm::LLMConfig completionConfig(const vasdk::engine::LlmConfig& config) {
    llm::LLMConfig settings;
    settings.endpoint = config.endpoint();
    settings.apiKey = config.api_key();
    settings.model = config.model();
    settings.temperature = 0.0f;
    settings.maxTokens = 400;
    settings.timeoutMs = 8000;   // a voice turn can't wait longer
    settings.reasoningEffort = config.effort();
    return settings;
}

llm::LLMConfig profileConfig(const vasdk::engine::LlmConfig& config, const vasdk::engine::LlmProfile& profile, llm::LLMConfig base) {
    const auto api = profile.has_api() ? profile.api() : config.api();
    if (api != config.api()) {
        const bool anthropic = api == vasdk::engine::LlmConfig::ANTHROPIC;
        base.endpoint = anthropic ? anthropicEndpoint : "";
        base.model = anthropic ? anthropicModel : "";
        base.apiKey.clear();
        base.reasoningEffort.clear();
    }
    if (!profile.endpoint().empty()) base.endpoint = profile.endpoint();
    if (!profile.model().empty()) base.model = profile.model();
    if (!profile.api_key().empty()) base.apiKey = profile.api_key();
    if (!profile.effort().empty()) base.reasoningEffort = profile.effort();
    return base;
}

long long retryAfterMilliseconds(const vasdk::engine::LlmConfig& config) {
    return config.has_retry_after_ms() ? std::max(config.retry_after_ms(), 0) : 30000;
}

int intentTimeoutMilliseconds(const vasdk::engine::LlmConfig& config) {
    return config.has_intent_timeout_ms() ? config.intent_timeout_ms() : 1500;
}

bool isOnThisMachine(const std::string& endpoint) {
    const auto scheme = endpoint.find("://");
    const auto host = endpoint.substr(scheme == std::string::npos ? 0 : scheme + 3);
    for (const char* local : {"localhost", "127.", "[::1]"})
        if (host.rfind(local, 0) == 0) return true;
    return false;
}

} // namespace engine
} // namespace va
