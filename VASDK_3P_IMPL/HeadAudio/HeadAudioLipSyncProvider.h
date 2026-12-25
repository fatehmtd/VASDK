#pragma once
#include <VASDK/LipSyncProvider.h>

#include <memory>

namespace va::thirdparty::lipsync {

/** @brief Settings of HeadAudioLipSyncProvider; the defaults are the original's. */
struct HeadAudioOptions {
    float silenceSensitivity = 1.2f;  ///< above 1, a sound near silence counts as silence sooner
    float gateOpenDb = -40.0f;        ///< the mouth may move once the speech is louder than this
    float gateCloseDb = -50.0f;       ///< and closes when it falls under this
    int minimumHoldMs = 120;          ///< a shape stays at least this long, so the mouth doesn't flutter
    int rampMs = 100;                 ///< how long a shape takes to come or go
    float strength = 1.0f;            ///< scales every shape: 1 opens the mouth to 0.65, closes lips to 0.75
};

/**
 * @brief Mouth shapes from audio with HeadAudio's method and its English model (Mika Suominen, MIT):
 * MFCCs of each 32 ms, the nearest of 39 sounds, a vote over the last six, an eased ramp.
 *
 * No model file and no inference library: the 14 KB model is compiled in. Any sample rate; trained
 * on English, so other languages' sounds fall to the nearest English one.
 */
class HeadAudioLipSyncProvider : public va::audio::LipSyncProvider {
public:
    explicit HeadAudioLipSyncProvider(HeadAudioOptions options = {});
    ~HeadAudioLipSyncProvider() override;

    std::string getName() const override { return "HeadAudio"; }
    bool initialize(const va::audio::AudioConfig& audioConfig) override;
    std::vector<va::audio::VisemeWeights> process(const float* samples, size_t numSamples) override;
    int frameStepMs() const override;
    int latencyMs() const override;
    void reset() override;

private:
    struct State;
    std::unique_ptr<State> _state;
};

} // namespace va::thirdparty::lipsync
