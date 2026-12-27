#pragma once

#include <VASDK/GenericTranscriptionProvider.h>
#include <VASDK/metrics/MetricsCollector.h>
#include "vasdk_cohere_transcribe_export.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace va::thirdparty::stt {

/** What the transcript keeps of how the user said it. */
enum class CohereTranscriptMode {
    VERBATIM,   ///< every word, hesitations and repetitions included
    CLEAN       ///< without "um", repeated words and false starts
};

/** Settings of CohereTranscribeProvider; every field but the model folder has a default. */
struct CohereTranscribeOptions {
    /** Folder holding cohere-transcribe-2.0-nano-Q8_0.gguf (decoder) and mmproj-cohere-transcribe-2.0-nano-Q8_0.gguf
     *  (audio encoder). DownloadCohereTranscribeModel.cmake fills it. */
    std::string modelDir;
    /** "ar", "de", "el", "en", "es", "fr", "it", "ja", "ko", "nl", "pl", "pt", "vi" or "zh"; empty or "auto" detects it
     *  in each utterance. Set it when it is known: detection errs more on short utterances. */
    std::string language;
    /** Every word as said, or a tidied transcript. */
    CohereTranscriptMode transcriptMode = CohereTranscriptMode::VERBATIM;
    /** CPU threads. 0: the machine's, less two, from 2 to 8. */
    int threads = 0;
    /** Layers run on the GPU when the build has a GPU backend; 0: everything on the CPU. */
    int gpuLayers = 99;
    /** Silence after the last audio that ends the utterance when no end of speech arrives. */
    int idleTimeoutMs = 550;
    /** Shortest time between two partial results; each one transcribes the whole utterance so far. */
    int partialIntervalMs = 400;
    /** New audio needed before another partial, in samples (4000: 250 ms). */
    size_t minNewSamplesForPartial = 4000;
    /** Below this much new audio since the last partial, that partial is the final result, in samples (1600: 100 ms). */
    size_t minNewSamplesForFinal = 1600;
    /** Audio shorter than this gives an empty result: the model invents words for a click. */
    int minAudioMs = 200;
    /** Longest text for one stretch of audio (30 to 35 s), in tokens; stops a decoder that repeats itself. */
    int maxTokens = 400;
};

/**
 * @brief CohereTranscribeProvider
 * Cohere Transcribe 2.0 Nano, a local recognizer for 14 languages, run by llama.cpp and its mtmd library from
 * two GGUF files (473 MB). Transcribes a whole utterance at a time: partials re-run it on the audio so far, and the
 * final runs it once more at the end of speech. Audio over 30 s is cut at quiet points, and the texts are joined.
 *
 * It gives no word timings, takes no context hints, and doesn't say which language it detected.
 *
 * Audio must be 16 kHz mono. Each instance holds its own copy of the model (about 750 MB of memory).
 *
 *   CohereTranscribeOptions options;
 *   options.modelDir = modelsDir + "/cohere_transcribe";
 *   options.language = "en";
 *   auto stt = std::make_shared<CohereTranscribeProvider>(options);
 */
class VASDK_COHERE_TRANSCRIBE_EXPORT CohereTranscribeProvider : public va::audio::GenericTranscriptionProvider {
public:
    explicit CohereTranscribeProvider(CohereTranscribeOptions options);
    ~CohereTranscribeProvider() override;

    bool initializeTranscriptionProvider() override;
    void releaseTranscriptionProvider() override;

    bool startTranscriptionProvider() override;
    void stopTranscriptionProvider() override;
    bool isTranscriptionProviderRunning() const override;

    size_t writeAudioData(const uint8_t* data, size_t size) override;
    va::audio::TranscriptionResult writeFullAudioData(const uint8_t* data, size_t size) override;
    /// The final always follows, empty when there was nothing to transcribe.
    void commitEndOfSpeech() override;
    /// Drops the audio so far and the partial being made from it; a final already under way still comes.
    void clearAudioBuffer() override;

    void setTranscriptionResultListener(va::audio::TranscriptionResultListener* listener) override;
    va::audio::TranscriptionResultListener* getTranscriptionResultListener() const override;

    /// Before startTranscriptionProvider().
    void setAudioConfiguration(const va::audio::AudioConfig& config) override;
    va::audio::AudioConfig getAudioConfiguration() const override;

    /// Reports "encoder" and "decoder" times, once per utterance or partial.
    void setTimingObserver(va::metrics::TimingObserverInterface* observer) override;

private:
    struct Model;

    void inferenceLoop();
    void appendAudioAsFloat(const uint8_t* data, size_t size, std::vector<float>& out) const;
    va::audio::TranscriptionResult transcribe(std::vector<float> audio);

    CohereTranscribeOptions _options;   // fixed after construction
    std::string _prompt;                // the media marker and the task's tokens
    std::unique_ptr<Model> _model;
    std::mutex _modelMutex;             // one transcription at a time

    std::atomic<va::audio::TranscriptionResultListener*> _listener{nullptr};
    std::atomic<va::metrics::TimingObserverInterface*> _timingObserver{nullptr};
    va::audio::AudioConfig _audioConfig{};
    std::atomic<bool> _running{false};
    std::thread _thread;

    // Under _mutex
    std::mutex _mutex;
    std::condition_variable _wake;
    std::vector<float> _buffer;         // the utterance so far
    std::chrono::steady_clock::time_point _lastWriteTime;
    bool _endOfSpeech = false;
    uint64_t _clearCount = 0;           // a partial begun before the last clear is dropped
};

} // namespace va::thirdparty::stt
