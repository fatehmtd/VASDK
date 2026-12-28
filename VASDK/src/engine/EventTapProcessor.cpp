#include "engine/EventTapProcessor.h"
#include "flow/Tools.h"

#include "vasdk/engine/events.pb.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>

namespace va {
namespace engine {

EventDispatcher::EventDispatcher(size_t maxQueued) : _maxQueued(maxQueued), _thread([this] { run(); }) {}

EventDispatcher::~EventDispatcher() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _stopping = true;
    }
    _wake.notify_all();
    _thread.join();
}

int EventDispatcher::addListener(EventListener listener) {
    std::lock_guard<std::mutex> lock(_mutex);
    _listeners.emplace_back(_nextId, std::make_shared<EventListener>(std::move(listener)));
    return _nextId++;
}

void EventDispatcher::removeListener(int id) {
    std::lock_guard<std::mutex> lock(_mutex);
    _listeners.erase(std::remove_if(_listeners.begin(), _listeners.end(),
                                    [id](const auto& entry) { return entry.first == id; }),
                     _listeners.end());
}

void EventDispatcher::post(vasdk::engine::Event event) {
    if (event.timestamp_ms() == 0) {
        event.set_timestamp_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    }
    if (event.session_id().empty() && !_sessionId.empty()) event.set_session_id(_sessionId);
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_queue.size() >= _maxQueued) {
            _queue.pop_front();
            if (_dropped++ % 100 == 0) spdlog::warn("[EventDispatcher] Listeners too slow: {} events dropped", _dropped);
        }
        _queue.push_back(std::make_shared<vasdk::engine::Event>(std::move(event)));
    }
    _wake.notify_one();
}

void EventDispatcher::run() {
    std::unique_lock<std::mutex> lock(_mutex);
    while (true) {
        _wake.wait(lock, [this] { return _stopping || !_queue.empty(); });
        if (_queue.empty()) return;   // stopping, and everything was delivered
        auto event = std::move(_queue.front());
        _queue.pop_front();
        auto listeners = _listeners;   // a copy: listeners run unlocked and may change the list
        lock.unlock();
        for (const auto& [id, listener] : listeners) {
            try {
                (*listener)(*event);
            } catch (const std::exception& e) {
                spdlog::error("[EventDispatcher] Listener {} threw: {}", id, e.what());
            }
        }
        lock.lock();
    }
}

void EventTapProcessor::postListeningWindow(const transport::AgentStateFrame& frame) {
    vasdk::engine::Event event;
    auto* window = event.mutable_listening_window();
    if (frame.listenWindowMs != 0) {
        window->set_state(vasdk::engine::ListeningWindow::OPENED);
        window->set_closes_in_ms(frame.listenWindowMs);
        _listeningWindowOpen = true;
    } else if (!_listeningWindowOpen) {
        return;
    } else if (frame.transition == transport::AgentStateTransition::USER_STARTED_SPEAKING) {
        window->set_state(vasdk::engine::ListeningWindow::EXTENDED);
        window->set_reason("user_speaking");
        _listeningWindowOpen = false;
    } else {
        window->set_state(vasdk::engine::ListeningWindow::CLOSED);
        window->set_reason(frame.transition == transport::AgentStateTransition::FOLLOW_UP_WINDOW_CLOSED
                               ? "timeout" : transport::toString(frame.transition));
        _listeningWindowOpen = false;
    }
    _dispatcher->post(std::move(event));
}

bool EventTapProcessor::shouldProcess(std::shared_ptr<transport::Frame> frame) const {
    switch (frame->getType()) {
    case transport::FrameType::TRANSCRIPTION:
    case transport::FrameType::TEXT:
    case transport::FrameType::AGENT_STATE:
    case transport::FrameType::ERROR:
    case transport::FrameType::VAD_STATE:
    case transport::FrameType::SPEAKER_IDENTIFICATION:
    case transport::FrameType::SPEAKER_ENROLLMENT:
    case transport::FrameType::LIP_SYNC:
        return true;
    default:
        return false;
    }
}

namespace {
void describeTranscript(const transport::TranscriptionFrame& frame, vasdk::engine::Transcript& transcript) {
    const auto& said = frame.transcriptionResult.text;
    transcript.set_text(frame.sensitive ? flow::maskValue(said) : said);
    transcript.set_is_final(frame.isFinal);
    transcript.set_confidence(frame.transcriptionResult.confidence);
    transcript.set_is_backchannel(frame.isBackchannel);
    transcript.set_is_follow_up(frame.isFollowUp);
    transcript.set_replaces_transcripts(frame.replacesTranscripts);
}

void describeSpeaker(const transport::SpeakerIdentificationFrame& frame, vasdk::engine::SpeakerIdentified& identified) {
    identified.set_speaker_id(frame.speakerId);
    identified.set_similarity(frame.confidence);
    identified.set_new_speaker(frame.isNewSpeaker);
    identified.set_tracked_similarity(frame.trackedSimilarity);
}

void describeEnrollment(const transport::SpeakerEnrollmentFrame& frame, vasdk::engine::Event& event) {
    if (frame.status == transport::SpeakerEnrollmentStatus::REQUESTED) return;   // no outcome yet
    auto* outcome = event.mutable_speaker_enrollment();
    outcome->set_speaker_id(frame.speakerId);
    outcome->set_status(frame.status == transport::SpeakerEnrollmentStatus::ENROLLED
                            ? vasdk::engine::SpeakerEnrollment::ENROLLED : vasdk::engine::SpeakerEnrollment::FAILED);
    outcome->set_error(frame.errorMessage);
}

void describeLipSync(const transport::LipSyncFrame& frame, vasdk::engine::LipSync& mouth) {
    mouth.set_delay_ms(frame.delayMs);
    mouth.set_step_ms(frame.stepMs);
    mouth.set_provider(frame.provider);
    for (const auto& shape : frame.shapes) mouth.add_shapes()->mutable_weights()->Add(shape.begin(), shape.end());
}

void describeError(const transport::ErrorFrame& frame, vasdk::engine::Error& error) {
    error.set_severity(frame.severity == transport::ErrorSeverity::WARNING ? vasdk::engine::Error::SEVERITY_WARNING
                       : frame.severity == transport::ErrorSeverity::FATAL ? vasdk::engine::Error::SEVERITY_FATAL
                                                                           : vasdk::engine::Error::SEVERITY_ERROR);
    error.set_source(frame.sourceId);
    error.set_message(frame.errorMessage);
    error.set_code(frame.errorCode);
}
} // namespace

void EventTapProcessor::processFrame(std::shared_ptr<transport::Frame> frame, pipeline::FlowDirection direction) {
    const auto type = frame->getType();
    const bool downstream = direction == pipeline::FlowDirection::DOWNSTREAM;
    vasdk::engine::Event event;
    if (type == transport::FrameType::LIP_SYNC)
        describeLipSync(static_cast<const transport::LipSyncFrame&>(*frame), *event.mutable_lip_sync());
    else if (type == transport::FrameType::ERROR)
        describeError(static_cast<const transport::ErrorFrame&>(*frame), *event.mutable_error());
    else if (downstream)
        describeConversation(*frame, event);
    if (event.kind_case() != vasdk::engine::Event::KIND_NOT_SET) _dispatcher->post(std::move(event));

    if (type == transport::FrameType::LIP_SYNC) return;   // comes upstream, from after TTS: no one further up needs it
    if (downstream && type == transport::FrameType::AGENT_STATE)
        postListeningWindow(static_cast<const transport::AgentStateFrame&>(*frame));
    if (downstream) pushDownstream(frame);
    else pushUpstream(frame);
}

// What was said, by whom, and the assistant's state: the frames that matter on their way downstream only.
void EventTapProcessor::describeConversation(const transport::Frame& frame, vasdk::engine::Event& event) {
    switch (frame.getType()) {
    case transport::FrameType::TRANSCRIPTION:
        describeTranscript(static_cast<const transport::TranscriptionFrame&>(frame), *event.mutable_transcript());
        break;
    case transport::FrameType::TEXT:
        describeReply(static_cast<const transport::TextFrame&>(frame), event);
        break;
    case transport::FrameType::AGENT_STATE:
        describeAgentState(static_cast<const transport::AgentStateFrame&>(frame), event);
        break;
    case transport::FrameType::VAD_STATE:
        describeUserSpeech(static_cast<const transport::VADStateFrame&>(frame).state, event);
        break;
    case transport::FrameType::SPEAKER_IDENTIFICATION:
        describeSpeaker(static_cast<const transport::SpeakerIdentificationFrame&>(frame), *event.mutable_speaker_identified());
        break;
    case transport::FrameType::SPEAKER_ENROLLMENT:
        describeEnrollment(static_cast<const transport::SpeakerEnrollmentFrame&>(frame), event);
        break;
    default:
        break;
    }
}

// The reply so far, with this piece of it; the last piece adds the choices, UI and what's expected.
void EventTapProcessor::describeReply(const transport::TextFrame& frame, vasdk::engine::Event& event) {
    _reply += frame.text;
    if (_reply.empty()) return;   // an empty final closing an empty reply
    auto* reply = event.mutable_agent_reply();
    reply->set_text(flow::redact(_reply, frame.sensitiveValues));
    reply->set_is_final(frame.isFinal);
    if (!frame.isFinal) return;
    reply->set_expects_reply(frame.isExpecting);
    for (const auto& choice : frame.choices) {
        reply->add_choices(choice.text);
        reply->add_choice_values(choice.value);
    }
    reply->set_ui_json(frame.uiJson);
    if (!frame.expectBytes.empty() && !reply->mutable_expect()->ParseFromString(frame.expectBytes))
        spdlog::warn("[EventTap] unreadable expectation on a reply");
    if (_saidObserver) _saidObserver(reply->text(), frame.sourceId);
    _reply.clear();
}

void EventTapProcessor::describeAgentState(const transport::AgentStateFrame& frame, vasdk::engine::Event& event) {
    // A new or cut-off reply: whatever was streamed before is not part of the next one.
    if (frame.currentState == transport::AgentState::THINKING || frame.currentState == transport::AgentState::INTERRUPTED)
        _reply.clear();
    auto* change = event.mutable_agent_state();
    change->set_state(transport::toString(frame.currentState));
    change->set_previous_state(transport::toString(frame.previousState));
    change->set_transition(transport::toString(frame.transition));
}

void EventTapProcessor::describeUserSpeech(transport::VADState state, vasdk::engine::Event& event) {
    using Speech = vasdk::engine::UserSpeech;
    switch (state) {
    case transport::VADState::STARTING:
        event.mutable_user_speech()->set_state(Speech::STARTED);
        _userSpeechOpen = true;
        _userSpeechConfirmed = false;
        break;
    case transport::VADState::ONGOING:
    case transport::VADState::RESUMING:
        event.mutable_user_speech()->set_state(Speech::ONGOING);
        _userSpeechConfirmed = true;
        break;
    case transport::VADState::ENDED:
        event.mutable_user_speech()->set_state(Speech::ENDED);
        _userSpeechOpen = false;
        break;
    case transport::VADState::QUIET:
        // Quiet with no ENDED: a false start (STARTING then QUIET), or speech that ended unannounced
        if (_userSpeechOpen) event.mutable_user_speech()->set_state(_userSpeechConfirmed ? Speech::ENDED : Speech::CANCELLED);
        _userSpeechOpen = false;
        break;
    default:
        break;
    }
}

} // namespace engine
} // namespace va
