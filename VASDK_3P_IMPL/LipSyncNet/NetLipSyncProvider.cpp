#include "NetLipSyncProvider.h"

#include <VASDK/QueuedVoiceSynthesisProvider.h>   // StreamResampler

#include <onnxruntime_cxx_api.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace va::thirdparty::lipsync {

using va::audio::visemeCount;
using va::audio::VisemeWeights;

namespace {

constexpr int modelSampleRate = 16000;
constexpr float quiet = 0.001f;   // -60 dBFS

} // namespace

struct NetLipSyncProvider::State {
    State(const LipSyncNetOptions& options, int rate) : inputRate(rate) {
        Ort::SessionOptions sessionOptions;
        sessionOptions.SetInterOpNumThreads(1);
        sessionOptions.SetIntraOpNumThreads(std::max(options.threads, 1));
        sessionOptions.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        session = Ort::Session(env, std::filesystem::u8path(options.modelPath).c_str(), sessionOptions);
        const auto metadata = session.GetModelMetadata();
        const auto number = [&](const char* key) {   // train.py's export writes them
            const auto value = metadata.LookupCustomMetadataMapAllocated(key, Ort::AllocatorWithDefaultOptions());
            const int found = value ? std::stoi(value.get()) : 0;
            if (found <= 0) throw std::runtime_error(std::string("not a lip sync net: no ") + key);
            return found;
        };
        context = static_cast<size_t>(number("context_samples"));
        step = static_cast<size_t>(number("step_samples"));
        lookAheadMs = number("look_ahead_ms");
        if (context < step) throw std::runtime_error("not a lip sync net: context_samples is under step_samples");
        reset();
    }

    void reset() {
        resampler.reset(inputRate, modelSampleRate);
        heard.assign(context - step, 0.0f);   // a reply begins after silence
    }

    const int inputRate;
    size_t context = 0;   // samples behind each shape
    size_t step = 0;      // new samples for each
    int lookAheadMs = 0;

    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "LipSyncNet"};
    Ort::Session session{nullptr};
    va::audio::StreamResampler resampler;
    std::vector<float> heard;   // at 16 kHz: the next shape's context, and what isn't a whole step yet
};

NetLipSyncProvider::NetLipSyncProvider(LipSyncNetOptions options) : _options(std::move(options)) {}
NetLipSyncProvider::~NetLipSyncProvider() = default;

bool NetLipSyncProvider::initialize(const va::audio::AudioConfig& audioConfig) {
    if (audioConfig.sampleRate <= 0) {
        spdlog::error("[LipSyncNet] sample rate {}", audioConfig.sampleRate);
        return false;
    }
    try {
        _state = std::make_unique<State>(_options, audioConfig.sampleRate);
    } catch (const std::exception& e) {
        spdlog::error("[LipSyncNet] can't load '{}': {}", _options.modelPath, e.what());
        return false;
    }
    return true;
}

int NetLipSyncProvider::frameStepMs() const { return _state ? static_cast<int>(_state->step * 1000 / modelSampleRate) : 20; }
int NetLipSyncProvider::latencyMs() const { return _state ? _state->lookAheadMs : 0; }
void NetLipSyncProvider::reset() {
    if (_state) _state->reset();
}

std::vector<VisemeWeights> NetLipSyncProvider::process(const float* samples, size_t numSamples) {
    if (!_state) return {};
    State& state = *_state;
    state.resampler.process(samples, numSamples, state.heard);
    if (state.heard.size() < state.context) return {};

    const size_t count = (state.heard.size() - state.context) / state.step + 1;
    const std::array<int64_t, 2> shape{1, static_cast<int64_t>(state.context + (count - 1) * state.step)};
    const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    const auto audio = Ort::Value::CreateTensor<float>(memory, state.heard.data(), static_cast<size_t>(shape[1]), shape.data(), shape.size());
    constexpr const char* inputName = "audio";
    constexpr const char* outputName = "weights";
    const auto outputs = state.session.Run(Ort::RunOptions{nullptr}, &inputName, &audio, 1, &outputName, 1);
    if (outputs[0].GetTensorTypeAndShapeInfo().GetElementCount() != count * visemeCount) throw std::runtime_error("LipSyncNet: the model gives other shapes");

    std::vector<VisemeWeights> shapes(count);
    const float* weights = outputs[0].GetTensorData<float>();
    for (auto& mouth : shapes) {
        std::copy_n(weights, visemeCount, mouth.begin());
        weights += visemeCount;
    }
    // After a voice that stops dead the net goes on with its last sound for up to 0.4 s: where it is quiet for
    // the look-ahead before a shape and after it, the mouth is closed. The gap inside a "p" or a "t" is shorter.
    const size_t around = 2 * static_cast<size_t>(state.lookAheadMs * modelSampleRate / 1000) + state.step;
    for (size_t i = 0; i < count; ++i) {
        const auto end = state.heard.begin() + static_cast<std::ptrdiff_t>(state.context + i * state.step);
        if (std::any_of(end - static_cast<std::ptrdiff_t>(std::min(around, state.context)), end, [](float sample) { return std::fabs(sample) > quiet; })) continue;
        shapes[i].fill(0.0f);
        shapes[i][static_cast<size_t>(va::audio::Viseme::Silence)] = 1.0f;
    }
    state.heard.erase(state.heard.begin(), state.heard.begin() + static_cast<std::ptrdiff_t>(count * state.step));
    return shapes;
}

} // namespace va::thirdparty::lipsync
