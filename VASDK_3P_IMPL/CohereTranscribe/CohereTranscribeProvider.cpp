#include "CohereTranscribeProvider.h"

#include "LlamaCpp/LlamaBatch.h"

#include <VASDK/AudioSIMD.h>

#include <llama.h>
#include <mtmd-helper.h>
#include <mtmd.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string_view>
#include <utility>

namespace va::thirdparty::stt {

namespace {

using Clock = std::chrono::steady_clock;

constexpr int modelSampleRate = 16000;
constexpr const char* decoderFile = "cohere-transcribe-2.0-nano-Q8_0.gguf";
constexpr const char* encoderFile = "mmproj-cohere-transcribe-2.0-nano-Q8_0.gguf";
constexpr std::string_view languages[] = {"ar", "de", "el", "en", "es", "fr", "it", "ja", "ko", "nl", "pl", "pt", "vi", "zh"};
constexpr int audioRowLimit = 512;      // a stretch of audio is 35 s at most, and a row is 80 ms
constexpr int promptTokenLimit = 16;   // the start token and the task's five

// The noise Cohere's own feature extractor adds and mtmd leaves out: on digital silence the model invents words without it
constexpr float ditherAmplitude = 1e-5f;

struct ModelDeleter { void operator()(llama_model* model) const { llama_model_free(model); } };
struct ContextDeleter { void operator()(llama_context* context) const { llama_free(context); } };
struct EncoderDeleter { void operator()(mtmd_context* encoder) const { mtmd_free(encoder); } };
struct AudioDeleter { void operator()(mtmd_bitmap* audio) const { mtmd_bitmap_free(audio); } };
struct ChunksDeleter { void operator()(mtmd_input_chunks* chunks) const { mtmd_input_chunks_free(chunks); } };

std::string trimmed(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\n");
    return first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(" \t\n") - first + 1);
}

// llama.cpp and mtmd log every load to stderr and warn about every utterance; only their errors matter here.
void forwardErrors(ggml_log_level level, const char* text, void*) {
    if (level == GGML_LOG_LEVEL_ERROR) spdlog::error("[llama.cpp] {}", trimmed(text));
}

void addDither(std::vector<float>& audio) {
    uint32_t state = 1;   // the same noise each time, so the same audio gives the same text
    for (auto& sample : audio) {
        state = state * 1664525u + 1013904223u;
        sample += ditherAmplitude * (static_cast<float>(state) / 2147483648.0f - 1.0f);
    }
}

// How sure the model is of `token`, 0 to 1.
float probability(const float* logits, int vocabularySize, llama_token token) {
    double sum = 0;
    for (int i = 0; i < vocabularySize; ++i) sum += std::exp(static_cast<double>(logits[i] - logits[token]));
    return static_cast<float>(1.0 / sum);
}

double millisecondsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

} // namespace

struct CohereTranscribeProvider::Model {
    // Freed from the last to the first: the batch and the encoder before what they were made from
    std::unique_ptr<llama_model, ModelDeleter> decoder;
    std::unique_ptr<llama_context, ContextDeleter> context;
    std::unique_ptr<mtmd_context, EncoderDeleter> encoder;
    va::thirdparty::llm::LlamaBatch batch;
    // llama_backend_free is left out: another llama.cpp provider may still be using the backend.
};

CohereTranscribeProvider::CohereTranscribeProvider(CohereTranscribeOptions options) : _options(std::move(options)) {
    if (_options.language == "auto") _options.language.clear();
    _prompt = std::string(mtmd_default_marker()) + "<|startofcontext|><|startoftranscript|><|pnc|>"
            + (_options.transcriptMode == CohereTranscriptMode::CLEAN ? "<|clean|>" : "<|verbatim|>")
            + "<|" + (_options.language.empty() ? "unklang" : _options.language) + "|>";
}

CohereTranscribeProvider::~CohereTranscribeProvider() {
    stopTranscriptionProvider();
}

bool CohereTranscribeProvider::initializeTranscriptionProvider() {
    std::lock_guard<std::mutex> lock(_modelMutex);
    if (_model) return true;
    if (!_options.language.empty() && std::find(std::begin(languages), std::end(languages), _options.language) == std::end(languages)) {
        spdlog::error("[CohereTranscribe] language '{}' isn't one of ar, de, el, en, es, fr, it, ja, ko, nl, pl, pt, vi, zh", _options.language);
        return false;
    }
    const auto folder = std::filesystem::u8path(_options.modelDir);
    const std::string decoderPath = (folder / decoderFile).u8string(), encoderPath = (folder / encoderFile).u8string();
    std::error_code ignored;
    if (!std::filesystem::exists(folder / decoderFile, ignored) || !std::filesystem::exists(folder / encoderFile, ignored)) {
        spdlog::error("[CohereTranscribe] no {} and {} in '{}'", decoderFile, encoderFile, _options.modelDir);
        return false;
    }

    llama_log_set(forwardErrors, nullptr);
    mtmd_log_set(forwardErrors, nullptr);
    mtmd_helper_log_set(forwardErrors, nullptr);
    ggml_backend_load_all();
    llama_backend_init();

    auto model = std::make_unique<Model>();
    auto decoderParameters = llama_model_default_params();
    decoderParameters.n_gpu_layers = _options.gpuLayers;
    model->decoder.reset(llama_model_load_from_file(decoderPath.c_str(), decoderParameters));
    if (!model->decoder) {
        spdlog::error("[CohereTranscribe] can't load {}", decoderPath);
        return false;
    }

    const int threads = _options.threads > 0 ? _options.threads
                                             : std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 2, 2, 8);
    auto contextParameters = llama_context_default_params();
    // The encoder's output for a stretch of audio goes to the decoder in one batch, which can't be larger than the context
    contextParameters.n_ctx = static_cast<uint32_t>(std::max(audioRowLimit, _options.maxTokens + promptTokenLimit));
    contextParameters.n_threads = contextParameters.n_threads_batch = threads;
    contextParameters.n_batch = contextParameters.n_ubatch = audioRowLimit;
    model->context.reset(llama_init_from_model(model->decoder.get(), contextParameters));
    if (!model->context) {
        spdlog::error("[CohereTranscribe] can't create a context for {}", decoderPath);
        return false;
    }

    auto encoderParameters = mtmd_context_params_default();
    encoderParameters.use_gpu = _options.gpuLayers != 0;
    encoderParameters.n_threads = threads;
    encoderParameters.print_timings = false;
    model->encoder.reset(mtmd_init_from_file(encoderPath.c_str(), model->decoder.get(), encoderParameters));
    if (!model->encoder || mtmd_get_audio_sample_rate(model->encoder.get()) != modelSampleRate) {
        spdlog::error("[CohereTranscribe] can't load {}", encoderPath);
        return false;
    }
    model->batch.reset(llama_batch_ext_init(model->context.get()));
    _model = std::move(model);
    spdlog::info("[CohereTranscribe] {} loaded ({} threads, language {})", _options.modelDir, threads,
                 _options.language.empty() ? "detected" : _options.language);
    return true;
}

void CohereTranscribeProvider::releaseTranscriptionProvider() {
    stopTranscriptionProvider();
    std::lock_guard<std::mutex> lock(_modelMutex);
    _model.reset();
}

bool CohereTranscribeProvider::startTranscriptionProvider() {
    if (_running) return true;
    if (!_model) {
        spdlog::error("[CohereTranscribe] not initialized, cannot start");
        return false;
    }
    if (_audioConfig.sampleRate != modelSampleRate || _audioConfig.channels != 1)
        spdlog::warn("[CohereTranscribe] audio is {} Hz / {} ch; the model needs 16000 Hz mono", _audioConfig.sampleRate, _audioConfig.channels);
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _buffer.clear();
        _endOfSpeech = false;   // a commit that came while stopped
    }
    _running = true;
    _thread = std::thread(&CohereTranscribeProvider::inferenceLoop, this);
    return true;
}

void CohereTranscribeProvider::stopTranscriptionProvider() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _running = false;
    }
    _wake.notify_all();
    if (_thread.joinable()) _thread.join();
    std::lock_guard<std::mutex> lock(_mutex);
    _buffer.clear();
    _endOfSpeech = false;
}

bool CohereTranscribeProvider::isTranscriptionProviderRunning() const { return _running; }

size_t CohereTranscribeProvider::writeAudioData(const uint8_t* data, size_t size) {
    if (!_running || !data || size == 0) return 0;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        appendAudioAsFloat(data, size, _buffer);
        _lastWriteTime = Clock::now();
    }
    _wake.notify_one();
    return size;
}

va::audio::TranscriptionResult CohereTranscribeProvider::writeFullAudioData(const uint8_t* data, size_t size) {
    if (!data || size == 0) return {};
    std::vector<float> audio;
    appendAudioAsFloat(data, size, audio);
    return transcribe(std::move(audio));
}

void CohereTranscribeProvider::commitEndOfSpeech() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _endOfSpeech = true;
    }
    _wake.notify_one();
}

void CohereTranscribeProvider::clearAudioBuffer() {
    std::lock_guard<std::mutex> lock(_mutex);
    _buffer.clear();
    _endOfSpeech = false;
    ++_clearCount;
}

void CohereTranscribeProvider::setTranscriptionResultListener(va::audio::TranscriptionResultListener* listener) { _listener = listener; }
va::audio::TranscriptionResultListener* CohereTranscribeProvider::getTranscriptionResultListener() const { return _listener; }
void CohereTranscribeProvider::setAudioConfiguration(const va::audio::AudioConfig& config) { _audioConfig = config; }
va::audio::AudioConfig CohereTranscribeProvider::getAudioConfiguration() const { return _audioConfig; }
void CohereTranscribeProvider::setTimingObserver(va::metrics::TimingObserverInterface* observer) { _timingObserver = observer; }

void CohereTranscribeProvider::appendAudioAsFloat(const uint8_t* data, size_t size, std::vector<float>& out) const {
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

va::audio::TranscriptionResult CohereTranscribeProvider::transcribe(std::vector<float> audio) {
    va::audio::TranscriptionResult result;
    if (audio.size() < static_cast<size_t>(std::max(1, _options.minAudioMs)) * modelSampleRate / 1000) return result;

    std::lock_guard<std::mutex> lock(_modelMutex);
    auto failed = [&](const std::string& what) {
        spdlog::error("[CohereTranscribe] {}", what);
        if (auto* listener = _listener.load()) listener->onTranscriptionError("Cohere Transcribe: " + what);
        return va::audio::TranscriptionResult{};
    };
    if (!_model) return failed("not initialized");

    addDither(audio);
    const std::unique_ptr<mtmd_bitmap, AudioDeleter> bitmap(mtmd_bitmap_init_from_audio(audio.size(), audio.data()));
    const std::unique_ptr<mtmd_input_chunks, ChunksDeleter> chunks(mtmd_input_chunks_init());
    // add_special: the decoder's start token goes before the prompt
    const mtmd_input_text prompt{_prompt.c_str(), _prompt.size(), true, true};
    const mtmd_bitmap* bitmaps[] = {bitmap.get()};
    if (mtmd_tokenize(_model->encoder.get(), chunks.get(), &prompt, bitmaps, 1) != 0) return failed("can't prepare the audio");

    llama_context* context = _model->context.get();
    const llama_vocab* vocabulary = llama_model_get_vocab(_model->decoder.get());
    const int vocabularySize = llama_vocab_n_tokens(vocabulary);
    const auto batchSize = static_cast<int32_t>(llama_n_batch(context));
    const size_t chunkCount = mtmd_input_chunks_size(chunks.get());
    std::string text;
    double encoderMs = 0, decoderMs = 0, probabilitySum = 0;
    int tokenCount = 0;

    // The decoder attends to one stretch of audio at a time: each is encoded, then prompted and decoded on its own.
    for (size_t i = 0; i < chunkCount; ++i) {
        const auto* stretch = mtmd_input_chunks_get(chunks.get(), i);
        if (mtmd_input_chunk_get_type(stretch) != MTMD_INPUT_CHUNK_TYPE_AUDIO) continue;
        if (mtmd_input_chunk_get_n_tokens(stretch) > llama_n_ubatch(context)) return failed("too much audio at once");   // mtmd would abort
        llama_memory_clear(llama_get_memory(context), true);
        llama_pos position = 0;
        const auto encodeStart = Clock::now();
        if (mtmd_helper_eval_chunk_single(_model->encoder.get(), context, stretch, position, 0, batchSize, false, &position) != 0)
            return failed("the encoder failed");
        llama_synchronize(context);
        encoderMs += millisecondsSince(encodeStart);

        const auto decodeStart = Clock::now();
        for (size_t j = 0; j < chunkCount; ++j) {
            const auto* words = mtmd_input_chunks_get(chunks.get(), j);
            if (mtmd_input_chunk_get_type(words) != MTMD_INPUT_CHUNK_TYPE_TEXT) continue;
            if (mtmd_helper_eval_chunk_single(_model->encoder.get(), context, words, position, 0, batchSize, true, &position) != 0)
                return failed("the decoder refused its prompt");
        }
        for (int count = 0; count < _options.maxTokens; ++count) {
            const float* logits = llama_get_logits_ith(context, -1);
            const auto token = static_cast<llama_token>(std::max_element(logits, logits + vocabularySize) - logits);
            if (llama_vocab_is_eog(vocabulary, token)) break;
            char piece[256];
            const int length = llama_token_to_piece(vocabulary, token, piece, sizeof(piece), 0, false);
            if (length > 0) text.append(piece, static_cast<size_t>(length));
            probabilitySum += probability(logits, vocabularySize, token);
            ++tokenCount;
            if (!va::thirdparty::llm::decodeTokens(context, _model->batch.get(), &token, 1, position++, true))
                return failed("the decoder failed");
        }
        decoderMs += millisecondsSince(decodeStart);
    }

    if (auto* observer = _timingObserver.load()) {
        observer->onTiming("encoder", encoderMs);
        observer->onTiming("decoder", decoderMs);
    }
    result.text = trimmed(text);
    if (result.text.empty()) return result;   // silence and steady noise
    result.confidence = static_cast<float>(probabilitySum / tokenCount);
    result.endTimeMs = static_cast<int64_t>(audio.size()) * 1000 / modelSampleRate;
    if (!_options.language.empty()) result.languageTags.push_back({_options.language, 0.0f});   // as told, not measured
    return result;
}

void CohereTranscribeProvider::inferenceLoop() {
    const auto idleTimeout = std::chrono::milliseconds(_options.idleTimeoutMs);
    const auto partialInterval = std::chrono::milliseconds(_options.partialIntervalMs);
    auto lastPartialTime = Clock::now();
    // The last transcription of this utterance and the audio it covered
    std::optional<va::audio::TranscriptionResult> last;
    size_t lastSamples = 0;
    uint64_t clearCount = 0;

    while (true) {
        std::vector<float> audio;
        bool isFinal = false;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            _wake.wait(lock, [&] { return !_running || _endOfSpeech || !_buffer.empty(); });
            if (!_endOfSpeech)
                _wake.wait_until(lock, std::min(_lastWriteTime + idleTimeout, lastPartialTime + partialInterval),
                                 [&] { return !_running || _endOfSpeech; });
            if (!_running) return;
            if (clearCount != _clearCount) {
                clearCount = _clearCount;
                last.reset();
                lastSamples = 0;
            }
            const auto now = Clock::now();
            isFinal = _endOfSpeech || (!_buffer.empty() && now - _lastWriteTime >= idleTimeout);
            if (isFinal) {
                audio = std::exchange(_buffer, {});
                _endOfSpeech = false;
            } else if (now - lastPartialTime < partialInterval) {
                continue;
            } else if (_buffer.size() < lastSamples + _options.minNewSamplesForPartial) {
                lastPartialTime = now;   // look again after another interval
                continue;
            } else {
                audio = _buffer;
            }
        }

        const size_t samples = audio.size();
        if (!isFinal || !last || samples >= lastSamples + _options.minNewSamplesForFinal) {
            last = transcribe(std::move(audio));
            lastSamples = samples;
        }
        lastPartialTime = Clock::now();

        if (isFinal) {
            const auto result = *std::exchange(last, std::nullopt);
            lastSamples = 0;
            if (auto* listener = _listener.load(); listener && _running) listener->onFinalTranscription(result);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (!_running || clearCount != _clearCount || last->text.empty()) continue;
        }
        if (auto* listener = _listener.load()) listener->onPartialTranscription(*last);
    }
}

} // namespace va::thirdparty::stt
