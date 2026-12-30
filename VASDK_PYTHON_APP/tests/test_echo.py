"""Voice mode on open speakers: app.py's own run_session with the app's config, on a simulated
sounddevice whose microphone hears the speaker. The microphone stays open, the assistant doesn't answer
itself, and the user talks over it. Skipped without the models or the providers.
"""

import argparse
import array
import os
import threading
import time
from pathlib import Path

import pytest

APP = Path(__file__).resolve().parent.parent
RATE = 16000
ECHO_DELAY = 1300   # samples: the speaker reaches the microphone 81 ms later, half as loud


class Room:
    """sounddevice's two raw streams, on one clock: 20 ms for the speaker, 100 ms for the microphone."""

    def __init__(self):
        self.lock = threading.Lock()
        self.said = array.array("h")   # the user's, still to be heard
        self.open = True
        self.streams = {}
        self.last_sound = 0.0

    def stream(self, kind):
        room = self

        class Stream:
            def __init__(self, samplerate, blocksize, callback, **_settings):
                assert samplerate == RATE
                self.blocksize, self.callback = blocksize, callback

            def start(self):
                room.streams[kind] = self

            def stop(self):
                room.streams.pop(kind, None)

            def close(self):
                pass

        return Stream

    def say(self, pcm):
        with self.lock:
            self.said.frombytes(pcm)

    def run(self):
        played, heard = array.array("h", bytes(2 * ECHO_DELAY)), array.array("h")
        following = time.monotonic()
        while self.open:
            following += 0.02
            time.sleep(max(0.0, following - time.monotonic()))
            speaker, microphone = self.streams.get("speaker"), self.streams.get("microphone")
            out = bytearray(RATE // 50 * 2)
            if speaker:
                speaker.callback(out, RATE // 50, None, None)
            block = array.array("h", bytes(out))
            if max(block) > 200:
                self.last_sound = time.monotonic()
            played.extend(block)
            with self.lock:
                user = self.said[:len(block)]
                del self.said[:len(block)]
            user.extend([0] * (len(block) - len(user)))
            heard.extend(max(-32768, min(32767, voice + echo // 2)) for voice, echo in zip(user, played))
            del played[:len(block)]
            if microphone and len(heard) >= microphone.blocksize:
                microphone.callback(heard[:microphone.blocksize].tobytes(), microphone.blocksize, None, None)
                del heard[:microphone.blocksize]
            elif not microphone:
                del heard[:]


@pytest.fixture
def models():
    folder = Path(os.environ.get("VASDK_TEST_MODELS_DIR", APP.parent / "build" / "VASDK_3P_IMPL" / "models"))
    for needed in ("silero_vad.onnx", "whistle", "neutts_mini/neutts-backbone-q8_0.gguf", "localvqe.gguf"):
        if not (folder / needed).exists():
            pytest.skip(f"missing {folder / needed}")
    return folder


def spoken(vasdk, providers, models, line):
    """The user's line, in another voice: a second session with no agent says it."""
    pcm, done = [], threading.Event()
    cook = vasdk.Session(APP / "config" / "demo_cook.txtpb", providers, None, id="cook", models_dir=models)
    cook.on_audio(pcm.append)
    cook.on_event(lambda event: done.set() if event.WhichOneof("kind") == "agent_state"
                  and event.agent_state.state == "LISTENING" and pcm else None)
    cook.start()
    cook.say(line)
    assert done.wait(60), f"the user's voice: {line}"
    cook.close()
    return b"".join(pcm)


def until(condition, timeout=30):
    end = time.monotonic() + timeout
    while not condition():
        if time.monotonic() > end:
            return False
        time.sleep(0.01)
    return True


def test_the_user_talks_over_it_on_open_speakers(vasdk, models, monkeypatch):
    import app
    from kitchen import Kitchen, audio

    for name in [name for name in os.environ if name.startswith("LLM_")]:
        monkeypatch.delenv(name)   # no LLM: the agent alone
    monkeypatch.delenv("ECHO_CANCELLATION", raising=False)   # the default: LocalVQE
    vasdk.set_log_level("warn")
    try:
        providers = vasdk.Providers()
        lines = [spoken(vasdk, providers, models, line) for line in ("Set a timer for ten minutes.", "What can I make?")]
    except vasdk.VasdkError as error:
        pytest.skip(str(error))

    room = Room()
    devices = type("sounddevice", (), {"RawOutputStream": room.stream("speaker"), "RawInputStream": room.stream("microphone")})
    monkeypatch.setattr(audio, "sounddevice", devices)

    replies, transcripts, interruptions, sessions = [], [], [], []
    make_session = app.make_session

    def watched_session(*arguments):
        session = make_session(*arguments)
        printer = arguments[-1]

        @session.on_event
        def event(event):
            kind = event.WhichOneof("kind")
            if kind == "agent_reply" and event.agent_reply.is_final:
                replies.append(event.agent_reply.text)
            elif kind == "transcript" and event.transcript.is_final:
                transcripts.append(event.transcript.text)
            elif kind == "agent_state" and event.agent_state.transition == "BARGE_IN_INTERRUPT":
                interruptions.append(len(replies))
            printer(event)

        sessions.append(session)
        return session

    monkeypatch.setattr(app, "make_session", watched_session)

    def quiet():
        return time.monotonic() - room.last_sound > 0.8

    problems, finished = [], threading.Event()

    def conversation():
        def check(ok, what):
            if not ok:
                problems.append(f"{what}; replies {replies}, heard {transcripts}, interrupted {len(interruptions)} times")
            return ok

        try:
            if not check(until(lambda: replies and room.last_sound and quiet(), 60), "the greeting is said"):
                return
            check(not transcripts and not interruptions, "it didn't hear its own greeting")
            room.say(lines[0])
            if not check(until(lambda: any("Timer set for 10 minutes" in reply for reply in replies)), "the user is heard"):
                return
            until(quiet)
            sessions[0].inject_text("help")
            count = len(replies)
            check(until(lambda: len(replies) > count and not quiet()), "it says what it can do")
            time.sleep(4)   # into that reply, past the 3 s in which speech continues the turn before
            check(not quiet(), "it is still speaking")
            room.say(lines[1])
            check(until(lambda: any("I know how to make" in reply for reply in replies)), "the user is heard over it")
            check(len(interruptions) == 1, "the user interrupted it, once")
        finally:
            finished.set()

    class Clock:   # app.py's wait for Ctrl+C, pressed when the conversation is over
        monotonic = staticmethod(time.monotonic)

        @staticmethod
        def sleep(_seconds):
            finished.wait()
            raise KeyboardInterrupt

    monkeypatch.setattr(app, "time", Clock)
    kitchen = Kitchen()
    registry = vasdk.Registry()
    kitchen.register(registry)
    agent = vasdk.Agent.load(APP / "agent" / "kitchen.txtpb", registry)
    settings = argparse.Namespace(mode="voice", config=str(APP / "config" / "engine.txtpb"), models=str(models),
                                  barge_in=False, mute=False, verbose=False)
    threads = [threading.Thread(target=room.run), threading.Thread(target=conversation)]
    for thread in threads:
        thread.start()
    try:
        app.run_session(settings, kitchen, agent)
    finally:
        room.open = False
        finished.set()
        for thread in threads:
            thread.join()
        kitchen.timers.cancel()
    assert not problems, "\n".join(problems)
