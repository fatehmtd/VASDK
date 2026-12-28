#include "engine/RemoteControl.h"

#include "engine/Session.h"

#include <google/protobuf/util/json_util.h>
#include <spdlog/spdlog.h>

#ifdef VASDK_HAS_HTTPLIB
#include <httplib.h>
#endif

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace va {
namespace engine {

namespace {

// The trace page: the token comes in its own address (?token=...), and goes with each request.
constexpr const char* tracePage = R"html(<!doctype html>
<html><head><meta charset="utf-8"><title>VASDK session</title>
<style>
body { font: 14px system-ui, sans-serif; margin: 0; display: flex; flex-direction: column; height: 100vh; }
header { padding: 8px 12px; background: #1f2937; color: #fff; }
#trace { flex: 1; overflow: auto; padding: 8px 12px; font-family: ui-monospace, monospace; }
.kind { color: #2563eb; } .you { color: #047857; } .bot { color: #7c3aed; } .error { color: #b91c1c; }
form { display: flex; gap: 8px; padding: 8px 12px; border-top: 1px solid #e5e7eb; }
input { flex: 1; padding: 6px; }
</style></head><body>
<header>VASDK session <span id="status">connecting...</span></header>
<div id="trace" aria-live="polite"></div>
<form id="say"><label for="text">Type as the user:</label><input id="text" autocomplete="off"><button>Send</button></form>
<script>
const token = new URLSearchParams(location.search).get("token") || "";
const trace = document.getElementById("trace");
function line(kind, text, style) {
  const row = document.createElement("div");
  row.innerHTML = '<span class="kind"></span> <span></span>';
  row.children[0].textContent = "[" + kind + "]";
  row.children[1].textContent = text;
  if (style) row.children[1].className = style;
  trace.appendChild(row);
  trace.scrollTop = trace.scrollHeight;
}
function describe(event) {
  if (event.transcript) return event.transcript.isFinal ? ["you", event.transcript.text, "you"] : null;
  if (event.agentReply) return event.agentReply.isFinal ? ["assistant", event.agentReply.text, "bot"] : null;
  if (event.pageChanged) { const p = event.pageChanged;
    return ["page", (p.fromFlow || "") + "/" + (p.fromPage || "") + " → " + p.toFlow + "/" + p.toPage + " (" + p.reason + ")"]; }
  if (event.agentState) return ["state", event.agentState.previousState + " → " + event.agentState.state];
  if (event.error) return ["error", event.error.message, "error"];
  const kind = Object.keys(event).find(key => key !== "timestampMs" && key !== "sessionId");
  return kind ? [kind, JSON.stringify(event[kind])] : null;
}
const events = new EventSource("events?token=" + encodeURIComponent(token));
events.onopen = () => document.getElementById("status").textContent = "live";
events.onerror = () => document.getElementById("status").textContent = "disconnected (is the token right?)";
events.onmessage = message => { const shown = describe(JSON.parse(message.data)); if (shown) line(...shown); };
document.getElementById("say").onsubmit = async submit => {
  submit.preventDefault();
  const text = document.getElementById("text");
  const answer = await fetch("command", { method: "POST", headers: { "Authorization": "Bearer " + token },
                                          body: JSON.stringify({ injectText: text.value }) });
  if (!answer.ok) line("command", (await answer.json()).error || answer.statusText, "error");
  text.value = "";
};
</script></body></html>)html";

// The same length and bytes, compared in a time that doesn't depend on where they differ.
bool sameToken(const std::string& given, const std::string& expected) {
    if (given.size() != expected.size()) return false;
    unsigned char difference = 0;
    for (size_t i = 0; i < given.size(); ++i) difference |= static_cast<unsigned char>(given[i] ^ expected[i]);
    return difference == 0;
}

std::string errorJson(const std::string& message) {
    std::string quoted;
    for (const char c : message) {
        if (c == '"' || c == '\\') quoted += '\\';
        quoted += c;
    }
    return "{\"error\": \"" + quoted + "\"}";
}

#ifdef VASDK_HAS_HTTPLIB
// "127.0.0.1:8765" → its host and port; false, with `error` set, when it isn't that.
bool splitAddress(const std::string& address, std::string& host, int& port, std::string* error) {
    const auto colon = address.rfind(':');
    if (colon == std::string::npos || colon == 0) {
        *error = "bind \"" + address + "\" isn't host:port";
        return false;
    }
    host = address.substr(0, colon);
    try {
        port = std::stoi(address.substr(colon + 1));
        return true;
    } catch (...) {
        *error = "bind \"" + address + "\" has no port";
        return false;
    }
}

void refuse(httplib::Response& response, int status, const std::string& reason) {
    response.status = status;
    response.set_content(errorJson(reason), "application/json");
}
#endif

} // namespace

struct RemoteControl::State {
    State(Session& running, vasdk::engine::RemoteControl settings) : session(running), config(std::move(settings)) {}
    Session& session;
    vasdk::engine::RemoteControl config;
    int listenerId = -1;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::pair<uint64_t, std::string>> recent;   // event id, its JSON
    size_t keptEvents = 512;
    uint64_t nextId = 1;
    bool stopping = false;
    int port = 0;
#ifdef VASDK_HAS_HTTPLIB
    std::unique_ptr<httplib::Server> server;   // an SSLServer with tls
    std::thread thread;

    // Each of these is false, with `error` set, when it can't.
    bool createServer(const std::string& host, const std::string& address, std::string* error);
    bool createSecureServer(std::string* error);
    bool listen(const std::string& host, int wantedPort, const std::string& address, std::string* error);

    bool authorized(const httplib::Request& request) const;
    // GET /events: the kept events, then each new one as it comes.
    void streamEvents(const httplib::Request& request, httplib::Response& response);
    // The events from `cursor` on, once there are some; false ends the stream.
    bool sendEvents(uint64_t& cursor, httplib::DataSink& sink);
    // Keeps an event for the streams, and wakes them.
    void keep(const vasdk::engine::Event& event);
#endif
};

#ifdef VASDK_HAS_HTTPLIB
bool RemoteControl::State::createServer(const std::string& host, const std::string& address, std::string* error) {
    if (config.has_tls()) return createSecureServer(error);
    server = std::make_unique<httplib::Server>();
    const bool here = host == "localhost" || host == "::1" || host.rfind("127.", 0) == 0;
    if (!here)
        spdlog::warn("[RemoteControl] {} is reachable beyond this machine over plain HTTP: the token and the conversation "
                     "travel unencrypted. Give it tls.", address);
    return true;
}

bool RemoteControl::State::createSecureServer(std::string* error) {
    const auto& tls = config.tls();
    if (tls.cert_file().empty() || tls.key_file().empty()) {
        *error = "tls needs a cert_file and a key_file";
        return false;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    server = std::make_unique<httplib::SSLServer>(tls.cert_file().c_str(), tls.key_file().c_str());
    if (server->is_valid()) return true;
    *error = "tls: can't use " + tls.cert_file() + " and " + tls.key_file() + " (PEM certificate and key)";
#else
    *error = "tls: this build's HTTP server has no TLS (cpp-httplib without OpenSSL)";
#endif
    return false;
}

bool RemoteControl::State::listen(const std::string& host, int wantedPort, const std::string& address, std::string* error) {
    if (wantedPort == 0) {
        port = server->bind_to_any_port(host);
        if (port > 0) return true;
        *error = "can't listen on " + host;
        return false;
    }
    if (!server->bind_to_port(host, wantedPort)) {
        *error = "can't listen on " + address + " (in use?)";
        return false;
    }
    port = wantedPort;
    return true;
}

bool RemoteControl::State::authorized(const httplib::Request& request) const {
    const auto header = request.get_header_value("Authorization");
    const std::string given = header.rfind("Bearer ", 0) == 0 ? header.substr(7) : request.get_param_value("token");
    return sameToken(given, config.token());
}

void RemoteControl::State::streamEvents(const httplib::Request& request, httplib::Response& response) {
    if (!authorized(request)) return refuse(response, 401, "unauthorized");
    auto cursor = std::make_shared<uint64_t>(0);   // the next event this stream sends; 0: the first kept
    response.set_header("Cache-Control", "no-cache");
    response.set_chunked_content_provider("text/event-stream",
                                          [this, cursor](size_t, httplib::DataSink& sink) { return sendEvents(*cursor, sink); });
}

bool RemoteControl::State::sendEvents(uint64_t& cursor, httplib::DataSink& sink) {
    std::unique_lock<std::mutex> lock(mutex);
    const bool woken = changed.wait_for(lock, std::chrono::seconds(15),
                                        [&] { return stopping || (!recent.empty() && recent.back().first >= cursor); });
    if (stopping) return false;
    std::string out = woken ? "" : ": still here\n\n";   // shows a closed connection, keeps proxies from closing it
    for (const auto& [id, json] : recent) {
        if (id < cursor) continue;
        out += "id: " + std::to_string(id) + "\ndata: " + json + "\n\n";
        cursor = id + 1;
    }
    lock.unlock();
    return sink.write(out.data(), out.size());
}

void RemoteControl::State::keep(const vasdk::engine::Event& event) {
    std::string json;
    if (!google::protobuf::util::MessageToJsonString(event, &json).ok()) return;
    {
        std::lock_guard<std::mutex> lock(mutex);
        recent.emplace_back(nextId++, std::move(json));
        while (recent.size() > keptEvents) recent.pop_front();
    }
    changed.notify_all();
}

namespace {

// POST /command: does what the body, a Command as JSON, asks.
void runCommand(RemoteControl& remote, const httplib::Request& request, httplib::Response& response) {
    vasdk::engine::Command command;
    if (!google::protobuf::util::JsonStringToMessage(request.body, &command).ok())
        return refuse(response, 400, "not a Command: {\"injectText\": \"...\"}, {\"selectChoice\": 0}, ...");
    std::string reason;
    if (!remote.handle(command, &reason)) return refuse(response, reason.rfind("observe only", 0) == 0 ? 403 : 400, reason);
    response.set_content("{\"ok\": true}", "application/json");
}

} // namespace
#endif

RemoteControl::RemoteControl(std::unique_ptr<State> state) : _state(std::move(state)) {}

RemoteControl::~RemoteControl() {
    if (_state->listenerId >= 0) _state->session.removeListener(_state->listenerId);
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        _state->stopping = true;
    }
    _state->changed.notify_all();
#ifdef VASDK_HAS_HTTPLIB
    if (_state->server) _state->server->stop();
    if (_state->thread.joinable()) _state->thread.join();
#endif
}

uint16_t RemoteControl::port() const { return static_cast<uint16_t>(_state->port); }

bool RemoteControl::handle(const vasdk::engine::Command& command, std::string* error) {
    auto fail = [error](const std::string& message) {
        if (error) *error = message;
        return false;
    };
    if (_state->config.mode() != vasdk::engine::RemoteControl::CONTROL) return fail("observe only: this session takes no commands");
    return _state->session.handle(command, error);
}

std::unique_ptr<RemoteControl> RemoteControl::start(Session& session, const vasdk::engine::RemoteControl& config, std::string* error) {
    auto fail = [error](const std::string& message) -> std::unique_ptr<RemoteControl> {
        if (error) *error = "remote_control: " + message;
        return nullptr;
    };
    if (config.token().empty()) return fail("needs a token (token: \"${VASDK_RC_TOKEN}\")");
#ifndef VASDK_HAS_HTTPLIB
    (void)session;
    return fail("this build has no HTTP server (VASDK_ENABLE_WEBSOCKET_SERVER)");
#else
    const std::string address = config.bind().empty() ? "127.0.0.1:8765" : config.bind();
    std::string host, reason;
    int port = 0;
    if (!splitAddress(address, host, port, &reason)) return fail(reason);

    std::unique_ptr<RemoteControl> remote(new RemoteControl(std::make_unique<State>(session, config)));
    State* state = remote->_state.get();
    if (config.has_kept_events()) state->keptEvents = static_cast<size_t>(std::max(config.kept_events(), 1));
    if (!state->createServer(host, address, &reason)) return fail(reason);
    state->server->Get("/", [](const httplib::Request&, httplib::Response& response) { response.set_content(tracePage, "text/html"); });
    state->server->Get("/events", [state](const httplib::Request& request, httplib::Response& response) { state->streamEvents(request, response); });
    state->server->Post("/command", [state, remote = remote.get()](const httplib::Request& request, httplib::Response& response) {
        if (!state->authorized(request)) return refuse(response, 401, "unauthorized");
        runCommand(*remote, request, response);
    });

    if (!state->listen(host, port, address, &reason)) return fail(reason);
    state->listenerId = session.addListener([state](const vasdk::engine::Event& event) { state->keep(event); });
    state->thread = std::thread([state] { state->server->listen_after_bind(); });
    state->server->wait_until_ready();
    spdlog::info("[RemoteControl] {} on {}://{}:{}", config.mode() == vasdk::engine::RemoteControl::CONTROL ? "control" : "observe",
                 config.has_tls() ? "https" : "http", host, state->port);
    return remote;
#endif
}

} // namespace engine
} // namespace va
