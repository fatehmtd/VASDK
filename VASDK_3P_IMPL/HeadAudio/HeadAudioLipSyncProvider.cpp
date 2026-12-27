#include "HeadAudioLipSyncProvider.h"
#include "HeadAudioModel.h"

#include <VASDK/QueuedVoiceSynthesisProvider.h>   // StreamResampler

#include <pffft/pffft.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace va::thirdparty::lipsync {

using va::audio::visemeCount;
using va::audio::Viseme;
using va::audio::VisemeWeights;

namespace {

constexpr double pi = 3.14159265358979323846;
constexpr int modelSampleRate = 16000;
constexpr size_t windowSamples = 512, hopSamples = 256, spectrumBins = windowSamples / 2;
constexpr int stepMilliseconds = 16;       // hopSamples at modelSampleRate
constexpr int voteLatencyMs = 42;   // measured with latencyMs() (vasdk_provider_eval lipsync, timing_offset)
constexpr size_t melBands = 40, coefficients = 12, voteCount = 6;
constexpr float preEmphasis = 0.97f;

// The original's ids for the visemes: a tied vote goes to the later one.
constexpr std::array<Viseme, visemeCount> voteOrder = {
    Viseme::AA, Viseme::E, Viseme::I, Viseme::O, Viseme::U, Viseme::PP, Viseme::SS, Viseme::TH,
    Viseme::DD, Viseme::FF, Viseme::KK, Viseme::NN, Viseme::RR, Viseme::CH, Viseme::Silence};

struct FftSetupDeleter {
    void operator()(PFFFT_Setup* setup) const { pffft_destroy_setup(setup); }
};
struct AlignedDeleter {
    void operator()(float* buffer) const { pffft_aligned_free(buffer); }
};

// 0 to 1 along a sigmoid.
double ease(double position) {
    const auto base = [](double t) { return 1.0 / (1.0 + std::exp(-5.0 * t)) - 0.5; };
    return 0.5 / base(1.0) * base(2.0 * std::clamp(position, 0.0, 1.0) - 1.0) + 0.5;
}

} // namespace

struct HeadAudioLipSyncProvider::State {
    explicit State(HeadAudioOptions given)
        : options(given), setup(pffft_new_setup(static_cast<int>(windowSamples), PFFFT_REAL)),
          spectrum(static_cast<float*>(pffft_aligned_malloc(windowSamples * sizeof(float)))) {
        for (size_t i = 0; i < windowSamples; ++i) window[i] = static_cast<float>(0.54 - 0.46 * std::cos(2.0 * pi * i / (windowSamples - 1)));

        const auto mel = [](double hz) { return 2595.0 * std::log10(1.0 + hz / 700.0); };
        const double low = mel(30.0), high = mel(7800.0);
        std::array<int, melBands + 2> bin{};
        for (size_t i = 0; i < bin.size(); ++i) {
            const double hz = 700.0 * (std::pow(10.0, (low + (high - low) / (melBands + 1) * i) / 2595.0) - 1.0);
            bin[i] = static_cast<int>(hz / modelSampleRate * windowSamples);
        }
        for (size_t band = 0; band < melBands; ++band) {
            const int left = bin[band], centre = bin[band + 1], right = bin[band + 2];
            for (int k = left; k < centre; ++k) filters[band][k] = static_cast<float>(k - left) / (centre - left);
            for (int k = centre; k < right; ++k) filters[band][k] = static_cast<float>(right - k) / (right - centre);
        }
        for (size_t i = 0; i < coefficients; ++i) {
            const double lifter = 1.0 + 11.0 * std::sin(pi * (i + 1) / 22.0);
            for (size_t band = 0; band < melBands; ++band) {
                cosines[i][band] = static_cast<float>(lifter * std::sqrt(2.0 / melBands) * std::cos(pi * (i + 1) * (band + 0.5) / melBands));
            }
        }
        reset();
    }

    void reset() {
        resampler.reset(inputRate, modelSampleRate);
        lastSample = 0.0f;
        pending.clear();
        gateOpen = false;
        votes.fill(Viseme::Silence);
        nextVote = 0;
        active = Viseme::Silence;
        heldMs = options.minimumHoldMs;
        ramp.fill(0.0);
    }

    // The sound the window is nearest to, voted over the last few; Silence while the gate is shut.
    Viseme hear(const float* samples) {
        for (size_t i = 0; i < windowSamples; ++i) spectrum.get()[i] = samples[i] * window[i];
        pffft_transform_ordered(setup.get(), spectrum.get(), spectrum.get(), nullptr, PFFFT_FORWARD);
        // Ordered: [DC, Nyquist, re1, im1, ...]; Nyquist isn't used.
        std::array<float, spectrumBins> power{};
        double total = 0.0;
        for (size_t k = 0; k < spectrumBins; ++k) {
            const float real = spectrum.get()[2 * k], imaginary = k == 0 ? 0.0f : spectrum.get()[2 * k + 1];
            power[k] = (real * real + imaginary * imaginary) / windowSamples;
            total += power[k];
        }
        const double level = 10.0 * std::log10(total + 1e-10);
        gateOpen = gateOpen ? level >= options.gateCloseDb : level > options.gateOpenDb;
        if (!gateOpen) return Viseme::Silence;

        std::array<double, melBands> energies{};
        for (size_t band = 0; band < melBands; ++band) {
            double sum = 0.0;
            for (size_t k = 0; k < spectrumBins; ++k) sum += static_cast<double>(power[k]) * filters[band][k];
            energies[band] = std::log10(sum + 1e-10);
        }
        std::array<double, coefficients> features{};
        for (size_t i = 0; i < coefficients; ++i) {
            double sum = 0.0;
            for (size_t band = 0; band < melBands; ++band) sum += cosines[i][band] * energies[band];
            features[i] = std::tanh(sum);
        }

        votes[nextVote] = nearest(features);
        nextVote = (nextVote + 1) % voteCount;
        Viseme winner = Viseme::Silence;
        std::ptrdiff_t most = 0;
        for (const Viseme viseme : voteOrder) {
            const auto count = std::count(votes.begin(), votes.end(), viseme);
            if (count >= most) {
                most = count;
                winner = viseme;
            }
        }
        return winner;
    }

    // By Mahalanobis distance.
    Viseme nearest(const std::array<double, coefficients>& features) const {
        double least = std::numeric_limits<double>::infinity();
        Viseme viseme = Viseme::Silence;
        for (const HeadAudioSound& sound : headAudioModel) {
            std::array<double, coefficients> difference{};
            for (size_t i = 0; i < coefficients; ++i) difference[i] = features[i] - sound.mean[i];
            double distance = 0.0;
            const float* covariance = sound.inverseCovariance;
            for (size_t i = 0; i < coefficients; ++i) {
                for (size_t j = 0; j < i; ++j) distance += 2.0 * *covariance++ * difference[i] * difference[j];
                distance += *covariance++ * difference[i] * difference[i];
            }
            if (sound.viseme == Viseme::Silence) distance /= options.silenceSensitivity;
            if (distance <= least) {
                least = distance;
                viseme = sound.viseme;
            }
        }
        return viseme;
    }

    // One step of the mouth towards what is heard.
    VisemeWeights move(Viseme heard) {
        if (heard == Viseme::Silence) {
            active = heard;
            heldMs = options.minimumHoldMs;   // the next sound shows at once
        } else {
            if (heard != active && heldMs >= options.minimumHoldMs) {
                active = heard;
                heldMs = 0;
            }
            heldMs += stepMilliseconds;
        }
        const double step = static_cast<double>(stepMilliseconds) / std::max(options.rampMs, 1);
        VisemeWeights weights{};
        float moving = 0.0f;
        for (size_t i = 1; i < visemeCount; ++i) {
            const auto viseme = static_cast<Viseme>(i);
            ramp[i] = viseme == active ? ramp[i] + step : ramp[i] - step;
            if (ramp[i] > 0.99) ramp[i] = 1.0;
            if (ramp[i] < 0.01) ramp[i] = 0.0;
            if (ramp[i] == 0.0) continue;
            const double most = viseme == Viseme::PP || viseme == Viseme::FF ? 0.75 : 0.65;
            weights[i] = static_cast<float>(std::clamp(options.strength * most * ease(ramp[i]), 0.0, 1.0));
            moving += weights[i];
        }
        weights[static_cast<size_t>(Viseme::Silence)] = std::max(0.0f, 1.0f - moving);
        return weights;
    }

    const HeadAudioOptions options;
    int inputRate = modelSampleRate;

    std::unique_ptr<PFFFT_Setup, FftSetupDeleter> setup;
    std::unique_ptr<float, AlignedDeleter> spectrum;
    std::array<float, windowSamples> window{};
    std::array<std::array<float, spectrumBins>, melBands> filters{};
    std::array<std::array<double, melBands>, coefficients> cosines{};   // the DCT, liftered

    va::audio::StreamResampler resampler;
    float lastSample = 0.0f;
    std::vector<float> pending;   // 16 kHz samples not yet out of the window
    bool gateOpen = false;
    std::array<Viseme, voteCount> votes{};
    size_t nextVote = 0;
    Viseme active = Viseme::Silence;
    int heldMs = 0;
    std::array<double, visemeCount> ramp{};
};

HeadAudioLipSyncProvider::HeadAudioLipSyncProvider(HeadAudioOptions options) : _state(std::make_unique<State>(options)) {}
HeadAudioLipSyncProvider::~HeadAudioLipSyncProvider() = default;

bool HeadAudioLipSyncProvider::initialize(const va::audio::AudioConfig& audioConfig) {
    if (audioConfig.sampleRate <= 0) {
        spdlog::error("[HeadAudio] sample rate {}", audioConfig.sampleRate);
        return false;
    }
    _state->inputRate = audioConfig.sampleRate;
    _state->reset();
    return true;
}

int HeadAudioLipSyncProvider::frameStepMs() const { return stepMilliseconds; }
int HeadAudioLipSyncProvider::latencyMs() const {   // half the ramp, and the hold only when sounds change faster: measured, 140 by default
    return voteLatencyMs + _state->options.rampMs / 2 + _state->options.minimumHoldMs * 2 / 5;
}
void HeadAudioLipSyncProvider::reset() { _state->reset(); }

std::vector<VisemeWeights> HeadAudioLipSyncProvider::process(const float* samples, size_t numSamples) {
    State& state = *_state;
    if (state.pending.empty()) state.pending.assign(windowSamples - hopSamples, 0.0f);   // the first window begins in silence

    const size_t before = state.pending.size();
    state.resampler.process(samples, numSamples, state.pending);
    for (size_t i = before; i < state.pending.size(); ++i) {
        const float sample = state.pending[i];
        state.pending[i] -= preEmphasis * state.lastSample;
        state.lastSample = sample;
    }

    std::vector<VisemeWeights> shapes;
    size_t at = 0;
    for (; at + windowSamples <= state.pending.size(); at += hopSamples) shapes.push_back(state.move(state.hear(state.pending.data() + at)));
    state.pending.erase(state.pending.begin(), state.pending.begin() + static_cast<std::ptrdiff_t>(at));
    return shapes;
}

} // namespace va::thirdparty::lipsync
