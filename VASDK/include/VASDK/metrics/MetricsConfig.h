#pragma once

#include <VASDK/vasdk_export.h>

#include <string>
#include <vector>
#include <cstdint>

#ifdef VASDK_HAS_JSON
#include <nlohmann/json.hpp>
#endif

// Forward-declare spdlog level so we avoid pulling the whole header in here.
namespace spdlog { namespace level { enum level_enum : int; } }

namespace va {
namespace metrics {

/**
 * Config for every SlidingWindowSampler instance.
 *
 * windowSize must be a power of 2 for the lock-free modulo to be cheap.
 * quantiles drives the number of P2Quantile estimators allocated per sampler.
 */
struct SamplerConfig {
    size_t              windowSize = 1024;               // ring buffer slot count
    std::vector<double> quantiles  = {0.5, 0.95, 0.99}; // P2Quantile instances per sampler
};

/**
 * Config for the AlertDispatcher background thread.
 *
 * queueCapacity is the bounded SPSC queue depth. When full, new alerts are
 * dropped silently - audio threads are never blocked.
 */
struct AlertDispatcherConfig {
    size_t queueCapacity = 64;
    bool   enabled       = true;
};

/**
 * Config for MetricsCollector registry.
 *
 * namePrefix is prepended to every metric name at registration time.
 * windowSize = 0 in a per-component config resolves to defaultSampler.windowSize.
 */
struct CollectorConfig {
    std::string          namePrefix       = "";
    size_t               registryCapacity = 256;  // reserved unordered_map buckets
    bool                 enabled          = true;
    SamplerConfig        defaultSampler;
    AlertDispatcherConfig alertDispatcher;
};

/**
 * Config for MetricsReporter periodic + per-utterance output.
 *
 * intervalSeconds = 0 disables the periodic report. Group flags control
 * which sections appear in each report.
 */
struct ReporterConfig {
    int  intervalSeconds        = 10;
    bool enablePeriodicReport   = true;
    bool enableUtteranceSummary = true;
    bool enableProcessorGroup   = true;  // per-processor latency / queue rows
    bool enableONNXGroup        = true;  // vad / turn / encoder / decoder rows
    bool enableQualityGroup     = true;  // confidence, word count, TTFT, TTFA rows
    bool enableTransportGroup   = true;  // transport counter rows
    bool enableAgentStateGroup  = true;  // state transition count rows
    int  logLevel               = 2;     // spdlog::level::info = 2
};

//  Per-component configs 

/**
 * Base metrics config for any FrameProcessor.
 *
 * processingWindow = 0 and queueWindow = 0 means "use CollectorConfig::defaultSampler.windowSize".
 * enabled = false means registration is skipped entirely in initialize() - zero overhead.
 */
struct ProcessorMetricsConfig {
    bool   enabled           = true;
    size_t processingWindow  = 0;  // 0 = collector default
    size_t queueWindow       = 0;
};

/** Extends processor config with VAD-specific sampler sizes and alert threshold. */
struct VADMetricsConfig : ProcessorMetricsConfig {
    size_t inferenceWindow  = 0;
    size_t speechDurWindow  = 0;
    double inferenceAlertMs = 0.0;  // 0 = no alert threshold
};

/** Turn detection processor metrics config. */
struct TurnDetectionMetricsConfig : ProcessorMetricsConfig {
    size_t inferenceWindow  = 0;
    double inferenceAlertMs = 0.0;
};

/** Transcription processor metrics config - one window per provider stage. */
struct TranscriptionMetricsConfig : ProcessorMetricsConfig {
    size_t encoderWindow    = 0;
    size_t decoderWindow    = 0;
    size_t confidenceWindow = 0;
    size_t wordCountWindow  = 0;
};

/** LLM processor metrics config. ttftAlertMs > 0 registers a Gauge threshold. */
struct LLMMetricsConfig : ProcessorMetricsConfig {
    size_t ttftWindow   = 0;
    double ttftAlertMs  = 0.0;
};

/** TTS processor metrics config. */
struct TTSMetricsConfig : ProcessorMetricsConfig {
    size_t ttfaWindow   = 0;
    size_t chunkWindow  = 0;
    double ttfaAlertMs  = 0.0;
};

/**
 * Transport metrics config.
 *
 * apiRoundtripWindow is used only by LLMTransport.
 * jitterWindow is used only by LocalTransport.
 */
struct TransportMetricsConfig {
    bool        enabled             = true;
    std::string namePrefix          = "";  // overrides getName()-based prefix when non-empty
    size_t      apiRoundtripWindow  = 0;
    size_t      jitterWindow        = 0;
};

//  Exporter configs 

/** PrometheusExporter HTTP server config. Compiled in only when VASDK_METRICS_PROMETHEUS=ON. */
struct PrometheusConfig {
    std::string bindAddress = "0.0.0.0";
    int         port        = 9099;
    bool        includeHelp = true;   // emit # HELP lines
    bool        includeType = true;   // emit # TYPE lines
};

/** StatsDMetricsTransport UDP config. */
struct StatsDConfig {
    std::string host            = "127.0.0.1";
    uint16_t    port            = 8125;
    std::string prefix          = "";    // prepended to all StatsD metric names
    int         flushIntervalMs = 1000;
};

/** InfluxMetricsTransport HTTP config. */
struct InfluxConfig {
    std::string url             = "http://localhost:8086";
    std::string org             = "";
    std::string bucket          = "vasdk";
    std::string token           = "";    // Authorization: Token <token>
    int         batchSize       = 500;
    int         flushIntervalMs = 5000;
};

/** WebSocketMetricsTransport config. pushIntervalMs = 0 = push only on utterance events. */
struct WebSocketMetricsConfig {
    std::string bindAddress    = "0.0.0.0";
    uint16_t    port           = 9100;
    size_t      maxConnections = 8;
    int         pushIntervalMs = 1000;
};

//  Top-level config 

/**
 * Top-level metrics configuration passed to MetricsCollector.
 *
 * Load from JSON first with fromJson(), then apply CLI overrides on individual
 * fields. toJson() logs the active config at startup.
 */
struct MetricsConfig {
    CollectorConfig            collector;
    ReporterConfig             reporter;
    // Per-component - each processor/transport calls setMetricsConfig() with its sub-config.
    ProcessorMetricsConfig     defaultProcessor;
    VADMetricsConfig           vad;
    TurnDetectionMetricsConfig turnDetection;
    TranscriptionMetricsConfig transcription;
    LLMMetricsConfig           llm;
    TTSMetricsConfig           tts;
    TransportMetricsConfig     transport;
    // Exporter configs - only used when the corresponding CMake flag is ON.
    PrometheusConfig           prometheus;
    StatsDConfig               statsd;
    InfluxConfig               influx;
    WebSocketMetricsConfig     websocket;

#ifdef VASDK_HAS_JSON
    static MetricsConfig fromJson(const nlohmann::json& j);
    nlohmann::json toJson() const;
#endif
};

#ifdef VASDK_HAS_JSON
//  JSON helpers 

namespace detail {

// Sets `field` from json[key]; without the key, it keeps its default.
template <class Field>
void read(const nlohmann::json& json, const char* key, Field& field) {
    if (json.contains(key)) field = json[key].get<Field>();
}

// The same, but null keeps the default too: how the collector and reporter are read.
template <class Field>
void readUnlessNull(const nlohmann::json& json, const char* key, Field& field) {
    if (json.contains(key) && !json[key].is_null()) read(json, key, field);
}

inline void readConfig(const nlohmann::json& json, SamplerConfig& sampler) {
    read(json, "windowSize", sampler.windowSize);
    read(json, "quantiles", sampler.quantiles);
}

inline void readConfig(const nlohmann::json& json, AlertDispatcherConfig& dispatcher) {
    read(json, "queueCapacity", dispatcher.queueCapacity);
    read(json, "enabled", dispatcher.enabled);
}

inline void readConfig(const nlohmann::json& json, ReporterConfig& reporter) {
    readUnlessNull(json, "intervalSeconds", reporter.intervalSeconds);
    readUnlessNull(json, "enablePeriodicReport", reporter.enablePeriodicReport);
    readUnlessNull(json, "enableUtteranceSummary", reporter.enableUtteranceSummary);
    readUnlessNull(json, "enableProcessorGroup", reporter.enableProcessorGroup);
    readUnlessNull(json, "enableONNXGroup", reporter.enableONNXGroup);
    readUnlessNull(json, "enableQualityGroup", reporter.enableQualityGroup);
    readUnlessNull(json, "enableTransportGroup", reporter.enableTransportGroup);
    readUnlessNull(json, "enableAgentStateGroup", reporter.enableAgentStateGroup);
    readUnlessNull(json, "logLevel", reporter.logLevel);
}

inline void readConfig(const nlohmann::json& json, ProcessorMetricsConfig& processor) {
    read(json, "enabled", processor.enabled);
    read(json, "processingWindow", processor.processingWindow);
    read(json, "queueWindow", processor.queueWindow);
}

inline void readConfig(const nlohmann::json& json, VADMetricsConfig& vad) {
    readConfig(json, static_cast<ProcessorMetricsConfig&>(vad));
    read(json, "inferenceWindow", vad.inferenceWindow);
    read(json, "speechDurWindow", vad.speechDurWindow);
    read(json, "inferenceAlertMs", vad.inferenceAlertMs);
}

inline void readConfig(const nlohmann::json& json, TurnDetectionMetricsConfig& turnDetection) {
    readConfig(json, static_cast<ProcessorMetricsConfig&>(turnDetection));
    read(json, "inferenceWindow", turnDetection.inferenceWindow);
    read(json, "inferenceAlertMs", turnDetection.inferenceAlertMs);
}

inline void readConfig(const nlohmann::json& json, TranscriptionMetricsConfig& transcription) {
    readConfig(json, static_cast<ProcessorMetricsConfig&>(transcription));
    read(json, "encoderWindow", transcription.encoderWindow);
    read(json, "decoderWindow", transcription.decoderWindow);
    read(json, "confidenceWindow", transcription.confidenceWindow);
    read(json, "wordCountWindow", transcription.wordCountWindow);
}

inline void readConfig(const nlohmann::json& json, LLMMetricsConfig& llm) {
    readConfig(json, static_cast<ProcessorMetricsConfig&>(llm));
    read(json, "ttftWindow", llm.ttftWindow);
    read(json, "ttftAlertMs", llm.ttftAlertMs);
}

inline void readConfig(const nlohmann::json& json, TTSMetricsConfig& tts) {
    readConfig(json, static_cast<ProcessorMetricsConfig&>(tts));
    read(json, "ttfaWindow", tts.ttfaWindow);
    read(json, "chunkWindow", tts.chunkWindow);
    read(json, "ttfaAlertMs", tts.ttfaAlertMs);
}

inline void readConfig(const nlohmann::json& json, TransportMetricsConfig& transport) {
    read(json, "enabled", transport.enabled);
    read(json, "apiRoundtripWindow", transport.apiRoundtripWindow);
    read(json, "jitterWindow", transport.jitterWindow);
}

inline void readConfig(const nlohmann::json& json, PrometheusConfig& prometheus) {
    read(json, "bindAddress", prometheus.bindAddress);
    read(json, "port", prometheus.port);
    read(json, "includeHelp", prometheus.includeHelp);
    read(json, "includeType", prometheus.includeType);
}

inline void readConfig(const nlohmann::json& json, StatsDConfig& statsd) {
    read(json, "host", statsd.host);
    read(json, "port", statsd.port);
    read(json, "prefix", statsd.prefix);
    read(json, "flushIntervalMs", statsd.flushIntervalMs);
}

inline void readConfig(const nlohmann::json& json, InfluxConfig& influx) {
    read(json, "url", influx.url);
    read(json, "org", influx.org);
    read(json, "bucket", influx.bucket);
    read(json, "token", influx.token);
    read(json, "batchSize", influx.batchSize);
    read(json, "flushIntervalMs", influx.flushIntervalMs);
}

inline void readConfig(const nlohmann::json& json, WebSocketMetricsConfig& websocket) {
    read(json, "bindAddress", websocket.bindAddress);
    read(json, "port", websocket.port);
    read(json, "maxConnections", websocket.maxConnections);
    read(json, "pushIntervalMs", websocket.pushIntervalMs);
}

inline void readConfig(const nlohmann::json& json, CollectorConfig& collector);

// Reads the object json[name] into `config`; anything else there is ignored.
template <class Config>
void readSection(const nlohmann::json& json, const char* name, Config& config) {
    if (json.contains(name) && json[name].is_object()) readConfig(json[name], config);
}

inline void readConfig(const nlohmann::json& json, CollectorConfig& collector) {
    readUnlessNull(json, "namePrefix", collector.namePrefix);
    readUnlessNull(json, "registryCapacity", collector.registryCapacity);
    readUnlessNull(json, "enabled", collector.enabled);
    readSection(json, "defaultSampler", collector.defaultSampler);
    readSection(json, "alertDispatcher", collector.alertDispatcher);
}

} // namespace detail

inline MetricsConfig MetricsConfig::fromJson(const nlohmann::json& j)
{
    MetricsConfig config;
    detail::readSection(j, "collector", config.collector);
    detail::readSection(j, "reporter", config.reporter);
    detail::readSection(j, "defaultProcessor", config.defaultProcessor);
    detail::readSection(j, "vad", config.vad);
    detail::readSection(j, "turnDetection", config.turnDetection);
    detail::readSection(j, "transcription", config.transcription);
    detail::readSection(j, "llm", config.llm);
    detail::readSection(j, "tts", config.tts);
    detail::readSection(j, "transport", config.transport);
    detail::readSection(j, "prometheus", config.prometheus);
    detail::readSection(j, "statsd", config.statsd);
    detail::readSection(j, "influx", config.influx);
    detail::readSection(j, "websocket", config.websocket);
    return config;
}

inline nlohmann::json MetricsConfig::toJson() const
{
    nlohmann::json j;

    j["collector"] = {
        {"namePrefix",        collector.namePrefix},
        {"registryCapacity",  collector.registryCapacity},
        {"enabled",           collector.enabled},
        {"defaultSampler",    {
            {"windowSize", collector.defaultSampler.windowSize},
            {"quantiles",  collector.defaultSampler.quantiles}
        }},
        {"alertDispatcher",   {
            {"queueCapacity", collector.alertDispatcher.queueCapacity},
            {"enabled",       collector.alertDispatcher.enabled}
        }}
    };

    j["reporter"] = {
        {"intervalSeconds",        reporter.intervalSeconds},
        {"enablePeriodicReport",   reporter.enablePeriodicReport},
        {"enableUtteranceSummary", reporter.enableUtteranceSummary},
        {"enableProcessorGroup",   reporter.enableProcessorGroup},
        {"enableONNXGroup",        reporter.enableONNXGroup},
        {"enableQualityGroup",     reporter.enableQualityGroup},
        {"enableTransportGroup",   reporter.enableTransportGroup},
        {"enableAgentStateGroup",  reporter.enableAgentStateGroup},
        {"logLevel",               reporter.logLevel}
    };

    auto procJson = [](const ProcessorMetricsConfig& p) -> nlohmann::json {
        return {{"enabled", p.enabled}, {"processingWindow", p.processingWindow}, {"queueWindow", p.queueWindow}};
    };
    j["defaultProcessor"] = procJson(defaultProcessor);
    j["vad"] = nlohmann::json::object();
    j["vad"].update(procJson(vad));
    j["vad"]["inferenceWindow"]  = vad.inferenceWindow;
    j["vad"]["speechDurWindow"]  = vad.speechDurWindow;
    j["vad"]["inferenceAlertMs"] = vad.inferenceAlertMs;
    j["turnDetection"] = nlohmann::json::object();
    j["turnDetection"].update(procJson(turnDetection));
    j["turnDetection"]["inferenceWindow"]  = turnDetection.inferenceWindow;
    j["turnDetection"]["inferenceAlertMs"] = turnDetection.inferenceAlertMs;
    j["transcription"] = nlohmann::json::object();
    j["transcription"].update(procJson(transcription));
    j["transcription"]["encoderWindow"]    = transcription.encoderWindow;
    j["transcription"]["decoderWindow"]    = transcription.decoderWindow;
    j["transcription"]["confidenceWindow"] = transcription.confidenceWindow;
    j["transcription"]["wordCountWindow"]  = transcription.wordCountWindow;
    j["llm"] = nlohmann::json::object();
    j["llm"].update(procJson(llm));
    j["llm"]["ttftWindow"]   = llm.ttftWindow;
    j["llm"]["ttftAlertMs"]  = llm.ttftAlertMs;
    j["tts"] = nlohmann::json::object();
    j["tts"].update(procJson(tts));
    j["tts"]["ttfaWindow"]   = tts.ttfaWindow;
    j["tts"]["chunkWindow"]  = tts.chunkWindow;
    j["tts"]["ttfaAlertMs"]  = tts.ttfaAlertMs;
    j["transport"] = {
        {"enabled",            transport.enabled},
        {"apiRoundtripWindow", transport.apiRoundtripWindow},
        {"jitterWindow",       transport.jitterWindow}
    };
    j["prometheus"] = {
        {"bindAddress", prometheus.bindAddress},
        {"port",        prometheus.port},
        {"includeHelp", prometheus.includeHelp},
        {"includeType", prometheus.includeType}
    };
    j["statsd"] = {
        {"host",            statsd.host},
        {"port",            statsd.port},
        {"prefix",          statsd.prefix},
        {"flushIntervalMs", statsd.flushIntervalMs}
    };
    j["influx"] = {
        {"url",             influx.url},
        {"org",             influx.org},
        {"bucket",          influx.bucket},
        {"token",           influx.token},
        {"batchSize",       influx.batchSize},
        {"flushIntervalMs", influx.flushIntervalMs}
    };
    j["websocket"] = {
        {"bindAddress",    websocket.bindAddress},
        {"port",           websocket.port},
        {"maxConnections", websocket.maxConnections},
        {"pushIntervalMs", websocket.pushIntervalMs}
    };
    return j;
}
#endif // VASDK_HAS_JSON

} // namespace metrics
} // namespace va
