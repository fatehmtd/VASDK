#include "NeuttsVoiceSynthesisProvider.hpp"
#include "NeuttsTextSplitter.hpp"

#include <VASDK/WavFile.h>

#include <neutts.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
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
    if (_options.dataDir.empty()) {
        std::error_code error;   // not there on a phone, or once installed elsewhere
        _options.dataDir = std::filesystem::exists(VASDK_NEUTTS_DATA_DIR, error) ? VASDK_NEUTTS_DATA_DIR : _options.modelDir;
    }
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
        _voices[name] = Voice{entry.value("language", ""), entry.value("transcript", ""), nullptr,
                              (folder / "voices" / (name + ".mtv")).string()};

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
    if (!_options.cloneAudio.empty()) {
        const std::string cloned = makeClonedVoice();
        if (cloned.empty()) return false;
        _options.voice = cloned;
    } else if (!_voices.count(_options.voice)) {
        spdlog::warn("[NeuTTS] Voice '{}' is not in voices.json; using '{}'", _options.voice, _voices.begin()->first);
        _options.voice = _voices.begin()->first;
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
    if (neutts_voice_open(_model, voice.path.c_str(), voice.transcript.c_str(), voice.language.c_str(), &voice.handle) != NEUTTS_OK) {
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

std::string NeuttsVoiceSynthesisProvider::makeClonedVoice() {
    namespace fs = std::filesystem;
    const fs::path recording(_options.cloneAudio);
    if (_options.cloneTranscript.empty()) {
        spdlog::error("[NeuTTS] clone_audio needs clone_transcript: every word said in {}", recording.string());
        return {};
    }
    const std::string language = _options.language.empty() ? "en" : _options.language;
    const fs::path    voiceFile(recording.string() + ".mtv");
    std::error_code   error;
    const bool made = fs::exists(voiceFile, error) && fs::exists(recording, error) &&
                      fs::last_write_time(voiceFile, error) >= fs::last_write_time(recording, error);
    if (!made) {
        va::audio::WavAudio audio;
        std::string         reason;
        if (!va::audio::readWav(recording.string(), audio, &reason)) {
            spdlog::error("[NeuTTS] Can't read the recording {}: {}", recording.string(), reason);
            return {};
        }
        std::vector<float> mono(audio.frames(), 0.0f);
        for (size_t frame = 0; frame < mono.size(); ++frame) {
            for (int channel = 0; channel < audio.channels; ++channel)
                mono[frame] += audio.samples[frame * audio.channels + channel];
            mono[frame] /= static_cast<float>(audio.channels);
        }
        const fs::path encoder = fs::path(_options.modelDir) / "neutts-voice-encoder-q8_0.gguf";
        if (!fs::exists(encoder, error)) {
            spdlog::error("[NeuTTS] Making a voice needs {} (-DVASDK_DOWNLOAD_NEUTTS_CLONING=ON)", encoder.string());
            return {};
        }
        uint32_t warnings = 0;
        if (neutts_voice_create_ex(_model, encoder.string().c_str(), mono.data(), mono.size(), audio.sampleRate,
                                   _options.cloneTranscript.c_str(), language.c_str(), voiceFile.string().c_str(),
                                   &warnings) != NEUTTS_OK) {
            spdlog::error("[NeuTTS] Can't make a voice from {}: {}", recording.string(), lastError());
            return {};
        }
        if (warnings & NEUTTS_VOICE_WARN_SHORT) spdlog::warn("[NeuTTS] {}: under 3 s of speech, the voice is less like them", recording.string());
        if (warnings & NEUTTS_VOICE_WARN_LONG) spdlog::warn("[NeuTTS] {}: over 15 s of speech, every reply is slower", recording.string());
        if (warnings & NEUTTS_VOICE_WARN_EDGE_NOISE) spdlog::warn("[NeuTTS] {}: maybe a sound before the first word or after the last", recording.string());
        spdlog::info("[NeuTTS] Made voice {} from {}", voiceFile.string(), recording.string());
    }
    const std::string name = recording.stem().string();
    _voices[name] = Voice{language, _options.cloneTranscript, nullptr, voiceFile.string()};
    return name;
}

bool NeuttsVoiceSynthesisProvider::synthesizeOne(const std::string& text) {
    Voice* voice = openVoice(style().voice);
    if (!voice) return false;
    const std::string& language = _options.language.empty() ? voice->language : _options.language;

    _resampler.reset(NEUTTS_SAMPLE_RATE, audioConfig().sampleRate);
    _outputRate = _resampler.passthrough() ? NEUTTS_SAMPLE_RATE : audioConfig().sampleRate;
    const float speed = style().speed;
    _paced = speed > 0 && std::abs(speed - 1.0f) >= 0.01f;

    // On this thread, chunk by chunk; returning 0 stops the stream (a cancel).
    const auto onAudio = [](const float* samples, size_t count, void* user) -> int {
        auto* self = static_cast<NeuttsVoiceSynthesisProvider*>(user);
        if (self->cancelled()) return 0;
        if (self->_paced) self->_pacedSamples.insert(self->_pacedSamples.end(), samples, samples + count);
        else self->handOff(samples, count);
        return self->cancelled() ? 0 : 1;
    };
    for (const std::string& piece : neutts::splitText(text)) {   // one call speaks at most 30 s
        _pacedSamples.clear();
        const neutts_status status = neutts_synthesize_stream(_model, voice->handle, piece.c_str(), language.c_str(),
                                                              _options.seed, onAudio, this, nullptr);
        if (cancelled()) break;
        // Text with nothing this voice's language can say (Japanese to an English voice) is skipped, not a
        // failure: an error would make the engine drop the voice for the rest of the session.
        // shortcut: libneutts has no code of its own for this, only the message; match a new one if it changes.
        if (status == NEUTTS_ERR_INVALID_ARG && lastError() == "nothing to say in the text") {
            spdlog::warn("[NeuTTS] Nothing voice {} can say ({}) in: {}", voice->path, language, piece);
            continue;
        }
        if (status != NEUTTS_OK) {
            reportError(lastError());
            return false;
        }
        if (_paced) {
            const auto stretched = va::audio::timeStretch(_pacedSamples.data(), _pacedSamples.size(), NEUTTS_SAMPLE_RATE, speed);
            handOff(stretched.data(), stretched.size());
        }
    }
    if (!cancelled()) {
        std::vector<float> tail;
        _resampler.flush(tail);
        handoffAudio(std::move(tail), _outputRate);
    }
    return finishHandoff();
}

} // namespace va::thirdparty::tts
