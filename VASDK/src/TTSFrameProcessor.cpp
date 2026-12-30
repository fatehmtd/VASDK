#include "VASDK/TTSFrameProcessor.h"
#include "VASDK/Masking.h"
#include <VASDK/profiling/CTrack.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <memory>
#include <chrono>
#include <vector>

namespace va {
    namespace pipeline {

        namespace {
        // Another provider took over after an error: the cut-off reply is spoken again, on the
        // processor's own thread.
        class RespeakFrame : public transport::Frame {
        public:
            transport::FrameType getType() const override { return transport::FrameType::CONTROL; }
            std::shared_ptr<transport::Frame> clone() const override { return std::make_shared<RespeakFrame>(); }
        };
        } // namespace

        TTSFrameProcessor::TTSFrameProcessor(
            std::shared_ptr<audio::GenericVoiceSynthesisProvider> provider)
            : _synthesisProvider(provider) {
        }

        TTSFrameProcessor::~TTSFrameProcessor() {
            stop();
        }

        bool TTSFrameProcessor::initialize() {
            if (!FrameProcessor::initialize()) return false;
            if (!_synthesisProvider) {
                spdlog::error("[TTSFrameProcessor] No synthesis provider");
                return false;
            }
            _synthesisProvider->setVoiceSynthesisResultListener(this);

            // Pre-register metrics
            if (_metrics.config.enabled && _collector) {
                using namespace va::metrics;
                _metrics.ttfa.initialize(_collector,
                    MetricDescriptor{"tts_ttfa_ms", MetricType::Sampler,
                                     "TTS time-to-first-audio (ms)",
                                     _metrics.config.ttfaWindow});
                _metrics.chunk.initialize(_collector,
                    MetricDescriptor{"tts_chunk_ms", MetricType::Sampler,
                                     "TTS inter-chunk delivery interval (ms)",
                                     _metrics.config.chunkWindow});
                _metrics.requests.initialize(_collector,
                    MetricDescriptor{"tts_requests_total", MetricType::Counter,
                                     "Total TTS synthesis requests"});
                if (_metrics.config.ttfaAlertMs > 0.0) {
                    _metrics.ttfaAlert.initialize(_collector,
                        MetricDescriptor{"tts_ttfa_alert_ms", MetricType::Gauge,
                                         "TTFA alert threshold (ms)"});
                    _metrics.ttfaAlert.set(_metrics.config.ttfaAlertMs);
                }
            }

            return true;
        }

        bool TTSFrameProcessor::start() {
            if (!FrameProcessor::start()) return false;
            {
                std::lock_guard<std::mutex> lock(_holdReleaseMutex);
                _holdReleaseStop = false;
                _holdReleaseScheduled = false;
            }
            if (!_holdReleaseThread.joinable())
                _holdReleaseThread = std::thread(&TTSFrameProcessor::holdReleaseLoop, this);
            while (!_synthesisProvider->startVoiceSynthesisProvider()) {
                auto next = _nextProvider ? _nextProvider() : nullptr;
                if (!next) return false;
                spdlog::warn("[TTSFrameProcessor] {} failed to start; trying {}", getProviderName(), next->getName());
                next->setVoiceSynthesisResultListener(this);
                std::lock_guard<std::mutex> lock(_providerMutex);
                _synthesisProvider = std::move(next);
            }
            return true;
        }

        void TTSFrameProcessor::stop() {
            {
                std::lock_guard<std::mutex> lock(_holdReleaseMutex);
                _holdReleaseStop = true;
            }
            _holdReleaseCv.notify_all();
            if (_holdReleaseThread.joinable()) _holdReleaseThread.join();
            cancelDrainWait();
            if (_synthesisProvider) _synthesisProvider->stopVoiceSynthesisProvider();
            FrameProcessor::stop();
        }

        void TTSFrameProcessor::processFrame(std::shared_ptr<transport::Frame> frame, FlowDirection direction) {
            VASDK_CTRACK_NAME("TTS::processFrame");
            if (direction == FlowDirection::DOWNSTREAM) {
                if (dynamic_cast<const RespeakFrame*>(frame.get())) {
                    applyReplacement();
                    respeakCutOff();
                    return;
                }
                if (frame->getType() == transport::FrameType::AGENT_STATE) {
                    handleAgentStateFrame(std::dynamic_pointer_cast<transport::AgentStateFrame>(frame));
                    pushDownstream(frame);
                    return;
                }
                if (auto replaced = std::dynamic_pointer_cast<transport::TurnReplacedFrame>(frame)) {
                    dropReplacedTurn(replaced);
                    return;
                }
                if (frame->getType() == transport::FrameType::TEXT) {
                    const uint64_t turnId = static_cast<const transport::TextFrame&>(*frame).turnId;
                    if (turnId != 0 && std::find(_replacedTurns.begin(), _replacedTurns.end(), turnId) != _replacedTurns.end()) {
                        spdlog::info("[TTSFrameProcessor] Dropping text of replaced turn {}", turnId);
                        return;   // not said, nor shown downstream
                    }
                }

                if (_cancelPending) {
                    spdlog::debug("[TTSFrameProcessor] Dropping frame - cancel pending");
                }
                else if (frame->getType() == transport::FrameType::TEXT) {
                    // TranscriptionFrames are intentionally not synthesized - TTS speaks
                    // only LLM responses (TextFrames), not user transcriptions.
                    {   // a new reply: what the error cut off before it isn't said any more
                        std::lock_guard<std::mutex> lock(_turnMutex);
                        if (_cutOffClosed) _cutOff.clear();
                    }
                    applyReplacement();
                    respeakCutOff();   // the rest of a reply still coming: its cut-off parts first
                    synthesizeTextFrame(std::dynamic_pointer_cast<transport::TextFrame>(frame));
                }
            }
            pushDownstream(frame);
        }

        void TTSFrameProcessor::handleAgentStateFrame(std::shared_ptr<transport::AgentStateFrame> frame) {
            if (!frame) return;

            switch (frame->transition) {
            case transport::AgentStateTransition::BARGE_IN_INTERRUPT:
            case transport::AgentStateTransition::USER_SPOKE_WHILE_THINKING:
                spdlog::info("[TTSFrameProcessor] Cancelling synthesis due to interrupt");
                _cancelPending = true;
                cancelDrainWait();              // stop drain wait if already running
                {
                    std::lock_guard<std::mutex> lock(_turnMutex);
                    _pendingSentences.clear();
                    _sentParts.clear();
                    _cutOff.clear();
                    _providerBusy = _textClosed = _turnActive = _sentInTurn = _protectedSending = false;
                    _protectedStart = _protectedEnd = {};
                    _playbackPaused = false;  // the queued audio is gone
                }
                if (_playbackFlush) _playbackFlush(); // flush SDL buffer immediately
                if (_synthesisProvider) _synthesisProvider->cancelSynthesis();
                emitSynthesisState(transport::SynthesisState::INTERRUPTED);
                break;
            case transport::AgentStateTransition::INTERRUPT_RESOLVED:
                spdlog::debug("[TTSFrameProcessor] Interrupt resolved - clearing cancelPending");
                _cancelPending = false;
                holdPlayback(false);
                break;
            case transport::AgentStateTransition::BARGE_IN_PENDING:
                // Speech while thinking: the reply's first audio waits for the decision; nothing to duck yet.
                _heldPlaybackMode = frame->currentState == transport::AgentState::THINKING
                    ? transport::PendingPlaybackMode::Pause : _pendingPlaybackMode;
                holdPlayback(true);
                break;
            case transport::AgentStateTransition::BACKCHANNEL:
                releaseDuckAfterMinimumDuration();
                break;
            case transport::AgentStateTransition::SYNTHESIS_COMPLETED:
                holdPlayback(false);
                break;
            case transport::AgentStateTransition::USER_STARTED_SPEAKING: {
                std::lock_guard<std::mutex> lock(_turnMutex);   // the user went on: a cut-off reply isn't said again
                _cutOff.clear();
                break;
            }
            default:
                break;
            }
        }

        void TTSFrameProcessor::holdPlayback(bool held) {
            const transport::PendingPlaybackMode heldPlaybackMode = _heldPlaybackMode;
            if (heldPlaybackMode == transport::PendingPlaybackMode::Continue) return;
            if (heldPlaybackMode == transport::PendingPlaybackMode::Pause) {
                std::lock_guard<std::mutex> lock(_turnMutex);
                const auto now = std::chrono::steady_clock::now();
                if (held && !_playbackPaused) {
                    _playbackPaused = true;
                    _playbackRemainingWhilePaused = std::max(std::chrono::microseconds(0),
                        std::chrono::duration_cast<std::chrono::microseconds>(_playbackEndTime - now));
                } else if (!held && _playbackPaused) {
                    _playbackPaused = false;
                    _playbackEndTime = now + _playbackRemainingWhilePaused;
                }
            }
            std::lock_guard<std::mutex> lock(_holdReleaseMutex);
            _holdReleaseScheduled = false;  // a new hold, or an immediate release, supersedes a pending one
            if (held) _holdStartTime = std::chrono::steady_clock::now();
            if (_playbackHold) _playbackHold(heldPlaybackMode, held, _duckGainDecibels);
        }

        void TTSFrameProcessor::releaseDuckAfterMinimumDuration() {
            if (_heldPlaybackMode != transport::PendingPlaybackMode::Duck) {
                holdPlayback(false);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(_holdReleaseMutex);
                const auto releaseTime = _holdStartTime + std::chrono::milliseconds(_duckDurationMs);
                if (releaseTime > std::chrono::steady_clock::now()) {
                    _holdReleaseTime = releaseTime;
                    _holdReleaseScheduled = true;
                    _holdReleaseCv.notify_all();
                    return;
                }
            }
            holdPlayback(false);
        }

        void TTSFrameProcessor::holdReleaseLoop() {
            std::unique_lock<std::mutex> lock(_holdReleaseMutex);
            while (!_holdReleaseStop) {
                if (!_holdReleaseScheduled) {
                    _holdReleaseCv.wait(lock, [this] { return _holdReleaseStop || _holdReleaseScheduled; });
                    continue;
                }
                const auto releaseTime = _holdReleaseTime;
                if (_holdReleaseCv.wait_until(lock, releaseTime, [this, releaseTime] {
                        return _holdReleaseStop || !_holdReleaseScheduled || _holdReleaseTime != releaseTime;
                    }))
                    continue;  // stopped, superseded or rescheduled
                _holdReleaseScheduled = false;
                if (_playbackHold) _playbackHold(_heldPlaybackMode, false, _duckGainDecibels);
            }
        }

        int TTSFrameProcessor::getRemainingReplyPlaybackMs() {
            std::lock_guard<std::mutex> lock(_turnMutex);
            // Until every sentence is synthesized the reply's length isn't known; 0 would read as "almost done".
            if (!_turnActive || !_textClosed || !_draining) return -1;
            const auto remaining = _playbackPaused
                ? _playbackRemainingWhilePaused
                : std::chrono::duration_cast<std::chrono::microseconds>(_playbackEndTime - std::chrono::steady_clock::now());
            return static_cast<int>(std::max<int64_t>(0, remaining.count() / 1000));
        }

        int TTSFrameProcessor::getProtectedPlaybackMs() {
            std::lock_guard<std::mutex> lock(_turnMutex);
            const auto now = std::chrono::steady_clock::now();
            // The sink plays a little behind the model: the hardware buffer.
            const auto margin = std::chrono::milliseconds(_hardwareBufferMarginMs);
            if (_protectedStart == std::chrono::steady_clock::time_point{} || now < _protectedStart + margin) return 0;
            const auto end = _protectedEnd + margin;
            if (now >= end) return _protectedSending ? 1 : 0;   // still synthesizing: more is coming
            return std::max(1, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(end - now).count()));
        }

        void TTSFrameProcessor::synthesizeTextFrame(std::shared_ptr<transport::TextFrame> frame) {
            if (!frame || !_synthesisProvider) return;

            std::string choicesStr;
            for (const auto& choice : frame->choices) {
                choicesStr += choice.text + "; ";
            }
            const std::string logged = redact(frame->text, frame->sensitiveValues);
            spdlog::info("[TTSFrameProcessor] Received Structured Text frame: '{}', isFinal={}, isExpecting={}, choices={}",
                logged, frame->isFinal, frame->isExpecting, redact(choicesStr, frame->sensitiveValues));

            bool mergeIntoDrainingTurn = false;
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                if (_textClosed) {
                    // A new reply while the previous one is still playing out: one continuous turn.
                    _textClosed = false;
                    mergeIntoDrainingTurn = _draining;
                }
                const bool ssml = !frame->ssml.empty() && _synthesisProvider->supportsSsml();
                if (ssml || !frame->text.empty())
                    _pendingSentences.push_back({ssml                                   ? frame->ssml
                                                 : _synthesisProvider->normalizesText() ? frame->text
                                                                                        : speakable(frame->text),
                                                 frame->interruptible,
                                                 frame->bargeInDecision,
                                                 {frame->voice, frame->speed},
                                                 logged,
                                                 frame->turnId});
                if (frame->isFinal) _textClosed = true;
                _openTurnId = frame->isFinal ? 0 : frame->turnId;
            }
            if (mergeIntoDrainingTurn) cancelDrainWait();
            pumpSentences();
            maybeStartDrain();
        }

        void TTSFrameProcessor::pumpSentences() {
            struct ToSend {
                std::string text;
                va::audio::SpeechStyle style;
                std::string logged;
            };
            std::vector<ToSend> toSend;
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                const bool queued = _synthesisProvider->acceptsQueuedSynthesis();
                while (!_pendingSentences.empty() && (queued || !_providerBusy)) {
                    const bool isProtected = !_pendingSentences.front().interruptible;
                    // A part that can't be interrupted is synthesized alone, so its audio is all its own.
                    if ((isProtected || _protectedSending) && _providerBusy) break;
                    const auto now = std::chrono::steady_clock::now();
                    if (!_sentInTurn) {
                        _sentInTurn = true;
                        _synthesisStartTime = now;
                        _lastReplyText.clear();
                        _lastReplyLogged.clear();
                    }
                    if (isProtected) {
                        _protectedSending = true;
                        _protectedStart = _protectedEnd = _turnActive ? std::max(now, _playbackEndTime) : now;
                    }
                    _sentParts.push_back({_pendingSentences.front(), false, {}});
                    toSend.push_back({std::move(_pendingSentences.front().text), _pendingSentences.front().style,
                                      _pendingSentences.front().logged});
                    _pendingSentences.pop_front();
                    _providerBusy = true;
                }
            }
            // Outside the lock: cloud providers fire onSynthesisStarted() from inside this call.
            for (const auto& [text, style, logged] : toSend) {
                spdlog::info("[TTSFrameProcessor] Synthesizing: {}", logged);
                _metrics.requests.increment();
                if (style.isDefault()) _synthesisProvider->synthesizeSpeech(text);
                else _synthesisProvider->synthesizeStyledSpeech(text, style);
            }
        }

        void TTSFrameProcessor::maybeStartDrain() {
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                if (!_textClosed || !_pendingSentences.empty() || _providerBusy || _draining) return;
                if (!_turnActive) {
                    // The reply closed without any audio (empty text): nothing to complete.
                    _textClosed = _sentInTurn = false;
                    return;
                }
                _draining = true;
            }
            spdlog::info("[TTSFrameProcessor] Synthesis completed - waiting for audio drain");
            startDrainWait();
        }

        void TTSFrameProcessor::emitSynthesisState(transport::SynthesisState state, const std::string& errorMessage) {
            auto f = std::make_shared<transport::SynthesisStateFrame>();
            f->state = state;
            f->errorMessage = errorMessage;
            f->timestamp = transport::Frame::getCurrentTimestamp();
            f->sourceId = getName();
            pushUpstream(f);    // AgentStateProcessor, TurnDetectionProcessor react upstream
            pushDownstream(f);  // downstream observers (TUI, SynthesisObserver, etc.)
        }

        // VoiceSynthesisResultListener implementation. Provider started/completed only say
        // whether the provider is busy; the turn's STARTED/COMPLETED are decided here.
        void TTSFrameProcessor::onSynthesisStarted() {
            bool emitStarted = false, resumeFromDrain = false;
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                if (_cancelPending) return;
                _providerBusy = true;
                resumeFromDrain = _draining;  // a queued sentence started after the provider idled
                if (!_turnActive) {
                    _turnActive = true;
                    _firstChunkReceived = false;
                    _playbackEndTime = std::chrono::steady_clock::now();
                    emitStarted = true;
                }
            }
            if (resumeFromDrain) cancelDrainWait();
            if (emitStarted) {
                spdlog::info("[TTSFrameProcessor] Synthesis started");
                emitSynthesisState(transport::SynthesisState::STARTED);
            }
        }

        void TTSFrameProcessor::onSynthesisCompleted() {
            std::shared_ptr<transport::SynthesisIdleFrame> idle;
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                if (_cancelPending) {
                    // processFrame already flushed SDL and emitted INTERRUPTED.
                    spdlog::info("[TTSFrameProcessor] Synthesis finished after interrupt (no-op)");
                    return;
                }
                _providerBusy = _protectedSending = false;
                for (auto& part : _sentParts) {
                    if (part.synthesized) continue;
                    part.synthesized = true;   // its audio is all in: it ends playing with what's queued
                    part.endsAt = _playbackEndTime;
                    break;
                }
                if (_pendingSentences.empty()) {
                    idle = std::make_shared<transport::SynthesisIdleFrame>();
                    idle->playbackDelayMs = untilPlayed(std::chrono::steady_clock::now()).count() / 1000;
                }
            }
            if (idle) pushDownstream(idle);
            pumpSentences();
            maybeStartDrain();
        }

        std::string TTSFrameProcessor::currentReplyText(bool masked) {
            std::lock_guard<std::mutex> lock(_turnMutex);
            std::string text;
            for (const auto& part : _sentParts) text += (text.empty() ? "" : " ") + (masked ? part.sentence.logged : part.sentence.text);
            for (const auto& sentence : _pendingSentences) text += (text.empty() ? "" : " ") + (masked ? sentence.logged : sentence.text);
            return text.empty() ? (masked ? _lastReplyLogged : _lastReplyText) : text;
        }

        std::optional<transport::BargeInDecisionMode> TTSFrameProcessor::getPlayingPartDecision() {
            std::lock_guard<std::mutex> lock(_turnMutex);
            const auto now = std::chrono::steady_clock::now();
            // The sink plays a little behind the model: the hardware buffer.
            const auto margin = std::chrono::milliseconds(_hardwareBufferMarginMs);
            for (const auto& part : _sentParts)
                if (!part.synthesized || now < part.endsAt + margin) return part.sentence.bargeInDecision;
            return std::nullopt;
        }

        void TTSFrameProcessor::replaceProvider(std::shared_ptr<audio::GenericVoiceSynthesisProvider> provider) {
            {
                std::lock_guard<std::mutex> lock(_providerMutex);
                _replacement = provider == _synthesisProvider ? nullptr : std::move(provider);
                if (!_replacement) return;
            }
            bool cutOff;
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                cutOff = !_cutOff.empty();
            }
            if (cutOff) enqueueFrame(std::make_shared<RespeakFrame>(), FlowDirection::DOWNSTREAM);
        }

        void TTSFrameProcessor::respeakCutOff() {
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                if (_cutOff.empty() || _turnActive || _providerBusy || !_pendingSentences.empty()) return;
                {
                    std::lock_guard<std::mutex> provider(_providerMutex);
                    // Still the provider that failed: only the rest of the same reply tries it again.
                    if (_synthesisProvider == _cutOffBy && _cutOffClosed) return;
                    spdlog::info("[TTSFrameProcessor] speaking again, with {}, the {} part(s) the error cut off",
                                 _synthesisProvider ? _synthesisProvider->getName() : std::string(), _cutOff.size());
                }
                _pendingSentences = std::move(_cutOff);
                _cutOff.clear();
                _textClosed = _cutOffClosed;
            }
            pumpSentences();
            maybeStartDrain();
        }

        // On the pipeline thread, before a reply's text, when no reply is in progress.
        void TTSFrameProcessor::applyReplacement() {
            {
                std::lock_guard<std::mutex> turn(_turnMutex);
                if (_turnActive || _providerBusy || !_pendingSentences.empty()) return;
            }
            std::shared_ptr<audio::GenericVoiceSynthesisProvider> next, previous;
            {
                std::lock_guard<std::mutex> lock(_providerMutex);
                if (!_replacement) return;
                next = std::move(_replacement);
                _replacement.reset();
                previous = _synthesisProvider;
            }
            if (previous) previous->stopVoiceSynthesisProvider();
            next->setVoiceSynthesisResultListener(this);
            if (!next->startVoiceSynthesisProvider()) {
                spdlog::error("[TTSFrameProcessor] {} failed to start; keeping {}", next->getName(),
                              previous ? previous->getName() : std::string("none"));
                if (previous) previous->startVoiceSynthesisProvider();
                return;
            }
            {   // pumpSentences reads it under _turnMutex
                std::lock_guard<std::mutex> turn(_turnMutex);
                std::lock_guard<std::mutex> lock(_providerMutex);
                _synthesisProvider = next;
            }
            spdlog::info("[TTSFrameProcessor] now speaking with {}", next->getName());
        }

        void TTSFrameProcessor::onSynthesisError(const std::string& error) {
            spdlog::error("[TTSFrameProcessor] Synthesis error: {}", error);
            cancelDrainWait();
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                // What the user hasn't fully heard (its audio is flushed below): from the first part
                // not done playing, and what wasn't sent yet. Spoken again once another provider takes over.
                const auto heardBy = std::chrono::steady_clock::now() - std::chrono::milliseconds(_hardwareBufferMarginMs);
                _cutOff.clear();
                bool unheard = false;
                for (const auto& part : _sentParts) {
                    unheard = unheard || !part.synthesized || part.endsAt > heardBy;
                    if (unheard) _cutOff.push_back(part.sentence);
                }
                for (const auto& sentence : _pendingSentences) _cutOff.push_back(sentence);
                _cutOffClosed = _textClosed;
                {
                    std::lock_guard<std::mutex> provider(_providerMutex);
                    _cutOffBy = _synthesisProvider;
                }
                _sentParts.clear();
                _pendingSentences.clear();
                _providerBusy = _textClosed = _turnActive = _sentInTurn = _protectedSending = false;
                _protectedStart = _protectedEnd = {};
            }
            if (_playbackFlush) _playbackFlush();
            emitSynthesisState(transport::SynthesisState::ERROR, error);
            // After the cut-off is known: the callback may switch providers at once.
            if (_onProviderError) _onProviderError(error);
        }

        void TTSFrameProcessor::startDrainWait() {
            std::lock_guard<std::mutex> threadLock(_drainThreadMutex);
            {
                std::lock_guard<std::mutex> lock(_drainMutex);
                if (_drainThread.joinable()) _drainStop = true;
            }
            _drainCv.notify_all();
            if (_drainThread.joinable()) _drainThread.join();
            {
                std::lock_guard<std::mutex> lock(_drainMutex);
                _drainStop = false;
            }
            _drainThread = std::thread(&TTSFrameProcessor::drainWaitLoop, this);
        }

        void TTSFrameProcessor::cancelDrainWait() {
            std::lock_guard<std::mutex> threadLock(_drainThreadMutex);
            {
                std::lock_guard<std::mutex> lock(_drainMutex);
                _drainStop = true;
            }
            _drainCv.notify_all();
            if (_drainThread.joinable()) _drainThread.join();
            std::lock_guard<std::mutex> lock(_turnMutex);
            _draining = false;
        }

        void TTSFrameProcessor::drainWaitLoop() {
            // Wait until everything handed to the sink has played. The end time is re-read on every
            // pass because late chunks of the turn keep extending it.
            while (true) {
                int64_t remainingMs;
                {
                    std::lock_guard<std::mutex> lock(_turnMutex);
                    remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        _playbackEndTime - std::chrono::steady_clock::now()).count()
                        + static_cast<int64_t>(_hardwareBufferMarginMs);
                    if (_playbackPaused) remainingMs = 100;  // paused audio hasn't played; keep waiting
                }
                if (remainingMs <= 0) break;
                std::unique_lock<std::mutex> lock(_drainMutex);
                if (_drainCv.wait_for(lock, std::chrono::milliseconds(std::min<int64_t>(remainingMs, 100)),
                                      [this] { return _drainStop; }))
                    return; // cancelled by interrupt or by the turn resuming
            }

            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                _turnActive = _textClosed = _sentInTurn = _draining = false;
                _lastReplyText.clear();
                for (const auto& part : _sentParts) _lastReplyText += (_lastReplyText.empty() ? "" : " ") + part.sentence.text;
                _lastReplyLogged.clear();
                for (const auto& part : _sentParts) _lastReplyLogged += (_lastReplyLogged.empty() ? "" : " ") + part.sentence.logged;
                _sentParts.clear();
            }
            spdlog::info("[TTSFrameProcessor] Audio drained - emitting COMPLETED");
            if (_onAudioDrained) _onAudioDrained();
            emitSynthesisState(transport::SynthesisState::COMPLETED);
        }

        std::chrono::microseconds TTSFrameProcessor::untilPlayed(std::chrono::steady_clock::time_point now) const {
            if (_playbackPaused) return _playbackRemainingWhilePaused;
            return std::max(std::chrono::microseconds(0), std::chrono::duration_cast<std::chrono::microseconds>(_playbackEndTime - now));
        }

        void TTSFrameProcessor::onAudioDataReceived(const char* data, size_t size) {
            if (_cancelPending) return; // Barge-in in progress - discard incoming audio

            auto now = std::chrono::steady_clock::now();
            auto audioConfig = _synthesisProvider->getAudioConfiguration();
            int bytesPerSample = audioConfig.getSampleSizeInBytes();
            int channels = audioConfig.channels;
            int sampleRate = audioConfig.sampleRate;
            int64_t chunkUs = 0;
            std::chrono::microseconds delay{0};
            if (bytesPerSample > 0 && channels > 0 && sampleRate > 0) {
                chunkUs = (static_cast<int64_t>(size) / (bytesPerSample * channels)) * 1000000 / sampleRate;
            }
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                if (!_firstChunkReceived) {
                    _firstChunkReceived = true;
                    const double ttfaMs = std::chrono::duration<double, std::milli>(now - _synthesisStartTime).count();
                    _metrics.ttfa.observe(ttfaMs);
                    spdlog::info("[Timing] TTS first audio {:.0f} ms after the first sentence went to the voice", ttfaMs);
                }
                _metrics.chunk.observe(std::chrono::duration<double, std::milli>(
                    now - _synthesisStartTime).count());
                delay = untilPlayed(now);
                // Playback-end model for the drain wait (see _playbackEndTime).
                if (_playbackPaused)
                    _playbackRemainingWhilePaused += std::chrono::microseconds(chunkUs);
                else
                    _playbackEndTime = std::max(_playbackEndTime, now) + std::chrono::microseconds(chunkUs);
                if (_protectedSending) _protectedEnd = _playbackEndTime;
            }

            auto audioFrame = std::make_shared<transport::SynthesisFrame>();
            audioFrame->audioData.reserve(size);
            audioFrame->audioData.insert(audioFrame->audioData.end(), data, data + size);
            audioFrame->timestamp = transport::Frame::getCurrentTimestamp();
            audioFrame->sourceId = getName();
            audioFrame->playbackDelayMs = delay.count() / 1000;
            pushDownstream(audioFrame);
        }

        bool TTSFrameProcessor::shouldProcess(std::shared_ptr<transport::Frame> frame) const {
            auto type = frame->getType();
            return type == transport::FrameType::TEXT
                || type == transport::FrameType::TRANSCRIPTION
                || type == transport::FrameType::AGENT_STATE
                || dynamic_cast<const RespeakFrame*>(frame.get()) != nullptr
                || dynamic_cast<const transport::TurnReplacedFrame*>(frame.get()) != nullptr;
        }

        void TTSFrameProcessor::dropReplacedTurn(const std::shared_ptr<transport::TurnReplacedFrame>& replaced) {
            const uint64_t turnId = replaced->turnId;
            if (turnId == 0) {
                pushDownstream(replaced);
                return;
            }
            _replacedTurns.push_back(turnId);
            if (_replacedTurns.size() > 16) _replacedTurns.pop_front();
            bool playing = false;
            size_t dropped = 0;
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                const auto stale = [turnId](const Sentence& sentence) { return sentence.turnId == turnId; };
                const auto kept = std::remove_if(_pendingSentences.begin(), _pendingSentences.end(), stale);
                dropped = static_cast<size_t>(std::distance(kept, _pendingSentences.end()));
                _pendingSentences.erase(kept, _pendingSentences.end());
                if (_openTurnId == turnId) {   // its final frame will never come: the reply is closed
                    _textClosed = true;
                    _openTurnId = 0;
                }
                playing = std::any_of(_sentParts.begin(), _sentParts.end(),
                                      [&](const SentPart& part) { return stale(part.sentence); });
            }
            if (!playing) {
                pushDownstream(replaced);
                if (dropped) spdlog::info("[TTSFrameProcessor] Dropped {} queued sentence(s) of replaced turn {}", dropped, turnId);
                maybeStartDrain();   // what's left of the reply may already have played
                return;
            }
            // Its audio is already with the provider and the sink: stop it all, as an interrupt does,
            // then go on with what other turns still have queued (or finish the turn).
            spdlog::info("[TTSFrameProcessor] Stopping the reply to replaced turn {}", turnId);
            cancelDrainWait();
            _cancelPending = true;   // the provider's last audio of it is dropped
            {
                std::lock_guard<std::mutex> lock(_turnMutex);
                _sentParts.clear();
                _cutOff.clear();
                _providerBusy = _protectedSending = false;
                _protectedStart = _protectedEnd = {};
                _playbackPaused = false;   // the queued audio is gone
                _playbackEndTime = std::chrono::steady_clock::now();
            }
            if (_playbackFlush) _playbackFlush();
            if (_synthesisProvider) _synthesisProvider->cancelSynthesis();
            // shortcut: a provider that reports the cancelled sentence's completion later (not from
            // cancelSynthesis) can mark the next queued part done early; fine while queues hold one reply.
            _cancelPending = false;
            replaced->playbackStopped = true;
            pushDownstream(replaced);
            pumpSentences();
            maybeStartDrain();   // nothing else to say: COMPLETED once the margin passes
        }

        void TTSFrameProcessor::setMetricsConfig(const va::metrics::TTSMetricsConfig& config)
        {
            _metrics.config = config;
            FrameProcessor::setMetricsConfig(static_cast<const va::metrics::ProcessorMetricsConfig&>(config));
        }

    } // namespace pipeline
} // namespace va
