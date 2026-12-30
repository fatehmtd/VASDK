#include "TinyAsrTranscriptionProvider.h"

#include <VASDK/AudioSIMD.h>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <tinyasrpp.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <sstream>
#include <utility>

namespace va::thirdparty::stt {

namespace {

using Clock = std::chrono::steady_clock;
using va::audio::TranscriptionResult;

constexpr int modelSampleRate = 16000;
constexpr size_t errorCapacity = 256;

struct SessionDeleter {
    void operator()(tinyasrpp_session* session) const { tinyasrpp_session_free(session); }
};
struct FileDeleter {
    void operator()(tinyasrpp_file* file) const { tinyasrpp_file_free(file); }
};
using Session = std::unique_ptr<tinyasrpp_session, SessionDeleter>;
using File = std::unique_ptr<tinyasrpp_file, FileDeleter>;

// "en-US" -> "en", "sr_latn" -> "sr"
std::string baseLanguage(const std::string& language) { return language.substr(0, language.find_first_of("-_")); }

std::vector<const char*> pointers(const std::vector<std::string>& texts) {
    std::vector<const char*> out;
    out.reserve(texts.size());
    for (const auto& text : texts) out.push_back(text.c_str());
    return out;
}

// An utterance's words so far, from the library's JSON (tinyasrpp.h)
class Transcript {
public:
    // A session's events; whether the words changed. Throws nlohmann::json::exception.
    bool addEvents(const char* events) {
        bool changed = false;
        for (const auto& event : nlohmann::json::parse(events)) {
            const auto type = event.value("type", std::string());
            if (type == "commit") {
                _open.clear();   // they are in the commit, or in the partial that follows it
                append(event.at("words"), _committed);
            } else if (type == "partial") {
                _open.clear();
                append(event.at("open"), _open);
                append(event.at("tail"), _open);
            } else {
                continue;
            }
            changed = true;
        }
        return changed;
    }

    // A recording's next piece. Throws nlohmann::json::exception.
    void addWords(const char* words) { append(nlohmann::json::parse(words), _committed); }

    bool empty() const { return _committed.empty() && _open.empty(); }

    // Times count from the utterance's first audio, `paddingMs` after the library's zero
    TranscriptionResult result(const std::string& language, int64_t paddingMs) const {
        TranscriptionResult result;
        float confidenceSum = 0.0f;
        for (const auto* words : {&_committed, &_open})
            for (const auto& [word, joined] : *words) {
                if (!joined && !result.text.empty()) result.text += ' ';
                result.text += word.text;
                confidenceSum += word.confidence;
                result.words.push_back(word);
                result.words.back().startTimeMs = std::max<int64_t>(0, word.startTimeMs - paddingMs);
                result.words.back().endTimeMs = std::max<int64_t>(0, word.endTimeMs - paddingMs);
            }
        if (result.words.empty()) return result;
        result.confidence = confidenceSum / static_cast<float>(result.words.size());
        result.startTimeMs = result.words.front().startTimeMs;
        result.endTimeMs = result.words.back().endTimeMs;
        result.languageTags.push_back({language, 0.0f});   // as told, not measured
        return result;
    }

private:
    struct RecognizedWord {
        TranscriptionResult::Word word;
        bool joined = false;   // written without a space before it (Chinese, Korean, Khmer)
    };

    static void append(const nlohmann::json& words, std::vector<RecognizedWord>& out) {
        const auto milliseconds = [](double seconds) { return static_cast<int64_t>(std::llround(seconds * 1000.0)); };
        for (const auto& entry : words) {
            RecognizedWord recognized;
            recognized.word.text = entry.at("text").get<std::string>();
            recognized.word.startTimeMs = milliseconds(entry.value("start", 0.0));
            recognized.word.endTimeMs = milliseconds(entry.value("end", 0.0));
            recognized.word.confidence = entry.value("confidence", 0.0f);
            recognized.joined = entry.value("join", false);
            out.push_back(std::move(recognized));
        }
    }

    std::vector<RecognizedWord> _committed, _open;
};

} // namespace

TinyAsrTranscriptionProvider::TinyAsrTranscriptionProvider(TinyAsrOptions options) : _options(std::move(options)) {}

TinyAsrTranscriptionProvider::~TinyAsrTranscriptionProvider() { stopTranscriptionProvider(); }

std::string TinyAsrTranscriptionProvider::packFor(const std::string& modelDir, const std::string& language) {
    const auto path = std::filesystem::u8path(modelDir);
    std::error_code error;
    if (std::filesystem::is_regular_file(path, error)) return modelDir;
    std::string first;
    for (std::filesystem::directory_iterator entry(path, error), end; !error && entry != end; entry.increment(error)) {
        std::filesystem::path name = entry->path().filename();
        if (name.extension() == ".gz") name = name.stem();
        if (name.extension() != ".tzf") continue;
        std::istringstream languages(name.stem().u8string());
        for (std::string code; std::getline(languages, code, '-');) {
            if (code != baseLanguage(language)) continue;
            const std::string pack = entry->path().u8string();
            if (first.empty() || pack < first) first = pack;
        }
    }
    return first;
}

bool TinyAsrTranscriptionProvider::initializeTranscriptionProvider() {
    if (_models) return true;
    const std::string pack = packFor(_options.modelDir, _options.language);
    if (pack.empty()) {
        spdlog::error("[TinyAsr] no pack for language '{}' in '{}': `vasdk models list` shows those there are",
                      _options.language, _options.modelDir);
        return false;
    }
    char error[errorCapacity] = "";
    std::shared_ptr<tinyasrpp_models> models(tinyasrpp_load_file(pack.c_str(), error, sizeof(error)), tinyasrpp_free);
    if (!models) {
        spdlog::error("[TinyAsr] can't load {}: {}", pack, error);
        return false;
    }
    tinyasrpp_set_threads(models.get(), static_cast<uint32_t>(std::max(1, _options.threads)));

    _language.clear();
    for (const auto& code : {_options.language, baseLanguage(_options.language)}) {
        if (!Session(tinyasrpp_session_new(models.get(), code.c_str(), nullptr, 0, 0, error, sizeof(error)))) continue;
        _language = code;
        break;
    }
    if (_language.empty()) {
        spdlog::error("[TinyAsr] {} can't recognize '{}': {}", pack, _options.language, error);
        return false;
    }
    _models = std::move(models);
    spdlog::info("[TinyAsr] loaded {} for '{}'", pack, _language);
    return true;
}

void TinyAsrTranscriptionProvider::releaseTranscriptionProvider() {
    stopTranscriptionProvider();   // its session uses the models
    _models.reset();
}

bool TinyAsrTranscriptionProvider::acceptsAudioConfiguration() const {
    if (_audioConfig.sampleRate == modelSampleRate && _audioConfig.channels == 1 &&
        _audioConfig.format != va::audio::AudioFormat::UNKNOWN) return true;
    spdlog::error("[TinyAsr] audio is {} Hz / {} ch; the model needs 16000 Hz mono", _audioConfig.sampleRate, _audioConfig.channels);
    return false;
}

bool TinyAsrTranscriptionProvider::startTranscriptionProvider() {
    if (_running) return true;
    if (!_models) {
        spdlog::error("[TinyAsr] not initialized, cannot start");
        return false;
    }
    if (!acceptsAudioConfiguration()) return false;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _segments.clear();   // a commit that came while stopped
        _running = true;
    }
    _thread = std::thread(&TinyAsrTranscriptionProvider::inferenceLoop, this);
    return true;
}

void TinyAsrTranscriptionProvider::stopTranscriptionProvider() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _running = false;
    }
    _wake.notify_all();
    if (_thread.joinable()) _thread.join();
}

bool TinyAsrTranscriptionProvider::isTranscriptionProviderRunning() const { return _running; }

TinyAsrTranscriptionProvider::Segment& TinyAsrTranscriptionProvider::openSegment() {
    if (_segments.empty() || _segments.back().endsUtterance) _segments.emplace_back();
    return _segments.back();
}

size_t TinyAsrTranscriptionProvider::writeAudioData(const uint8_t* data, size_t size) {
    if (!_running || !data || size == 0) return 0;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        appendAudioAsFloat(data, size, openSegment().samples);
        _lastWriteTime = Clock::now();
    }
    _wake.notify_one();
    return size;
}

void TinyAsrTranscriptionProvider::commitEndOfSpeech() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        openSegment().endsUtterance = true;
    }
    _wake.notify_one();
}

void TinyAsrTranscriptionProvider::clearAudioBuffer() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        Segment& segment = openSegment();
        segment.samples.clear();
        segment.dropsPrevious = true;
        ++_clearCount;
    }
    _wake.notify_one();
}

void TinyAsrTranscriptionProvider::setContextHints(const std::vector<std::string>& phrases) {
    std::lock_guard<std::mutex> lock(_mutex);
    _hints = phrases;
}

std::vector<std::string> TinyAsrTranscriptionProvider::favouredPhrases() const {
    std::vector<std::string> phrases = _options.keywords;
    std::lock_guard<std::mutex> lock(_mutex);
    for (const auto& hint : _hints)
        if (std::find(phrases.begin(), phrases.end(), hint) == phrases.end()) phrases.push_back(hint);
    return phrases;
}

void TinyAsrTranscriptionProvider::setTranscriptionResultListener(va::audio::TranscriptionResultListener* listener) { _listener = listener; }

va::audio::TranscriptionResultListener* TinyAsrTranscriptionProvider::getTranscriptionResultListener() const { return _listener; }

void TinyAsrTranscriptionProvider::setAudioConfiguration(const va::audio::AudioConfig& config) { _audioConfig = config; }

va::audio::AudioConfig TinyAsrTranscriptionProvider::getAudioConfiguration() const { return _audioConfig; }

void TinyAsrTranscriptionProvider::reportError(const std::string& error) const {
    spdlog::error("[TinyAsr] {}", error);
    if (auto* listener = _listener.load()) listener->onTranscriptionError("TinyAsr: " + error);
}

void TinyAsrTranscriptionProvider::appendAudioAsFloat(const uint8_t* data, size_t size, std::vector<float>& out) const {
    if (_audioConfig.format == va::audio::AudioFormat::UNKNOWN) return;
    const size_t count = size / _audioConfig.getSampleSizeInBytes();
    const size_t start = out.size();
    out.resize(start + count);
    float* to = out.data() + start;
    switch (_audioConfig.format) {
    case va::audio::AudioFormat::SHORT: AudioSIMD::convertInt16ToFloat(reinterpret_cast<const int16_t*>(data), to, count); break;
    case va::audio::AudioFormat::INT:   AudioSIMD::convertInt32ToFloat(reinterpret_cast<const int32_t*>(data), to, count); break;
    case va::audio::AudioFormat::BYTE:  AudioSIMD::convertByteToFloat(data, to, count); break;
    case va::audio::AudioFormat::FLOAT: std::copy_n(reinterpret_cast<const float*>(data), count, to); break;
    case va::audio::AudioFormat::UNKNOWN: break;
    }
}

std::vector<float> TinyAsrTranscriptionProvider::silencePadding() const {
    return std::vector<float>(static_cast<size_t>(std::max(0, _options.silencePaddingMs)) * modelSampleRate / 1000, 0.0f);
}

tinyasrpp_session* TinyAsrTranscriptionProvider::newSession() const {
    char error[errorCapacity] = "";
    auto* session = tinyasrpp_session_new(_models.get(), _language.c_str(), nullptr, static_cast<uint32_t>(std::max(0, _options.beam)),
                                          _options.lowCpu, error, sizeof(error));
    if (!session) {
        reportError(error);
        return nullptr;
    }
    const auto phrases = favouredPhrases();
    tinyasrpp_session_set_phrases(session, pointers(phrases).data(), phrases.size(), _options.keywordScore);
    return session;
}

TranscriptionResult TinyAsrTranscriptionProvider::writeFullAudioData(const uint8_t* data, size_t size) {
    if (!_models) {
        spdlog::error("[TinyAsr] not initialized");
        return {};
    }
    if (!data || size == 0 || !acceptsAudioConfiguration()) return {};
    const std::vector<float> padding = silencePadding();
    std::vector<float> audio = padding;
    appendAudioAsFloat(data, size, audio);
    const size_t samples = audio.size() - padding.size();
    audio.insert(audio.end(), padding.begin(), padding.end());

    char error[errorCapacity] = "";
    const File file(tinyasrpp_file_new(_models.get(), _language.c_str(), static_cast<uint32_t>(std::max(0, _options.beam)), error, sizeof(error)));
    if (!file) {
        reportError(error);
        return {};
    }
    const auto phrases = favouredPhrases();
    tinyasrpp_file_set_phrases(file.get(), pointers(phrases).data(), phrases.size(), _options.keywordScore);
    tinyasrpp_file_push(file.get(), audio.data(), audio.size(), 1);
    tinyasrpp_file_finish(file.get(), 1);
    Transcript transcript;
    try {
        while (const char* words = tinyasrpp_file_next(file.get())) transcript.addWords(words);
        if (transcript.empty() && samples * 1000 <= static_cast<size_t>(std::max(0, _options.secondPassMaxAudioMs)) * modelSampleRate) {
            if (const Session session(newSession()); session) {
                transcript.addEvents(tinyasrpp_session_push(session.get(), audio.data(), audio.size(), 1));
                transcript.addEvents(tinyasrpp_session_finish(session.get(), 1));
            }
        }
    } catch (const nlohmann::json::exception& exception) {
        reportError(exception.what());
    }
    return transcript.result(_language, _options.silencePaddingMs);
}

void TinyAsrTranscriptionProvider::inferenceLoop() {
    const auto idleTimeout = std::chrono::milliseconds(_options.idleTimeoutMs);
    const std::vector<float> padding = silencePadding();
    Session session;   // the utterance in progress, from its first audio
    Transcript transcript;

    while (true) {
        Segment segment;
        uint64_t clearCount = 0;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            const auto ready = [&] { return !_running || !_segments.empty(); };
            if (!session) _wake.wait(lock, ready);
            else if (!_wake.wait_until(lock, _lastWriteTime + idleTimeout, ready)) segment.endsUtterance = true;
            if (!_running) return;
            if (!_segments.empty()) {
                segment = std::move(_segments.front());
                _segments.pop_front();
            }
            clearCount = _clearCount;
        }

        if (segment.dropsPrevious) {
            session.reset();
            transcript = Transcript();
        }
        bool changed = false;
        try {
            if (!segment.samples.empty() && !session) {
                session.reset(newSession());
                segment.samples.insert(segment.samples.begin(), padding.begin(), padding.end());
            }
            // The VAD has cut the audio already: all of it is speech
            if (!segment.samples.empty() && session)
                changed = transcript.addEvents(tinyasrpp_session_push(session.get(), segment.samples.data(), segment.samples.size(), 1));
            if (segment.endsUtterance && session) {
                if (!padding.empty()) transcript.addEvents(tinyasrpp_session_push(session.get(), padding.data(), padding.size(), 1));
                transcript.addEvents(tinyasrpp_session_finish(session.get(), 1));
            }
        } catch (const nlohmann::json::exception& exception) {
            reportError(exception.what());
        }

        if (segment.endsUtterance) {
            session.reset();
            const auto result = std::exchange(transcript, Transcript()).result(_language, _options.silencePaddingMs);
            if (auto* listener = _listener.load(); listener && _running) listener->onFinalTranscription(result);
            continue;
        }
        if (!changed) continue;
        const auto result = transcript.result(_language, _options.silencePaddingMs);
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (!_running || clearCount != _clearCount || result.text.empty()) continue;
        }
        if (auto* listener = _listener.load()) listener->onPartialTranscription(result);
    }
}

} // namespace va::thirdparty::stt
