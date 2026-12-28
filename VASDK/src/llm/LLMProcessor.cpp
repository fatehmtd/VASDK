#include <VASDK/llm/LLMProcessor.h>
#include <VASDK/llm/ToolDispatchProcessor.h>
#include <VASDK/profiling/CTrack.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <chrono>
#include <regex>

namespace va {

namespace {
long long millisecondsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

// Lower case, one space for anything else: what two transcripts of the same words have in common.
std::string lettersAndDigits(const std::string& text) {
    std::string out;
    for (const unsigned char c : text) {
        if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
        else if (!out.empty() && out.back() != ' ') out += ' ';
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

int countWords(const std::string& text) {
    int words = 0;
    bool inWord = false;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '\n') inWord = false;
        else if (!inWord) {
            ++words;
            inWord = true;
        }
    }
    return words;
}

std::string withoutLeadingSpace(const std::string& text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : text.substr(first);
}

// What of `reply` the sentence frames haven't said yet (`spoken`).
std::string unspokenPart(const std::string& reply, const std::string& spoken) {
    if (reply.empty() || spoken.empty()) return reply;
    const std::string full = withoutLeadingSpace(reply), said = withoutLeadingSpace(spoken);
    if (full.compare(0, said.size(), said) == 0) return full.substr(said.size());
    // The parsed reply differs from what streamed (a repaired JSON body, say): repeating beats going silent.
    spdlog::warn("[LLMProcessor] Streamed speech differs from the parsed reply - speaking it in full");
    return reply;
}
} // namespace

namespace llm {

LLMProcessor::LLMProcessor(std::shared_ptr<LLMTransport> transport)
    : pipeline::FrameProcessor(), _transport(transport) {
}

LLMProcessor::~LLMProcessor() {
    stop();
    release();
}

std::string LLMProcessor::getProviderName() const {
    if (!_transport) return {};
    const auto& model = _transport->getConfig().model;
    return model.empty() ? _transport->getName() : _transport->getName() + " (" + model + ")";
}

bool LLMProcessor::initialize() {
    if (_initialized) {
        return true;
    }

    if (!_transport) {
        spdlog::error("LLMProcessor: No transport provided");
        return false;
    }

    if (!_transport->initialize()) {
        spdlog::error("LLMProcessor: Failed to initialize transport");
        return false;
    }
    else {
        spdlog::info("[LLMProcessor] Transport initialized successfully");
    }

    initializeMetrics();

    _transport->onFrameReceived = [this](std::shared_ptr<transport::Frame> frame) {
        onTransportFrameReceived(frame);
    };

    _initialized = true;
    return true;
}

void LLMProcessor::initializeMetrics() {
    if (!_metrics.config.enabled || !_collector) return;
    using namespace va::metrics;
    _metrics.ttft.initialize(_collector,
        MetricDescriptor{ "llm_ttft_ms", MetricType::Sampler,
                          "Time to first LLM token (ms)",
                          _metrics.config.ttftWindow });
    _metrics.tokens.initialize(_collector,
        MetricDescriptor{ "llm_tokens_total", MetricType::Counter,
                          "Total LLM response tokens/chunks received" });
    _metrics.requests.initialize(_collector,
        MetricDescriptor{ "llm_requests_total", MetricType::Counter,
                          "Total LLM requests sent" });
    if (_metrics.config.ttftAlertMs > 0.0) {
        _metrics.ttftAlert.initialize(_collector,
            MetricDescriptor{ "llm_ttft_alert_ms", MetricType::Gauge,
                              "TTFT alert threshold (ms)" });
        _metrics.ttftAlert.set(_metrics.config.ttftAlertMs);
    }
}

bool LLMProcessor::start() {
    spdlog::info("[LLMProcessor] Starting processor");
    if (!pipeline::FrameProcessor::start()) {
        spdlog::error("[LLMProcessor] Failed to start base FrameProcessor");
        return false;
    }
    if (!_initialized) {
        spdlog::info("[LLMProcessor] Processor not initialized, initializing now");
        if (!initialize()) {
            spdlog::error("[LLMProcessor] Failed to initialize processor");
            return false;
        }
    }

    if (!_transport->start()) {
        spdlog::error("[LLMProcessor] Failed to start transport");
        return false;
    }
    else {
        spdlog::info("[LLMProcessor] Transport started successfully");
    }

    {
        std::lock_guard<std::mutex> lock(_requestMutex);
        _requestStop = false;
        _requestQueue.clear();
    }
    _requestThread = std::thread(&LLMProcessor::requestWorkerLoop, this);

    spdlog::info("[LLMProcessor] Processor started");

    return true;
}

void LLMProcessor::stop() {
    if (!_running) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(_requestMutex);
        _requestStop = true;
        _requestQueue.clear();
    }
    _requestChanged.notify_all();
    if (_transport) _transport->cancel();  // unblock a request in flight
    if (_requestThread.joinable()) _requestThread.join();

    if (_transport) {
        _transport->stop();
    }

    pipeline::FrameProcessor::stop();
}

void LLMProcessor::release() {
    stop();

    if (_transport) {
        _transport->onFrameReceived = nullptr;
        _transport->release();
    }

    _initialized = false;
}

void LLMProcessor::setConfig(const LLMConfig& config) {
    if (_transport) {
        _transport->setConfig(config);
    }
}

const LLMConfig& LLMProcessor::getConfig() const {
    if (!_transport) {
        throw std::runtime_error("LLMProcessor::getConfig() called with no transport set");
    }
    return _transport->getConfig();
}

void LLMProcessor::setProfiles(std::map<std::string, LLMConfig> profiles) {
    _profiles = std::move(profiles);
    if (_transport && !_profiles.empty()) _defaultConfig = _transport->getConfig();
}

void LLMProcessor::setHistoryEnabled(bool enabled) {
    if (_transport) {
        _transport->setHistoryEnabled(enabled);
    }
}

void LLMProcessor::clearHistory() {
    if (_transport) {
        _transport->clearHistory();
    }
}

void LLMProcessor::setMaxHistoryLength(size_t maxMessages) {
    if (_transport) {
        _transport->setMaxHistoryLength(maxMessages);
    }
}

const std::vector<ConversationMessage>& LLMProcessor::getHistory() const {
    return _transport->getHistory();
}

bool LLMProcessor::shouldProcess(std::shared_ptr<transport::Frame> frame) const {
    if (!frame) {
        return false;
    }

    auto type = frame->getType();

    switch(type) {
        case transport::FrameType::AGENT_STATE:
        case transport::FrameType::TRANSCRIPTION:
        case transport::FrameType::USER_TURN:
        case transport::FrameType::TOOL_CALL:
        case transport::FrameType::TOOL_RESULT:
            return true;
        case transport::FrameType::TEXT:   // an agent's reply, for the history: never this processor's own
            return frame->sourceId != getName();
        case transport::FrameType::VAD_STATE:
            return _speculativeFiring;
        case transport::FrameType::CONTROL:
            return dynamic_cast<const transport::TurnReplacedFrame*>(frame.get()) != nullptr;
        default:
            break;
    }

    return false;
}

void LLMProcessor::processFrame(std::shared_ptr<transport::Frame> frame,
                                 pipeline::FlowDirection direction) {
    if (!frame) return;
    if (direction == pipeline::FlowDirection::DOWNSTREAM) {
        processDownstream(frame);
        return;
    }
    if (_toolDispatcher && frame->getType() == transport::FrameType::TOOL_RESULT) {
        if (auto result = std::dynamic_pointer_cast<transport::ToolResultFrame>(frame)) {
            takeToolResult(*result);
            return;
        }
    }
    pushUpstream(frame);
}

// Once every tool of the batch has answered, the results go back to the LLM for its reply.
void LLMProcessor::takeToolResult(const transport::ToolResultFrame& result) {
    std::vector<std::pair<std::string, std::string>> results;
    {
        std::lock_guard<std::mutex> lock(_toolResultsMutex);
        if (_toolBatchGeneration != _currentGeneration.load()) {
            spdlog::debug("[LLMProcessor] Dropping stale tool result for '{}' (barge-in occurred)", result.toolName);
            return;
        }
        _collectedToolResults.emplace_back(result.toolName, result.resultJson);
        if (static_cast<int>(_collectedToolResults.size()) < _pendingToolCount.load()) return;
        results = _collectedToolResults;
    }
    if (_toolCallDepth >= _maxToolCallDepth) {
        giveUpOnTools();
        return;
    }
    ++_toolCallDepth;
    // Reset before injecting so the next tool batch starts with a clean count.
    {
        std::lock_guard<std::mutex> lock(_toolResultsMutex);
        _pendingToolCount.store(0);
        _collectedToolResults.clear();
    }
    enqueueRequest([this, results] {
        _awaitingToolFollowUp = false;
        spdlog::info("[Timing] LLM round {}: tool results back {} ms after it was sent; asking again",
                     _round.load(), millisecondsSince(_roundStart));
        _roundStart = std::chrono::steady_clock::now();
        ++_round;
        _roundFirstToken = false;
        _transport->injectToolResults(results);
    });
}

// Too many rounds of tool calls in one turn: says the text that came with the last batch rather
// than ending the turn in silence (and closes a turn a filler phrase already opened).
void LLMProcessor::giveUpOnTools() {
    spdlog::warn("[LLMProcessor] Tool call depth limit ({}) reached - dropping batch", _maxToolCallDepth);
    std::string lastText;
    {
        std::lock_guard<std::mutex> lock(_toolResultsMutex);
        _pendingToolCount.store(0);
        _collectedToolResults.clear();
        lastText = _lastToolBatchText;
    }
    _toolCallDepth = 0;
    _awaitingToolFollowUp = false;
    if (!lastText.empty() || _speechOpen) pushSpeech(lastText, true);
}

void LLMProcessor::setToolDispatcher(std::shared_ptr<ToolDispatchProcessor> dispatcher) {
    _toolDispatcher = std::move(dispatcher);
}

std::pair<std::string, std::string> LLMProcessor::effectiveReasoningTags() const {
    if (_reasoningTagsOverridden) return { _reasoningTagOpen, _reasoningTagClose };
    if (_transport) {
        // Query the format's PromptTemplate subclass directly rather than a persistent
        // instance - the transport may not have one attached (e.g. LlamaCppTransport
        // bypasses PromptTemplate; "GGUF carries its own embedded template") even
        // though getPromptChatFormat() still reports which format it targets.
        if (auto tmpl = PromptTemplate::create(_transport->getPromptChatFormat())) {
            return tmpl->reasoningTags();
        }
    }
    return { "<think>", "</think>" }; // no transport/format (shouldn't happen) - historical default
}

namespace {

// The model is expected to emit a JSON object, but malformed output (truncated
// or mismatched brackets) is not uncommon with smaller/quantized local models.
// Rather than speaking the raw JSON blob to the user, try to salvage just the
// "text" field with a regex before giving up entirely.
std::string extractTextFallback(const std::string& src) {
    static const std::regex textFieldRe(R"re("text"\s*:\s*"((?:[^"\\]|\\.)*)")re");
    std::smatch m;
    if (std::regex_search(src, m, textFieldRe)) {
        try {
            return nlohmann::json::parse("\"" + m[1].str() + "\"").get<std::string>();
        } catch (...) {
            // fall through to raw text below
        }
    }
    return src;
}

std::string repairJsonBrackets(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    std::vector<char> stack; // expected closer for each currently-open bracket
    bool inString = false;
    bool escape = false;
    for (char c : s) {
        if (inString) {
            if (escape) { out += c; escape = false; continue; }
            if (c == '\\') { out += c; escape = true; continue; }
            if (c == '"') { inString = false; out += c; continue; }
            out += c;
            continue;
        }
        if (c == '"') { inString = true; out += c; continue; }
        if (c == '{') { stack.push_back('}'); out += c; continue; }
        if (c == '[') { stack.push_back(']'); out += c; continue; }
        if (c == '}' || c == ']') {
            if (!stack.empty() && stack.back() == c) {
                stack.pop_back();
                out += c;
            }
            // else: stray/mismatched closer - drop it rather than emit invalid JSON
            continue;
        }
        out += c;
    }
    if (inString) {
        // Truncated mid-string - drop a dangling trailing backslash (can't escape
        // nothing) then close the string so the value up to the cut is preserved.
        if (escape && !out.empty()) out.pop_back();
        out += '"';
    }
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) out += *it;
    return out;
}

// The model's answer without the reasoning "thinking" models put before it (<think>...</think> for
// Qwen3 and DeepSeek-R1; others have their own tags, or none).
std::string withoutReasoning(const std::string& raw, const std::string& openTag, const std::string& closeTag) {
    if (openTag.empty() || closeTag.empty()) return raw;
    std::string answer = raw;
    for (size_t open = answer.find(openTag); open != std::string::npos; open = answer.find(openTag)) {
        const size_t close = answer.find(closeTag, open);
        if (close == std::string::npos) break;
        answer.erase(open, close + closeTag.size() - open);
    }
    const size_t first = answer.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? answer : answer.substr(first);
}

// Where the braces opened at `start` are all closed again; npos when they never are. Braces in
// strings count too, so the text between may not be valid JSON.
size_t closingBrace(const std::string& text, size_t start) {
    size_t depth = 0;
    for (size_t i = start; i < text.size(); ++i) {
        if (text[i] == '{') ++depth;
        else if (text[i] == '}' && --depth == 0) return i;
    }
    return std::string::npos;
}

std::vector<transport::TextFrame::Choice> readChoices(const nlohmann::json& reply) {
    std::vector<transport::TextFrame::Choice> choices;
    if (!reply.contains("choices") || !reply["choices"].is_array()) return choices;
    for (const auto& entry : reply["choices"]) {
        if (!entry.contains("text") || !entry["text"].is_string()) continue;
        transport::TextFrame::Choice choice;
        choice.text = entry["text"].get<std::string>();
        choices.push_back(std::move(choice));
    }
    return choices;
}
} // namespace

// Fills `response` from the JSON object the model was asked for; false, and `response` as it was,
// when `text` isn't one.
bool LLMProcessor::readStructuredResponse(const std::string& text, StructuredResponse& response) {
    const auto reply = nlohmann::json::parse(text, nullptr, false);
    if (!reply.is_object()) return false;
    if (reply.contains("text") && reply["text"].is_string()) response.text = reply["text"].get<std::string>();
    if (reply.contains("isExpecting") && reply["isExpecting"].is_boolean()) response.isExpecting = reply["isExpecting"].get<bool>();
    response.choices = readChoices(reply);
    if (reply.contains("tools") && reply["tools"].is_array()) {
        for (const auto& call : reply["tools"])
            if (call.contains("tool") && call["tool"].is_string() && call.contains("args"))
                response.tools.push_back({call["tool"].get<std::string>(), call["args"].dump()});
    } else if (reply.contains("tool") && reply["tool"].is_string() && reply.contains("args") && reply["args"].is_object()) {
        // The older format: a single call
        response.tools.push_back({reply["tool"].get<std::string>(), reply["args"].dump()});
    }
    return true;
}

LLMProcessor::StructuredResponse LLMProcessor::parseStructuredResponse(
        const std::string& raw,
        const std::string& reasoningTagOpen,
        const std::string& reasoningTagClose) {
    StructuredResponse response;
    const std::string answer = withoutReasoning(raw, reasoningTagOpen, reasoningTagClose);
    const size_t start = answer.find('{');
    if (start == std::string::npos) {
        response.text = answer;
        return response;
    }
    const size_t end = closingBrace(answer, start);
    if (end != std::string::npos && readStructuredResponse(answer.substr(start, end - start + 1), response)) return response;

    // Not valid JSON (or a stray extra '}' misplaced the end): repair the brackets across the rest
    // of the string and try again before giving up on the tool calls.
    if (readStructuredResponse(repairJsonBrackets(answer.substr(start)), response)) {
        spdlog::warn("[LLMProcessor] Recovered malformed structured response via bracket repair: '{}'", answer);
        return response;
    }

    // Beyond repair: salvage the "text" field, so the raw JSON isn't spoken. Any tool calls are lost.
    spdlog::warn("[LLMProcessor] Failed to parse structured response, salvaging text only: '{}'", answer);
    response.text = extractTextFallback(answer);
    return response;
}

void LLMProcessor::processDownstream(std::shared_ptr<transport::Frame> frame) {
    if (frame->getType() == transport::FrameType::USER_TURN) {
        // Answered here, not passed on: the turn ends with this processor.
        takeUserTurn(static_cast<const transport::UserTurnFrame&>(*frame));
        return;
    }
    if (frame->getType() == transport::FrameType::VAD_STATE) {
        handleVadStateFrame(std::dynamic_pointer_cast<transport::VADStateFrame>(frame));
    } else if (auto agentFrame = std::dynamic_pointer_cast<transport::AgentStateFrame>(frame)) {
        _agentState = agentFrame->currentState;
        handleAgentStateTransition(agentFrame);
    } else if (auto replaced = std::dynamic_pointer_cast<transport::TurnReplacedFrame>(frame)) {
        handleTurnReplaced(replaced->turnId);   // passed on: TTS drops what of that reply it already has
    } else if (frame->getType() == transport::FrameType::TEXT) {
        recordAgentReply(*std::static_pointer_cast<transport::TextFrame>(frame));   // the agent's reply, on its way down
    } else if (auto transcription = std::dynamic_pointer_cast<transport::TranscriptionFrame>(frame)) {
        noteTranscription(*transcription);
    }
    pushDownstream(frame);
}

void LLMProcessor::takeUserTurn(const transport::UserTurnFrame& turn) {
    spdlog::info("[LLMProcessor] User turn {}: \"{}\" (conf={:.2f})", turn.turnId,
                 turn.text.substr(0, std::min<size_t>(60, turn.text.size())), turn.confidence);
    if (_offline && !_offlineReplies.empty() && _offline()) {
        const auto& reply = _offlineReplies[_nextOfflineReply++ % _offlineReplies.size()];
        spdlog::info("[LLMProcessor] Offline: not asked; \"{}\"", reply);
        _runningTurnId = turn.turnId;
        pushSpeech(reply, true);
        return;
    }
    if (_defaultConfig) chooseProfile(turn.llmProfile);
    dispatchLLMRequest(turn.text, turn.confidence, turn.turnId);
}

// The profile the turn names answers it, else the default.
void LLMProcessor::chooseProfile(const std::string& name) {
    const auto named = name.empty() ? _profiles.end() : _profiles.find(name);
    if (named == _profiles.end()) {
        if (!name.empty()) spdlog::warn("[LLMProcessor] no LLM profile \"{}\": the default answers", name);
        _turnConfig = *_defaultConfig;
        return;
    }
    _turnConfig = named->second;
    spdlog::info("[LLMProcessor] answered by profile \"{}\" ({})", named->first, named->second.model);
}

// Keeps a back-channel for the next message, and a partial for speculative firing at the next VAD pause.
void LLMProcessor::noteTranscription(const transport::TranscriptionFrame& transcription) {
    const auto& result = transcription.transcriptionResult;
    if (transcription.isBackchannel) {
        recordBackchannel(result.text);
    } else if (!transcription.isFinal && !result.text.empty()) {
        std::lock_guard<std::mutex> lock(_partialCacheMutex);
        _latestPartialText = result.text;
        _latestPartialConfidence = result.confidence;
    }
}

void LLMProcessor::onTransportFrameReceived(std::shared_ptr<transport::Frame> frame) {
    if (_runningGeneration.load() != _currentGeneration.load()) {   // the user cut this reply off
        std::lock_guard<std::mutex> lock(_streamingMutex);
        _streamingBuffer.clear();
        _extractor.reset();
        return;
    }
    noteToken();
    if (auto text = std::dynamic_pointer_cast<transport::TextFrame>(frame)) {
        if (text->isFinal) finishReply(*text);
        else streamReply(text);
        return;
    }
    if (_toolDispatcher && frame->getType() == transport::FrameType::TOOL_CALL) noteNativeToolCall();
    pushDownstream(frame);
}

void LLMProcessor::noteToken() {
    if (!_firstTokenReceived) {
        _firstTokenReceived = true;
        _metrics.ttft.observe(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - _requestStart).count());
    }
    if (!_roundFirstToken.exchange(true))
        spdlog::info("[Timing] LLM round {}: first token {} ms after it was sent ({} ms after the turn's request)",
                     _round.load(), millisecondsSince(_roundStart), millisecondsSince(_requestStart));
    _metrics.tokens.increment();
}

// A piece of the reply: kept for the end, and its complete sentences spoken now (setStreamSpeech).
void LLMProcessor::streamReply(const std::shared_ptr<transport::TextFrame>& piece) {
    std::lock_guard<std::mutex> lock(_streamingMutex);
    _streamingBuffer.push_back(piece);
    if (!_streamSpeech) return;
    if (!_extractor) {
        auto [open, close] = effectiveReasoningTags();
        _extractor = std::make_unique<StreamingReplyExtractor>(open, close);
    }
    auto sentences = _extractor->feed(piece->text);
    if (_extractor->toolsDetected() && !_fillerSent && !_toolFillerPhrases.empty()) {
        _fillerSent = true;
        sentences.push_back(_toolFillerPhrases[_nextFiller++ % _toolFillerPhrases.size()] + " ");
    }
    for (const auto& sentence : sentences) pushSpeech(sentence, false);
}

// The whole reply is here: says what hasn't been said yet, and runs the tools it asks for.
void LLMProcessor::finishReply(const transport::TextFrame& last) {
    std::string spoken;   // already pushed downstream as sentence frames
    const std::string fullText = takeStreamedReply(last, spoken);
    const auto [reasoningOpen, reasoningClose] = effectiveReasoningTags();
    auto response = parseStructuredResponse(fullText, reasoningOpen, reasoningClose);
    if (response.hasTool() && discardSpeculation()) return;

    auto batch = sortedBatch(response.tools);
    const bool repeated = response.hasTool() && isRepeatedBatch(batch);
    if (repeated) {
        spdlog::warn("[LLMProcessor] Model re-requested the identical tool batch "
            "after receiving its results - treating text as the final answer");
        _toolCallDepth = 0;
    }
    // With tools, the reply that follows their results is the one to say: this text would be said
    // twice. A repeated batch has no such follow-up, so its text is said now.
    const bool speakNow = !response.hasTool() || repeated;
    const std::string rest = speakNow ? unspokenPart(response.text, spoken) : std::string();
    // Spoken sentences must be closed by a final frame even when nothing is left to say.
    if (!rest.empty() || !spoken.empty()) pushSpeech(rest, true, response.isExpecting, response.choices);
    if (_toolDispatcher && !speakNow) dispatchTools(response, std::move(batch));
}

// The streamed pieces and the last one as one text; `spoken` gets what was said of it. The next
// reply starts from nothing.
std::string LLMProcessor::takeStreamedReply(const transport::TextFrame& last, std::string& spoken) {
    std::lock_guard<std::mutex> lock(_streamingMutex);
    _replyArrived = true;
    std::string fullText;
    for (const auto& piece : _streamingBuffer) fullText += piece->text;
    fullText += last.text;
    _streamingBuffer.clear();
    if (_extractor) spoken = _extractor->spokenText();
    _extractor.reset();
    _fillerSent = false;
    return fullText;
}

// Tools (slot updates, escalations) never run on a turn the user hasn't finished: a speculative
// reply that asks for them is dropped. False when the reply isn't speculative.
bool LLMProcessor::discardSpeculation() {
    std::lock_guard<std::mutex> lock(_speculationMutex);
    if (!_speculation.active || _speculation.confirmed) return false;
    spdlog::info("[LLMProcessor] Speculative reply calls tools - discarding it");
    _speculation.discarded = true;
    return true;
}

// In a fixed order, so the same calls compare equal.
LLMProcessor::ToolBatch LLMProcessor::sortedBatch(const std::vector<ToolCall>& tools) {
    ToolBatch batch;
    batch.reserve(tools.size());
    for (const auto& call : tools) batch.emplace_back(call.toolName, call.argsJson);
    std::sort(batch.begin(), batch.end());
    return batch;
}

// A follow-up that asks again for the exact batch whose results it just got is the model imitating
// itself: running it again would spin until the depth limit, with the answer never spoken.
bool LLMProcessor::isRepeatedBatch(const ToolBatch& batch) {
    std::lock_guard<std::mutex> lock(_toolResultsMutex);
    return _toolCallDepth > 0 && batch == _lastToolBatch;
}

void LLMProcessor::dispatchTools(const StructuredResponse& response, ToolBatch batch) {
    _awaitingToolFollowUp = true;
    {
        std::lock_guard<std::mutex> lock(_toolResultsMutex);
        _collectedToolResults.clear();
        _pendingToolCount.store(static_cast<int>(response.tools.size()));
        _toolBatchGeneration = _currentGeneration.load();
        _lastToolBatch = std::move(batch);
        _lastToolBatchText = response.text;
    }
    for (const auto& call : response.tools) {
        auto toolFrame = std::make_shared<transport::ToolCallFrame>();
        toolFrame->toolName = call.toolName;
        toolFrame->argsJson = call.argsJson;
        toolFrame->timestamp = transport::Frame::getCurrentTimestamp();
        toolFrame->sourceId = getName();
        _toolDispatcher->handleToolCall(toolFrame);
    }
}

// A tool call the transport delivers as a frame of its own (LlamaCppTransport, LFM2.5's
// <|tool_call_start|>), passed on to ToolDispatchProcessor. Counted here, so takeToolResult()
// knows when every tool has answered.
void LLMProcessor::noteNativeToolCall() {
    // As for a JSON tool call: the turn stays open for the follow-up reply, and isn't one
    // the LLM failed to answer (the transport returns "" from its request).
    _awaitingToolFollowUp = true;
    std::lock_guard<std::mutex> lock(_toolResultsMutex);
    if (_toolBatchGeneration != _currentGeneration.load()) {   // the first call of its batch
        _collectedToolResults.clear();
        _pendingToolCount.store(0);
        _toolBatchGeneration = _currentGeneration.load();
    }
    _pendingToolCount.fetch_add(1);
}

void LLMProcessor::handleAgentStateTransition(std::shared_ptr<transport::AgentStateFrame> agentFrame) {
    switch (agentFrame->transition) {
    case transport::AgentStateTransition::BARGE_IN_INTERRUPT:
    case transport::AgentStateTransition::USER_SPOKE_WHILE_THINKING:
        handleInterruptTransition(agentFrame->transition);
        break;
    case transport::AgentStateTransition::USER_STARTED_SPEAKING:
        handleUserStartedSpeakingTransition();
        break;
    case transport::AgentStateTransition::BACKCHANNEL:
        handleBackchannelTransition();
        break;
    default:
        break;
    }
}

void LLMProcessor::handleInterruptTransition(transport::AgentStateTransition transition) {
    spdlog::info("[LLMProcessor] Interrupt received ({}); cancelling LLM",
        transport::toString(transition));
    cancelReply();
}

void LLMProcessor::cancelReply() {
    cancelSpeculation("interrupt");
    // Bump the generation and drop queued requests before aborting the one in flight, so
    // nothing queued behind it starts after the cancel.
    ++_currentGeneration;
    {
        std::lock_guard<std::mutex> lock(_requestMutex);
        _requestQueue.clear();
    }
    if (_transport) _transport->cancel();
    {
        std::lock_guard<std::mutex> lock(_partialCacheMutex);
        _latestPartialText.clear();
        _latestPartialConfidence = 0.0f;
    }
    {
        std::lock_guard<std::mutex> lock(_streamingMutex);
        _streamingBuffer.clear();
        _extractor.reset();
        _fillerSent = false;
    }
    _awaitingToolFollowUp = false;
    {
        std::lock_guard<std::mutex> lock(_toolResultsMutex);
        _pendingToolCount.store(0);
        _collectedToolResults.clear();
        _lastToolBatch.clear();
        _lastToolBatchText.clear();
        // Deliberately leave _toolBatchGeneration at its old value so it now
        // mismatches the bumped _currentGeneration - this is what makes the
        // staleness check in takeToolResult() drop results
        // for the batch we just interrupted instead of treating each straggler
        // as its own complete (size==0) batch and firing a spurious LLM request.
    }
    _toolCallDepth = 0;
}

void LLMProcessor::handleUserStartedSpeakingTransition() {
    cancelSpeculation("user started a new utterance");
    {
        std::lock_guard<std::mutex> lock(_partialCacheMutex);
        _latestPartialText.clear();
        _latestPartialConfidence = 0.0f;
    }
}

void LLMProcessor::handleBackchannelTransition() {
    // The dismissed "mm-hmm" must not seed a speculative request.
    std::lock_guard<std::mutex> lock(_partialCacheMutex);
    _latestPartialText.clear();
    _latestPartialConfidence = 0.0f;
}

void LLMProcessor::recordAgentReply(const transport::TextFrame& said) {
    _agentReply += said.text;
    if (!said.isFinal) return;
    std::string reply = std::move(_agentReply);
    _agentReply.clear();
    for (const auto& value : said.sensitiveValues) {   // what the user keeps private stays out of the prompt
        if (value.empty()) continue;
        for (auto at = reply.find(value); at != std::string::npos; at = reply.find(value, at + 9)) reply.replace(at, value.size(), "[private]");
    }
    const auto first = reply.find_first_not_of(' ');
    if (first == std::string::npos) return;
    reply.erase(0, first);
    // In order with the requests: after an exchange still being written, before the next.
    enqueueRequest([this, heard = said.answers, reply] {
        if (!heard.empty()) _transport->addMessageToHistory(MessageRole::USER, heard);
        _transport->addMessageToHistory(MessageRole::ASSISTANT, reply);
    });
}

void LLMProcessor::noteSaid(const std::string& text) {
    if (text.empty()) return;
    enqueueRequest([this, text] { _transport->addMessageToHistory(MessageRole::ASSISTANT, text); });
}

void LLMProcessor::recordBackchannel(const std::string& text) {
    if (text.empty()) return;
    std::lock_guard<std::mutex> lock(_backchannelNoteMutex);
    if (!_backchannelNote.empty()) _backchannelNote += ", ";
    _backchannelNote += "\"" + text + "\"";
    spdlog::info("[LLMProcessor] Back-channel {} kept for the next user message", text);
}

void LLMProcessor::dispatchLLMRequest(const std::string& text, float confidence, uint64_t turnId) {
    if (settleSpeculation(text, turnId)) return;
    _lastTurnId = turnId;
    const std::string requestText = dispatchRequestNow(text, confidence, turnId);
    std::lock_guard<std::mutex> lock(_lastTurnMutex);
    _lastTurnRequestText = requestText;
}

// True when the pending speculation asked what the user went on to say: its reply is this turn's.
// Otherwise it's cancelled.
bool LLMProcessor::settleSpeculation(const std::string& text, uint64_t turnId) {
    bool discarded = false;
    {
        std::lock_guard<std::mutex> lock(_speculationMutex);
        if (!_speculation.active) return false;
        if (_speculation.confirmed) {   // the previous turn's
            _speculation = {};
            return false;
        }
        discarded = _speculation.discarded;
        if (!discarded && lettersAndDigits(text) == lettersAndDigits(_speculation.text)) {
            releaseSpeculation(turnId);
            return true;
        }
    }
    cancelSpeculation(discarded ? "speculative reply called tools"
                                : "final transcript differs from the partial");
    return false;
}

// Says what the speculative reply has so far. Call with _speculationMutex held, so frames the
// request thread pushes next can't overtake it.
void LLMProcessor::releaseSpeculation(uint64_t turnId) {
    spdlog::info("[LLMProcessor] Speculative reply confirmed by the final transcript - "
                 "releasing {} held frame(s)", _speculation.held.size());
    _speculation.confirmed = true;
    {
        std::lock_guard<std::mutex> lock(_lastTurnMutex);
        _lastTurnRequestText = _speculation.requestText;
    }
    _lastTurnId = turnId;
    if (turnId) _runningTurnId = turnId;   // what it streams from now on answers this turn
    for (const auto& held : _speculation.held) {
        if (turnId) held->turnId = turnId;
        pushDownstream(held);
    }
    _speculation.held.clear();
}

void LLMProcessor::handleTurnReplaced(uint64_t turnId) {
    // Not the last turn asked (the Dialog answered it, or dropped it): nothing of it is here.
    if (turnId == 0 || turnId != _lastTurnId) return;
    spdlog::info("[LLMProcessor] Turn {} was replaced; cancelling its reply", turnId);
    cancelReply();
    std::string previous;
    {
        std::lock_guard<std::mutex> lock(_lastTurnMutex);
        previous = std::move(_lastTurnRequestText);
        _lastTurnRequestText.clear();
    }
    _lastTurnId = 0;
    // On the request thread, after the cancelled request returned: the merged turn repeats its words.
    if (!previous.empty()) enqueueRequest([this, previous] { _transport->rollbackExchange(previous); });
}

void LLMProcessor::cancelSpeculation(const char* reason) {
    std::string text;
    {
        std::lock_guard<std::mutex> lock(_speculationMutex);
        if (!_speculation.active || _speculation.confirmed) return;
        text = _speculation.text;
        _speculation = {};
    }
    spdlog::info("[LLMProcessor] Cancelling speculative request ({})", reason);
    {
        std::lock_guard<std::mutex> lock(_backchannelNoteMutex);
        if (!_backchannelNoteInFlight.empty()) {
            _backchannelNote = _backchannelNote.empty() ? _backchannelNoteInFlight
                                                        : _backchannelNoteInFlight + ", " + _backchannelNote;
            _backchannelNoteInFlight.clear();
        }
    }
    ++_currentGeneration;
    {
        std::lock_guard<std::mutex> lock(_requestMutex);
        _requestQueue.clear();
    }
    if (_transport) _transport->cancel();
    _awaitingToolFollowUp = false;
    // On the request thread, after the cancelled request returned: a reply that completed just
    // before the cancel was already written to history and must go too.
    enqueueRequest([this, text] { _transport->rollbackExchange(text); });
}

void LLMProcessor::handleVadStateFrame(std::shared_ptr<transport::VADStateFrame> frame) {
    if (!frame || !_speculativeFiring) return;
    if (frame->state == transport::VADState::ENDING) speculate();
    else if (frame->state == transport::VADState::RESUMING) cancelSpeculation("user resumed speaking");
}

// The user pauses: asks the LLM on what was heard so far, in case that was the whole turn.
void LLMProcessor::speculate() {
    if (_agentState.load() != transport::AgentState::LISTENING) return;
    if (!_transport || !_transport->isConnected()) return;
    std::string partial;
    float confidence = 0.0f;
    {
        std::lock_guard<std::mutex> lock(_partialCacheMutex);
        partial = _latestPartialText;
        confidence = _latestPartialConfidence;
    }
    if (countWords(partial) < _speculativeMinWords) return;
    {
        std::lock_guard<std::mutex> lock(_speculationMutex);
        if (_speculation.active && !_speculation.confirmed) return;  // already speculating on this pause
        _speculation = {};                                           // a confirmed one belongs to an earlier turn
        _speculation.active = true;
        _speculation.text = partial;
    }
    spdlog::info("[LLMProcessor] User pausing - speculative request on partial: \"{}\"",
                 partial.substr(0, std::min<size_t>(60, partial.size())));
    const std::string requestText = dispatchRequestNow(partial, confidence);
    std::lock_guard<std::mutex> lock(_speculationMutex);
    if (_speculation.active && _speculation.text == partial) _speculation.requestText = requestText;
}

std::string LLMProcessor::dispatchRequestNow(const std::string& text, float confidence, uint64_t turnId) {
    VASDK_CTRACK_NAME("LLM::dispatchRequest");
    if (!_transport || !_transport->isConnected()) {
        spdlog::warn("[LLMProcessor] dispatchLLMRequest: transport not connected, skipping");
        return {};
    }
    startTurn();
    const std::string requestText = withBackchannelNote(text);
    auto frame = std::make_shared<transport::TranscriptionFrame>();
    frame->isFinal = true;
    frame->transcriptionResult.text = requestText;
    frame->transcriptionResult.confidence = confidence;
    frame->timestamp = transport::Frame::getCurrentTimestamp();
    frame->sourceId = getName();
    enqueueRequest([this, frame, config = _turnConfig, turnId] {
        if (turnId) _runningTurnId = turnId;
        if (config) useConfig(*config);
        const bool answered = _transport->sendFrame(frame) || _replyArrived;
        if (!answered) sayFailure();
    });
    return requestText;
}

// The clocks, counts and tool batches of a new request.
void LLMProcessor::startTurn() {
    _requestStart = std::chrono::steady_clock::now();
    _firstTokenReceived = false;
    _roundStart = _requestStart;
    _round = 1;
    _roundFirstToken = false;
    _firstSpeechSent = false;
    _toolCallDepth = 0;
    {
        std::lock_guard<std::mutex> lock(_toolResultsMutex);
        _lastToolBatch.clear();
        _lastToolBatchText.clear();
    }
    _metrics.requests.increment();
}

// The user's words, after a note of what they said over the assistant ("mm-hmm") since the last request.
std::string LLMProcessor::withBackchannelNote(const std::string& text) {
    std::lock_guard<std::mutex> lock(_backchannelNoteMutex);
    _backchannelNoteInFlight = std::move(_backchannelNote);
    _backchannelNote.clear();
    if (_backchannelNoteInFlight.empty()) return text;
    return "(While you were speaking I said " + _backchannelNoteInFlight + ".) " + text;
}

// A profile's turn, or back to the default: switched before its request, on the request thread.
void LLMProcessor::useConfig(const LLMConfig& config) {
    const auto& current = _transport->getConfig();
    if (current.endpoint != config.endpoint || current.model != config.model || current.apiKey != config.apiKey ||
        current.reasoningEffort != config.reasoningEffort)
        _transport->setConfig(config);
}

// The request failed or timed out: says so, unless something was said already or the user cut it off.
void LLMProcessor::sayFailure() {
    if (_speechOpen || _awaitingToolFollowUp || _failureReplies.empty() ||
        _runningGeneration.load() != _currentGeneration.load())
        return;
    const auto& reply = _failureReplies[_nextFailureReply++ % _failureReplies.size()];
    spdlog::warn("[LLMProcessor] no answer from the LLM: \"{}\"", reply);
    pushSpeech(reply, true);
}

void LLMProcessor::enqueueRequest(std::function<void()> job) {
    {
        std::lock_guard<std::mutex> lock(_requestMutex);
        _requestQueue.emplace_back(_currentGeneration.load(), std::move(job));
    }
    _requestChanged.notify_one();
}

void LLMProcessor::requestWorkerLoop() {
    while (true) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lock(_requestMutex);
            _requestChanged.wait(lock, [this] { return _requestStop || !_requestQueue.empty(); });
            if (_requestStop) return;
            auto [generation, queued] = std::move(_requestQueue.front());
            _requestQueue.pop_front();
            if (generation != _currentGeneration.load()) continue;  // superseded by a barge-in
            job = std::move(queued);
        }
        {
            // A previous stream that failed mid-way never sent its terminal frame.
            std::lock_guard<std::mutex> lock(_streamingMutex);
            _streamingBuffer.clear();
            _extractor.reset();
            _fillerSent = false;
        }
        const uint64_t generation = _currentGeneration.load();
        _runningGeneration.store(generation);
        _replyArrived = false;
        job();
        if (_speechOpen) {
            if (generation != _currentGeneration.load()) {
                _speechOpen = false;  // a barge-in dropped the reply
            } else if (!_awaitingToolFollowUp) {
                // The request ended (error, cancel) after speaking part of a reply: close it so
                // TTS can finish the turn. While a tool round trip runs, its follow-up closes it.
                pushSpeech("", true);
            }
        }
    }
}

void LLMProcessor::pushSpeech(const std::string& text, bool isFinal, bool isExpecting,
                              std::vector<transport::TextFrame::Choice> choices) {
    auto frame         = std::make_shared<transport::TextFrame>();
    frame->text        = text;
    frame->isFinal     = isFinal;
    frame->isExpecting = isExpecting;
    frame->choices     = std::move(choices);
    frame->timestamp   = transport::Frame::getCurrentTimestamp();
    frame->sourceId    = getName();
    frame->turnId      = _runningTurnId.load();
    _speechOpen        = !isFinal;
    if (!text.empty() && !_firstSpeechSent.exchange(true))
        spdlog::info("[Timing] LLM first words to TTS {} ms after the turn's request", millisecondsSince(_requestStart));
    {
        std::lock_guard<std::mutex> lock(_speculationMutex);
        if (_speculation.active && !_speculation.confirmed) {
            _speculation.held.push_back(std::move(frame));  // released when the turn is confirmed
            return;
        }
    }
    pushDownstream(frame);
}

void LLMProcessor::setMetricsConfig(const va::metrics::LLMMetricsConfig& config) {
    _metrics.config = config;
    pipeline::FrameProcessor::setMetricsConfig(
        static_cast<const va::metrics::ProcessorMetricsConfig&>(config));
}

} // namespace llm
} // namespace va
