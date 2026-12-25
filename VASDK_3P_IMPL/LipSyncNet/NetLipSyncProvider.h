#pragma once
#include <VASDK/LipSyncProvider.h>

#include <memory>
#include <string>

namespace va::thirdparty::lipsync {

/** Settings of NetLipSyncProvider; every field but the model path has a default. */
struct LipSyncNetOptions {
    std::string modelPath;   ///< lipsync_net.onnx, written by tools/lipsync-training/train.py
    int threads = 1;         ///< of ONNX Runtime; one is far faster than speech
};

/**
 * @brief Mouth shapes from audio with VASDK's own small neural net, for any language: 64 thousand
 * weights, trained on English, Mandarin and Japanese speech, recorded and synthesized.
 *
 * It knows sounds, not letters or words, so the voice and the script don't matter. Any sample rate;
 * the same shapes whatever the size of the pieces it is given.
 */
class NetLipSyncProvider : public va::audio::LipSyncProvider {
public:
    explicit NetLipSyncProvider(LipSyncNetOptions options = {});
    ~NetLipSyncProvider() override;

    std::string getName() const override { return "LipSyncNet"; }
    bool initialize(const va::audio::AudioConfig& audioConfig) override;
    /** Throws Ort::Exception if the model fails to run. */
    std::vector<va::audio::VisemeWeights> process(const float* samples, size_t numSamples) override;
    int frameStepMs() const override;
    int latencyMs() const override;   ///< how far ahead the net listens; the model file says
    void reset() override;

private:
    struct State;
    const LipSyncNetOptions _options;
    std::unique_ptr<State> _state;   // from initialize()
};

} // namespace va::thirdparty::lipsync
