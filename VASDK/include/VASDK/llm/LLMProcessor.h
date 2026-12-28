#pragma once

#include <VASDK/FrameProcessor.h>
#include <VASDK/llm/LLMTransport.h>
#include <VASDK/llm/LLMFirePolicy.h>
#include <VASDK/llm/StreamingReplyExtractor.h>
#include <VASDK/metrics/MetricsCollector.h>
#include <VASDK/metrics/MetricHandles.h>
#include <VASDK/metrics/MetricsConfig.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <utility>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <atomic>
#include <deque>
#include <functional>

namespace va {
namespace llm {

// Forward declaration - include ToolDispatchProcessor.h in .cpp only
class ToolDispatchProcessor;

/**
 * @brief Answers each user turn with the LLM.
 *
 * Responds to UserTurnFrames, so put a TurnAssemblerProcessor before it: that decides when a
 * turn is complete. Partial transcriptions and VAD pauses are still read here for speculative
 * firing, back-channel transcriptions for the note sent with the next turn.
 */
class VASDK_EXPORT LLMProcessor : public pipeline::FrameProcessor {
public:
    explicit LLMProcessor(std::shared_ptr<LLMTransport> transport);
    virtual ~LLMProcessor();

    std::string getName() const override { return "LLMProcessor"; }
    /// The LLM transport and its model, e.g. "OpenAITransport (gpt-4o-mini)"
    std::string getProviderName() const override;
    bool initialize() override;
    bool start() override;
    void stop() override;
    void release() override;
    void processFrame(std::shared_ptr<transport::Frame> frame,
                      pipeline::FlowDirection direction) override;

    void setConfig(const LLMConfig& config);
    const LLMConfig& getConfig() const;
    /**
     * The engine config's llm_profiles the conversation may switch to, by name: a turn that names
     * one (UserTurnFrame::llmProfile, a route's llm_profile) is answered by it, tool round trips
     * included, and the next turn that names none by the config this had when profiles were set.
     * The history is the same whichever answers. An unknown name: the default, logged.
     */
    void setProfiles(std::map<std::string, LLMConfig> profiles);
    /** Said, in turn, when a turn's request fails or times out before anything was said (not when
     *  the user cut it off). Empty: silence, as before. */
    void setFailureReplies(std::vector<std::string> replies) { _failureReplies = std::move(replies); }

    /** Words the assistant said that the LLM didn't write (the app's say()): in its history, as
     *  the agent's replies are. Thread-safe. */
    void noteSaid(const std::string& text);
    /** Rounds of tool calls the LLM may ask for in one turn, against endless loops; 5 by default.
     *  Set before the pipeline starts. */
    void setMaxToolCallDepth(int rounds) { _maxToolCallDepth = rounds; }
    void setHistoryEnabled(bool enabled);
    void clearHistory();
    void setMaxHistoryLength(size_t maxMessages);
    const std::vector<ConversationMessage>& getHistory() const;

    void setProcessPartialTranscriptions(bool process) {
        _processPartialTranscriptions = process;
    }

    void setConfidenceThreshold(float threshold) {
        _confidenceThreshold = threshold;
    }

    void setMetricsConfig(const va::metrics::LLMMetricsConfig& config);
    const va::metrics::LLMMetricsConfig& getLLMMetricsConfig() const { return _metrics.config; }

    void setToolDispatcher(std::shared_ptr<ToolDispatchProcessor> dispatcher);

    /**
     * Speak streamed replies sentence by sentence: while the transport streams deltas, each
     * complete sentence is pushed downstream as a TextFrame{isFinal=false}; the reply then ends
     * with one isFinal=true frame carrying only the not-yet-spoken text plus isExpecting/choices.
     * Works with any transport that streams (and is a no-op for non-streaming ones).
     */
    void setStreamSpeech(bool enabled) { _streamSpeech = enabled; }

    /**
     * Phrases spoken (in rotation) the moment a streamed reply turns out to be a tool call, so the
     * caller hears "One moment." instead of silence during the tool round trip. Needs
     * setStreamSpeech(true). Empty (the default) disables it.
     */
    void setToolFillerPhrases(std::vector<std::string> phrases) { _toolFillerPhrases = std::move(phrases); }
    /** While `offline()` holds (the network is down, the LLM is remote), a turn isn't sent: one
     *  of `replies` is said instead, in turn, so the user hears why there's no answer. */
    void setOfflineReplies(std::function<bool()> offline, std::vector<std::string> replies) {
        _offline = std::move(offline);
        _offlineReplies = std::move(replies);
    }

    /**
     * Start the LLM before the turn is confirmed: when the VAD reports a sustained pause (ENDING)
     * while the agent is listening, the request fires on the cached partial transcript (at least
     * minWords words). Its reply is held back - text frames are not pushed and tool calls are
     * never dispatched - until the turn ends with a final transcript matching that partial; then
     * the held sentences are released at once. If the user resumes, or the final transcript
     * differs, the request is cancelled and rolled back from history. Needs streaming STT partials.
     */
    void setSpeculativeFiring(bool enabled, int minWords = 3) {
        _speculativeFiring = enabled;
        _speculativeMinWords = minWords;
    }

    void setReasoningTags(std::string openTag, std::string closeTag) {
        _reasoningTagOpen = std::move(openTag);
        _reasoningTagClose = std::move(closeTag);
        _reasoningTagsOverridden = true;
    }

protected:
    bool shouldProcess(std::shared_ptr<transport::Frame> frame) const override;
    void processDownstream(std::shared_ptr<transport::Frame> frame);
    void onTransportFrameReceived(std::shared_ptr<transport::Frame> frame);

    void handleAgentStateTransition(std::shared_ptr<transport::AgentStateFrame> agentFrame);
    void handleInterruptTransition(transport::AgentStateTransition transition);
    // Drops the reply being made: the request in flight, queued ones, streamed text, tool calls.
    void cancelReply();
    void handleUserStartedSpeakingTransition();
    void handleBackchannelTransition();
    void recordBackchannel(const std::string& text);
    void initializeMetrics();
    void takeUserTurn(const transport::UserTurnFrame& turn);
    void chooseProfile(const std::string& name);
    void noteTranscription(const transport::TranscriptionFrame& transcription);
    void takeToolResult(const transport::ToolResultFrame& result);
    void giveUpOnTools();

private:
    std::shared_ptr<LLMTransport> _transport;
    bool _processPartialTranscriptions = false;
    float _confidenceThreshold = 0.5f;
    // Latest partial transcription: what a speculative request is sent on.
    mutable std::mutex _partialCacheMutex;
    std::string        _latestPartialText;
    float              _latestPartialConfidence{ 0.0f };

    // Back-channels heard over the agent (BackchannelHistoryMode::AppendToHistory). They go in front
    // of the user's next message instead of as their own USER entry, which would break the
    // user/assistant alternation some chat templates enforce.
    std::mutex  _backchannelNoteMutex;
    std::string _backchannelNote;          // not yet sent
    std::string _backchannelNoteInFlight;  // sent with the latest request; restored if that was a cancelled speculation

    // Fires a request for a confirmed user turn; confirms or replaces a pending speculation first.
    void dispatchLLMRequest(const std::string& text, float confidence, uint64_t turnId = 0);
    // Returns the user message as written to history (with any back-channel note). turnId tags
    // the reply's TextFrames; 0 (a speculation) keeps the running one's.
    std::string dispatchRequestNow(const std::string& text, float confidence, uint64_t turnId = 0);
    void startTurn();
    std::string withBackchannelNote(const std::string& text);
    void useConfig(const LLMConfig& config);
    void sayFailure();
    // The user turn the running request answers: its TextFrames carry it (TextFrame::turnId).
    std::atomic<uint64_t> _runningTurnId{0};
    // A TurnReplacedFrame for the last turn asked: its reply is cancelled and its exchange rolled back.
    void handleTurnReplaced(uint64_t turnId);
    std::map<std::string, LLMConfig> _profiles;   // setProfiles
    std::optional<LLMConfig> _defaultConfig;      // the config when they were set
    std::optional<LLMConfig> _turnConfig;         // what the current turn is answered with; unset: no profiles
    std::vector<std::string> _failureReplies;     // setFailureReplies
    size_t _nextFailureReply = 0;

    // The last confirmed turn as written to history: rolled back when the user resumes it.
    std::mutex  _lastTurnMutex;
    std::string _lastTurnRequestText;
    uint64_t    _lastTurnId = 0;   // its UserTurnFrame::turnId; on the frame thread

    // The agent's replies pass through on their way to TTS: each goes into the history with the
    // user's words it answers, so the LLM knows what the agent did ("you called John").
    void recordAgentReply(const transport::TextFrame& said);
    std::string _agentReply;   // the parts of the agent's reply so far; on the frame thread

    void handleVadStateFrame(std::shared_ptr<transport::VADStateFrame> frame);
    void cancelSpeculation(const char* reason);
    void speculate();
    bool settleSpeculation(const std::string& text, uint64_t turnId);
    void releaseSpeculation(uint64_t turnId);
    bool discardSpeculation();
    bool _speculativeFiring{false};
    int  _speculativeMinWords{3};
    std::atomic<transport::AgentState> _agentState{transport::AgentState::IDLE};
    struct Speculation {
        bool active = false, confirmed = false, discarded = false;
        std::string text;
        std::string requestText;  // as written to history
        std::vector<std::shared_ptr<transport::TextFrame>> held;  // speech waiting for confirmation
    };
    std::mutex  _speculationMutex;
    Speculation _speculation;

    // LLM requests run on their own thread, one at a time, so interrupts are handled while a
    // reply is still generating. A job queued in an older generation (barge-in happened) is
    // skipped without running.
    void enqueueRequest(std::function<void()> job);
    void requestWorkerLoop();
    std::thread             _requestThread;
    std::mutex              _requestMutex;
    std::condition_variable _requestChanged;
    std::deque<std::pair<uint64_t, std::function<void()>>> _requestQueue;
    bool                    _requestStop{false};

    struct ToolCall {
        std::string toolName;
        std::string argsJson;
    };

    struct StructuredResponse {
        std::string text;
        std::vector<ToolCall> tools;
        bool isExpecting = false;
        std::vector<transport::TextFrame::Choice> choices;
        bool hasTool() const { return !tools.empty(); }
    };
    static StructuredResponse parseStructuredResponse(const std::string& raw,
                                                       const std::string& reasoningTagOpen,
                                                       const std::string& reasoningTagClose);
    static bool readStructuredResponse(const std::string& text, StructuredResponse& response);

    // The reply as the transport delivers it, on the request thread.
    void noteToken();
    void streamReply(const std::shared_ptr<transport::TextFrame>& piece);
    void finishReply(const transport::TextFrame& last);
    std::string takeStreamedReply(const transport::TextFrame& last, std::string& spoken);
    using ToolBatch = std::vector<std::pair<std::string, std::string>>;   // tool name, its arguments as JSON
    static ToolBatch sortedBatch(const std::vector<ToolCall>& tools);
    bool isRepeatedBatch(const ToolBatch& batch);
    void dispatchTools(const StructuredResponse& response, ToolBatch batch);
    void noteNativeToolCall();

    // Resolves the (open, close) reasoning tags to use for the next parse: the explicit
    // override from setReasoningTags() if one was set, otherwise the active ChatFormat's
    // PromptTemplate::reasoningTags() (re-derived each call since the transport's
    // format/template can change mid-session, e.g. GoalManager intent switches).
    std::pair<std::string, std::string> effectiveReasoningTags() const;

    std::string _reasoningTagOpen;
    std::string _reasoningTagClose;
    bool _reasoningTagsOverridden{false};

    std::shared_ptr<ToolDispatchProcessor> _toolDispatcher;
    std::mutex _streamingMutex;  // guards _streamingBuffer and _extractor (request thread vs. interrupts)
    std::vector<std::shared_ptr<transport::TextFrame>> _streamingBuffer;
    bool _streamSpeech{false};
    std::unique_ptr<StreamingReplyExtractor> _extractor;  // current streamed reply
    std::atomic<bool> _speechOpen{false};  // sentence frames went out for a reply that has no final frame yet
    // The running request's reply reached its final frame. A transport that delivers its reply as
    // frames itself (llama.cpp) returns false from sendFrame(), so that alone doesn't mean "no answer".
    std::atomic<bool> _replyArrived{false};
    std::vector<std::string> _toolFillerPhrases;
    std::function<bool()> _offline;
    std::vector<std::string> _offlineReplies;
    size_t _nextOfflineReply = 0;
    size_t _nextFiller{0};
    bool _fillerSent{false};  // for the current streamed reply; guarded by _streamingMutex
    // A tool batch was dispatched and its follow-up reply hasn't started: keep the spoken turn open.
    std::atomic<bool> _awaitingToolFollowUp{false};
    void pushSpeech(const std::string& text, bool isFinal, bool isExpecting = false,
                    std::vector<transport::TextFrame::Choice> choices = {});
    std::atomic<int> _toolCallDepth{0};
    int _maxToolCallDepth = 5;

    std::atomic<int> _pendingToolCount{0};
    std::vector<std::pair<std::string, std::string>> _collectedToolResults;   // tool name, its result as JSON
    std::mutex _toolResultsMutex;

    // Last dispatched tool batch as sorted (name, argsJson) pairs, plus the
    // speech text of the response that requested it. Used to break
    // self-imitation loops (the model re-requesting the exact batch whose
    // results it just received) and to speak the last suppressed text instead
    // of going silent when the depth cap trips. Guarded by _toolResultsMutex.
    ToolBatch _lastToolBatch;
    std::string _lastToolBatchText;

    std::atomic<uint64_t> _currentGeneration{0};
    // Generation of the request job running on the worker; its streamed frames are stale once
    // _currentGeneration moves on (a later dispatch must not revive them).
    std::atomic<uint64_t> _runningGeneration{0};
    uint64_t _toolBatchGeneration{0};

    struct Metrics {
        va::metrics::LLMMetricsConfig config;
        va::metrics::SamplerHandle    ttft;
        va::metrics::CounterHandle    tokens;
        va::metrics::CounterHandle    requests;
        va::metrics::GaugeHandle      ttftAlert;
    } _metrics;
    std::chrono::steady_clock::time_point _requestStart;
    bool _firstTokenReceived{false};
    // The [Timing] log lines of a turn: each round (the request, then each tool follow-up) on its own clock.
    std::chrono::steady_clock::time_point _roundStart;
    std::atomic<int>  _round{0};
    std::atomic<bool> _roundFirstToken{false};
    std::atomic<bool> _firstSpeechSent{false};
};

} // namespace llm
} // namespace va
