#pragma once

#include <VASDK/GenericTranscriptionProvider.h>
#include "vasdk_tinyasr_export.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct tinyasrpp_models;   // tinyasrpp.h stays out of this header
struct tinyasrpp_session;

namespace va::thirdparty::stt {

/** Settings of TinyAsrTranscriptionProvider; every field but the model folder has a default. */
struct TinyAsrOptions {
    /** Folder of packs (.tzf.gz, or .tzf unpacked), or the path of one. In a folder, the first pack by name whose file
     *  name lists the language is used: "fr-de.tzf.gz" for "fr". DownloadTinyAsrModel.cmake fills it. */
    std::string modelDir;
    /** The language spoken; there is no detection. A code the pack doesn't have falls back to its first part:
     *  "en-US" is "en". */
    std::string language = "en";
    /** Hypotheses kept by the full-context passes. 0: the library's default, 4. 1 is the fastest, and ignores keywords. */
    int beam = 0;
    /** CPU threads. */
    int threads = 1;
    /** Decodes the partials less often, for a slow device. */
    bool lowCpu = false;
    /** Names and jargon to favour, always; setContextHints() adds to them. */
    std::vector<std::string> keywords;
    /** How strongly keywords and hints are favoured. 0: the library's default, 1.3. */
    float keywordScore = 0.0f;
    /** Silence put before and after each utterance: without it, words said alone ("Stop.") are often missed. */
    int silencePaddingMs = 500;
    /** writeFullAudioData() only: when the library's pass for recordings hears nothing in audio up to this long, its
     *  slower live pass tries too; it hears words said alone ("Two.") that the first drops. 0: never. */
    int secondPassMaxAudioMs = 3000;
    /** Silence after the last audio that ends the utterance when no end of speech arrives. */
    int idleTimeoutMs = 550;
};

/**
 * @brief TinyAsrTranscriptionProvider
 * tinyasr's models (73 languages, in packs of 30 to 40 MB) run by tinyasrpp on the CPU. Live: partials while the user
 * speaks, and one final for each utterance, however many sentences it holds. In one call: writeFullAudioData().
 *
 * Audio must be 16 kHz mono. Each instance loads its own copy of the pack.
 *
 *   TinyAsrOptions options;
 *   options.modelDir = modelsDir + "/tinyasr";
 *   options.language = "fr";
 *   auto stt = std::make_shared<TinyAsrTranscriptionProvider>(options);
 */
class VASDK_TINYASR_EXPORT TinyAsrTranscriptionProvider : public va::audio::GenericTranscriptionProvider {
public:
    explicit TinyAsrTranscriptionProvider(TinyAsrOptions options);
    ~TinyAsrTranscriptionProvider() override;

    /// The pack `modelDir` holds for `language` (see TinyAsrOptions), empty when there's none. Reads file names only.
    static std::string packFor(const std::string& modelDir, const std::string& language);

    bool initializeTranscriptionProvider() override;
    void releaseTranscriptionProvider() override;

    bool startTranscriptionProvider() override;
    void stopTranscriptionProvider() override;
    bool isTranscriptionProviderRunning() const override;

    size_t writeAudioData(const uint8_t* data, size_t size) override;
    va::audio::TranscriptionResult writeFullAudioData(const uint8_t* data, size_t size) override;
    /// The final always follows, empty when there was nothing to transcribe.
    void commitEndOfSpeech() override;
    /// Drops the utterance in progress; one that was committed already still gets its final.
    void clearAudioBuffer() override;
    /// From the next utterance on.
    void setContextHints(const std::vector<std::string>& phrases) override;
    /// Its correct short answers score about 0.5, where other recognizers give 0.9 (docs/providers/tinyasr.md).
    float minInterruptConfidence() const override { return 0.2f; }

    void setTranscriptionResultListener(va::audio::TranscriptionResultListener* listener) override;
    va::audio::TranscriptionResultListener* getTranscriptionResultListener() const override;

    /// Before startTranscriptionProvider().
    void setAudioConfiguration(const va::audio::AudioConfig& config) override;
    va::audio::AudioConfig getAudioConfiguration() const override;

private:
    // Audio in the order it came, cut where an utterance ends or is dropped
    struct Segment {
        std::vector<float> samples;
        bool dropsPrevious = false;   // what came before it, in the same utterance, was cleared
        bool endsUtterance = false;
    };

    void inferenceLoop();
    bool acceptsAudioConfiguration() const;
    std::vector<float> silencePadding() const;
    tinyasrpp_session* newSession() const;   // nullptr after reporting why
    void appendAudioAsFloat(const uint8_t* data, size_t size, std::vector<float>& out) const;
    Segment& openSegment();   // the one new audio goes to; under _mutex
    std::vector<std::string> favouredPhrases() const;   // the keywords and the hints
    void reportError(const std::string& error) const;

    const TinyAsrOptions _options;
    std::string _language;   // the pack's code for _options.language
    std::shared_ptr<tinyasrpp_models> _models;
    va::audio::AudioConfig _audioConfig{16000, va::audio::AudioFormat::SHORT, 1};
    std::atomic<va::audio::TranscriptionResultListener*> _listener{nullptr};

    mutable std::mutex _mutex;   // guards the next five
    std::condition_variable _wake;
    std::deque<Segment> _segments;
    std::chrono::steady_clock::time_point _lastWriteTime;
    uint64_t _clearCount = 0;
    std::vector<std::string> _hints;

    std::atomic<bool> _running{false};
    std::thread _thread;
};

} // namespace va::thirdparty::stt
