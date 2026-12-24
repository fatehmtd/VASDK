#ifndef NEUTTS_VOICE_SYNTHESIS_PROVIDER_HPP
#define NEUTTS_VOICE_SYNTHESIS_PROVIDER_HPP

#include <VASDK/QueuedVoiceSynthesisProvider.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

// libneutts's handles (neutts.h), kept out of this header.
struct neutts_model;
struct neutts_voice;

namespace va::thirdparty::tts {

/** Settings of NeuttsVoiceSynthesisProvider; every field has a default. */
struct NeuttsVoiceSynthesisOptions {
    /** Folder with neutts-backbone-q8_0.gguf, neutts-decoder-q8_0.gguf and voices/ (voices.json and
     *  one <name>.mtv per voice), as VASDK_3P_IMPL/cmake/DownloadNeuttsModels.cmake fetches it. */
    std::string modelDir;
    /** The text front-end's data (neutts-data); empty: the folder this build of libneutts made, or
     *  modelDir where that folder doesn't exist (Android, an installed app). The model download has the
     *  word lists; Chinese also needs zh_g2p.bin from neutts-data there. */
    std::string dataDir;
    /** A voice in voices/voices.json: amelia, oscar (English), lena, jonas, felix (German), lucia,
     *  carmen, diego (Spanish), camille, chloe, louis (French), giulia, marco (Italian), minji,
     *  junho (Korean), rafael, beatriz (Portuguese), wei, mei, hao (Chinese), haruka, kenji
     *  (Japanese). An unknown one falls back to the first voice, with a warning. */
    std::string voice = "amelia";
    /** ISO 639-1 code of the text (en, en-GB, fr, de, es, pt, it, ko, zh, ja); empty: the voice's own. */
    std::string language;
    /** Threads libneutts runs on; 0: its default for this device. */
    int threads = 0;
    /** The same seed gives the same audio for the same text and voice. */
    uint64_t seed = 0;
    /** Audio made before playback starts, against generation jitter on slow CPUs; 0 streams at once
     *  (QueuedVoiceSynthesisProvider::setPreBufferedSamplesMS). */
    int prebufferMs = 250;
    /** A WAV recording to make the default voice from (voice cloning): one person, little noise, 3 to
     *  20 s of speech (5 to 8 s sound most like them). The voice is written beside it as
     *  <recording>.mtv on first use and reused after; making it needs neutts-voice-encoder-q8_0.gguf
     *  in modelDir (-DVASDK_DOWNLOAD_NEUTTS_CLONING=ON). Its name is the file's stem, its language
     *  `language` (empty: en). Empty: the stock `voice`. Only clone a voice you have the right to use. */
    std::string cloneAudio;
    /** Every word said in cloneAudio. Required with it. */
    std::string cloneTranscript;
};

/**
 * @brief Voice synthesis provider backed by NeuTTS Mini 1 (Neuphonic): a 37M-parameter GGUF model
 *        on its own ggml runtime (libneutts), 24 kHz, nine languages, 22 stock voices.
 *
 * A QueuedVoiceSynthesisProvider: the base class queues the texts, cancels and delivers the audio;
 * this class opens the model and streams one text through neutts_synthesize_stream(), resampling
 * each chunk to the pipeline's rate. A cancel stops the stream at its next chunk. libneutts spells
 * numbers, dates and symbols out itself. One call speaks at most 30 s, so a text longer than
 * about 20 s of speech is cut (neutts::splitText) and said one piece after another.
 *
 * A reply part in another voice (say { voice }) uses that voice for its text only. A part at
 * another pace (say { speed }) is made whole, then stretched to it at the same pitch
 * (va::audio::timeStretch): its first audio comes once the part is made, not as it streams.
 */
class NeuttsVoiceSynthesisProvider : public va::audio::QueuedVoiceSynthesisProvider {
public:
    explicit NeuttsVoiceSynthesisProvider(NeuttsVoiceSynthesisOptions options);
    ~NeuttsVoiceSynthesisProvider() override;

    NeuttsVoiceSynthesisProvider(const NeuttsVoiceSynthesisProvider&)            = delete;
    NeuttsVoiceSynthesisProvider& operator=(const NeuttsVoiceSynthesisProvider&) = delete;

private:
    struct Voice {
        std::string   language;
        std::string   transcript;              // of the recording the .mtv was made from
        neutts_voice* handle = nullptr;        // opened on first use
        std::string   path;                    // its .mtv file
    };

    NeuttsVoiceSynthesisOptions  _options;
    neutts_model*                _model = nullptr;
    std::map<std::string, Voice> _voices;      // voices.json; the worker thread's once loaded

    /// Joins the streamed chunks without edge artifacts. The worker thread's only.
    va::audio::StreamResampler _resampler;
    int                        _outputRate = 0;
    /// A part at another pace: its audio is gathered here, then stretched. The worker thread's only.
    bool               _paced = false;
    std::vector<float> _pacedSamples;

    bool loadEngine() override;
    bool synthesizeOne(const std::string& text) override;

    /// The voice by name, opened; the default voice when the name is empty. nullptr after reportError().
    Voice* openVoice(const std::string& name);
    /// The cloneAudio voice: its .mtv, made from the recording if there's none newer. Its name, or empty after an error.
    std::string makeClonedVoice();
    void   handOff(const float* samples, size_t count);
};

} // namespace va::thirdparty::tts

#endif // NEUTTS_VOICE_SYNTHESIS_PROVIDER_HPP
