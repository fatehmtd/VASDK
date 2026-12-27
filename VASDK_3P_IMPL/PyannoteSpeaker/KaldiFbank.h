#ifndef PYANNOTE_KALDI_FBANK_H
#define PYANNOTE_KALDI_FBANK_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <vector>
#include <pffft/pffft.h>

namespace va {
    namespace thirdparty::speaker {

        /**
         * @brief Log-mel filterbank matching torchaudio.compliance.kaldi.fbank as called by
         *        pyannote's WeSpeaker ResNet34 front end: 16 kHz, 80 bins, 25 ms / 10 ms frames,
         *        hamming window, dither 0, pre-emphasis 0.97, DC removal, snip_edges, 512-point FFT (pffft).
         *
         * Input samples are expected in int16 range (pyannote scales waveforms by 1 << 15).
         */
        class KaldiFbank {
            public:
            static constexpr int modelSampleRate  = 16000;
            static constexpr int frameLength = 400;
            static constexpr int frameShift  = 160;
            static constexpr int fftSize     = 512;
            static constexpr int numBins     = 80;

            KaldiFbank()
            {
                const double pi = 3.14159265358979323846;
                _window.resize(frameLength);
                for (int i = 0; i < frameLength; ++i) {
                    _window[i] = 0.54 - 0.46 * std::cos(2.0 * pi * i / (frameLength - 1));
                }

                _fftSetup.reset(pffft_new_setup(fftSize, PFFFT_REAL));

                // Triangular filters in the mel domain over the non-Nyquist bins (Kaldi get_mel_banks).
                auto mel = [](double hz) { return 1127.0 * std::log(1.0 + hz / 700.0); };
                const int numFftBins = fftSize / 2;
                const double binWidth = static_cast<double>(modelSampleRate) / fftSize;
                const double melLow = mel(20.0);
                const double melHigh = mel(modelSampleRate / 2.0);
                const double melDelta = (melHigh - melLow) / (numBins + 1);
                _melBanks.assign(static_cast<size_t>(numBins) * numFftBins, 0.0);
                for (int b = 0; b < numBins; ++b) {
                    const double left = melLow + b * melDelta;
                    const double center = left + melDelta;
                    const double right = center + melDelta;
                    for (int k = 0; k < numFftBins; ++k) {
                        const double m = mel(binWidth * k);
                        const double w = std::min((m - left) / (center - left), (right - m) / (right - center));
                        if (w > 0.0) _melBanks[static_cast<size_t>(b) * numFftBins + k] = w;
                    }
                }
            }

            static size_t numFrames(size_t numSamples)
            {
                return numSamples < frameLength ? 0 : 1 + (numSamples - frameLength) / frameShift;
            }

            /** @return numFrames(numSamples) x numBins features, row-major. */
            std::vector<float> compute(const float* samples, size_t numSamples) const
            {
                const size_t frames = numFrames(numSamples);
                const int numFftBins = fftSize / 2;
                const double eps = std::numeric_limits<float>::epsilon();
                std::vector<float> features(frames * numBins);
                std::vector<double> frame(frameLength);
                std::vector<double> power(numFftBins);
                // pffft needs SIMD-aligned buffers; in-place transform, stack work area (fine for N = 512).
                std::unique_ptr<float, AlignedDeleter> fftBuf(static_cast<float*>(pffft_aligned_malloc(fftSize * sizeof(float))));
                float* spectrum = fftBuf.get();

                for (size_t f = 0; f < frames; ++f) {
                    const float* src = samples + f * frameShift;
                    double mean = 0.0;
                    for (int i = 0; i < frameLength; ++i) mean += src[i];
                    mean /= frameLength;
                    for (int i = 0; i < frameLength; ++i) frame[i] = src[i] - mean;
                    for (int i = frameLength - 1; i > 0; --i) frame[i] -= 0.97 * frame[i - 1];
                    frame[0] -= 0.97 * frame[0];

                    for (int i = 0; i < frameLength; ++i) spectrum[i] = static_cast<float>(frame[i] * _window[i]);
                    std::fill(spectrum + frameLength, spectrum + fftSize, 0.0f);
                    pffft_transform_ordered(_fftSetup.get(), spectrum, spectrum, nullptr, PFFFT_FORWARD);
                    // Ordered layout: [DC, Nyquist, re1, im1, re2, im2, ...]; Nyquist is unused (Kaldi drops it).
                    power[0] = static_cast<double>(spectrum[0]) * spectrum[0];
                    for (int k = 1; k < numFftBins; ++k) {
                        const double re = spectrum[2 * k], im = spectrum[2 * k + 1];
                        power[k] = re * re + im * im;
                    }

                    float* out = features.data() + f * numBins;
                    for (int b = 0; b < numBins; ++b) {
                        const double* bank = _melBanks.data() + static_cast<size_t>(b) * numFftBins;
                        double energy = 0.0;
                        for (int k = 0; k < numFftBins; ++k) energy += bank[k] * power[k];
                        out[b] = static_cast<float>(std::log(std::max(energy, eps)));
                    }
                }
                return features;
            }

            private:
            struct SetupDeleter {
                void operator()(PFFFT_Setup* s) const { if (s) pffft_destroy_setup(s); }
            };
            struct AlignedDeleter {
                void operator()(float* p) const { pffft_aligned_free(p); }
            };

            std::vector<double> _window;
            std::unique_ptr<PFFFT_Setup, SetupDeleter> _fftSetup;  // read-only after construction, shareable across threads
            std::vector<double> _melBanks;  // [numBins x fftSize/2], row-major
        };

    } // namespace thirdparty::speaker
} // namespace va

#endif
