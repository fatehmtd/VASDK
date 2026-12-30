"""TLS in the C library itself, where every provider's is linked together: two TLS libraries that share
function names (OpenSSL, and libwebsockets' mbedTLS wrapper) crash one another there, and in no
smaller test. The remote control serves HTTPS, and Deepgram, whose client is on libwebsockets, is
reached with a made-up key, which it refuses: skipped without a network or without Deepgram.
ctest runs it as vasdk_python_https; the binding comes from conftest.py.
"""

import json
import shutil
import socket
import ssl
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path

import pytest


def silent_providers(vasdk):
    """A VAD, an STT, a turn model and a TTS that do nothing: a session needs them, and no models."""
    registry = vasdk.Providers()

    @registry.vad("silent")
    class Vad:
        def __init__(self, sink, sample_rate):
            pass

        def detect(self, pcm):
            return 0.0

    @registry.stt("silent")
    class Stt:
        def __init__(self, sink, sample_rate):
            pass

        def write(self, pcm):
            pass

        def end_of_speech(self):
            pass

    @registry.turn("silent")
    class Turn:
        def __init__(self, sink, sample_rate):
            pass

        def evaluate(self, pcm):
            return 0.0

    @registry.tts("silent")
    class Tts:
        def __init__(self, sink, sample_rate):
            self.sink = sink

        def synthesize(self, text):
            self.sink.done()
            return True

    return registry


@pytest.fixture
def certificate(tmp_path):
    """A self-signed certificate for 127.0.0.1 and its key, as PEM files."""
    openssl = shutil.which("openssl")
    if not openssl:
        pytest.skip("no openssl command to make a certificate with")
    config, cert, key = tmp_path / "openssl.cnf", tmp_path / "cert.pem", tmp_path / "key.pem"
    config.write_text("[req]\ndistinguished_name=name\nx509_extensions=extensions\nprompt=no\n"
                      "[name]\nCN=127.0.0.1\n[extensions]\nsubjectAltName=IP:127.0.0.1\n")
    subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-config", str(config),
                    "-keyout", str(key), "-out", str(cert)], check=True, capture_output=True)
    return cert, key


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def test_the_remote_control_serves_https(vasdk, certificate, tmp_path):
    cert, key = certificate
    port = free_port()
    config = tmp_path / "engine.txtpb"
    config.write_text('providers { vad { id: "silent" } stt { id: "silent" } turn { id: "silent" } tts { id: "silent" } }\n'
                      f'remote_control {{ enabled: true bind: "127.0.0.1:{port}" token: "s3cret" tls {{ '
                      f"cert_file: {json.dumps(str(cert))} key_file: {json.dumps(str(key))} }} }}\n")
    session = vasdk.Session(config, silent_providers(vasdk))
    session.start()
    try:
        trusted = ssl.create_default_context(cafile=str(cert))
        page = urllib.request.urlopen(f"https://127.0.0.1:{port}/", timeout=10, context=trusted)
        assert page.status == 200 and b"EventSource" in page.read()
        with pytest.raises(urllib.error.HTTPError) as refused:
            urllib.request.urlopen(f"https://127.0.0.1:{port}/events", timeout=10, context=trusted)
        assert refused.value.code == 401, "no token"
    finally:
        session.close()


# In a process of its own: what it reports is in VASDK's log, and a crash is its exit code
REACH_DEEPGRAM = """
import sys
sys.path[:0] = [sys.argv[1], sys.argv[2]]
import test_https, vasdk
session = vasdk.Session(sys.argv[3], test_https.silent_providers(vasdk))
try:
    session.start()
except vasdk.VasdkError:
    pass
session.close()
"""


def test_deepgram_is_reached(tmp_path):
    try:
        socket.create_connection(("api.deepgram.com", 443), timeout=5).close()
    except OSError as error:
        pytest.skip(f"no way to api.deepgram.com: {error}")
    config = tmp_path / "engine.txtpb"
    config.write_text('providers { vad { id: "silent" } stt { id: "silent" } turn { id: "silent" } tts { id: "deepgram" options { '
                      '[type.googleapis.com/vasdk.providers.DeepgramTtsOptions] { api_key: "made-up" } } } }\n')
    tests = Path(__file__).resolve().parent
    run = subprocess.run([sys.executable, "-c", REACH_DEEPGRAM, str(tests), str(tests.parent), str(config)],
                         capture_output=True, timeout=60)
    log = (run.stdout + run.stderr).decode(errors="replace")
    if "deepgram: not built into this binary" in log:
        pytest.skip("a build without Deepgram")
    assert run.returncode == 0, log[-3000:]
    assert "unauthorized" in log, "refused for its key, so TLS and the certificate were fine:\n" + log[-3000:]
