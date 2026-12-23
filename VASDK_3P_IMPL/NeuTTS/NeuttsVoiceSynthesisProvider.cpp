#include "NeuttsVoiceSynthesisProvider.hpp"

#include <neutts.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace va::thirdparty::tts {

namespace {

std::string lastError() {
    const char* error = neutts_last_error();
    return error && *error ? error : "unknown error";
}

} // namespace

NeuttsVoiceSynthesisProvider::NeuttsVoiceSynthesisProvider(NeuttsVoiceSynthesisOptions options)
    : QueuedVoiceSynthesisProvider("NeuTTS", Delivery::Thread), _options(std::move(options))
{
    if (_options.dataDir.empty()) _options.dataDir = VASDK_NEUTTS_DATA_DIR;
    setPreBufferedSamplesMS(std::max(0, _options.prebufferMs));
}

NeuttsVoiceSynthesisProvider::~NeuttsVoiceSynthesisProvider() {
    stopVoiceSynthesisProvider();
    for (auto& [name, voice] : _voices) neutts_voice_close(voice.handle);   // voices before their model
    neutts_model_close(_model);
}

bool NeuttsVoiceSynthesisProvider::loadEngine() {
    if (_model) return true;
    const std::filesystem::path folder(_options.modelDir);

    std::ifstream catalog(folder / "voices" / "voices.json");
    const auto voices = nlohmann::json::parse(catalog, nullptr, false);
    if (!voices.is_object() || voices.empty()) {
        spdlog::error("[NeuTTS] No voices: {} is missing or not a JSON object", (folder / "voices" / "voices.json").string());
        return false;
    }
    for (const auto& [name, entry] : voices.items())
        _voices[name] = Voice{entry.value("language", ""), entry.value("transcript", ""), nullptr};
    if (!_voices.count(_options.voice)) {
        spdlog::warn("[NeuTTS] Voice '{}' is not in voices.json; using '{}'", _options.voice, _voices.begin()->first);
        _options.voice = _voices.begin()->first;
    }

    neutts_options options = neutts_options_default();
    options.n_threads = _options.threads;
    options.data_dir  = _options.dataDir.c_str();
    options.telemetry = 0;
    const auto backbone = (folder / "neutts-backbone-q8_0.gguf").string();
    const auto decoder  = (folder / "neutts-decoder-q8_0.gguf").string();
    if (neutts_model_open(backbone.c_str(), decoder.c_str(), &options, &_model) != NEUTTS_OK) {
        spdlog::error("[NeuTTS] Can't open the model in {}: {}", _options.modelDir, lastError());
        _model = nullptr;
        return false;
    }
    // The default voice now, so a missing or broken one fails the start, not the first reply.
    if (!openVoice("")) return false;
    spdlog::info("[NeuTTS] {} loaded, voice {}", neutts_version(), _options.voice);
    return true;
}

NeuttsVoiceSynthesisProvider::Voice* NeuttsVoiceSynthesisProvider::openVoice(const std::string& name) {
    auto found = _voices.find(name.empty() ? _options.voice : name);
    if (found == _voices.end()) {
        spdlog::warn("[NeuTTS] Voice '{}' is not in voices.json; using '{}'", name, _options.voice);
        found = _voices.find(_options.voice);
    }
    Voice& voice = found->second;
    if (voice.handle) return &voice;
    const auto path = (std::filesystem::path(_options.modelDir) / "voices" / (found->first + ".mtv")).string();
    if (neutts_voice_open(_model, path.c_str(), voice.transcript.c_str(), voice.language.c_str(), &voice.handle) != NEUTTS_OK) {
        voice.handle = nullptr;
        reportError("can't open voice " + found->first + ": " + lastError());
        return nullptr;
    }
    return &voice;
}

void NeuttsVoiceSynthesisProvider::handOff(const float* samples, size_t count) {
    if (_resampler.passthrough()) {
        handoffAudio(std::vector<float>(samples, samples + count), _outputRate);
        return;
    }
    std::vector<float> resampled;
    _resampler.process(samples, count, resampled);
    handoffAudio(std::move(resampled), _outputRate);
}

bool NeuttsVoiceSynthesisProvider::synthesizeOne(const std::string& text) {
    Voice* voice = openVoice(style().voice);
    if (!voice) return false;
    const std::string& language = _options.language.empty() ? voice->language : _options.language;

    _resampler.reset(NEUTTS_SAMPLE_RATE, audioConfig().sampleRate);
    _outputRate = _resampler.passthrough() ? NEUTTS_SAMPLE_RATE : audioConfig().sampleRate;

    // On this thread, chunk by chunk; returning 0 stops the stream (a cancel).
    const auto onAudio = [](const float* samples, size_t count, void* user) -> int {
        auto* self = static_cast<NeuttsVoiceSynthesisProvider*>(user);
        if (self->cancelled()) return 0;
        self->handOff(samples, count);
        return self->cancelled() ? 0 : 1;
    };
    const neutts_status status = neutts_synthesize_stream(_model, voice->handle, text.c_str(), language.c_str(),
                                                          _options.seed, onAudio, this, nullptr);
    if (status != NEUTTS_OK && !cancelled()) {
        reportError(lastError());
        return false;
    }
    if (!cancelled()) {
        std::vector<float> tail;
        _resampler.flush(tail);
        handoffAudio(std::move(tail), _outputRate);
    }
    return finishHandoff();
}

} // namespace va::thirdparty::tts
