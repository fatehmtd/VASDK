#include "LocalVqeEchoCancellationProvider.h"

#include <localvqe_api.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <utility>

namespace va::thirdparty::echo {

namespace {

constexpr int modelSampleRate = 16000;
constexpr size_t blockSamples = 256;   // LocalVQE's hop

} // namespace

LocalVqeEchoCancellationProvider::LocalVqeEchoCancellationProvider(LocalVqeOptions options) : _options(std::move(options)) {}

LocalVqeEchoCancellationProvider::~LocalVqeEchoCancellationProvider() {
    if (_engine) localvqe_free(_engine);
}

bool LocalVqeEchoCancellationProvider::initialize(const va::audio::AudioConfig& microphone) {
    if (microphone.sampleRate != modelSampleRate || microphone.channels != 1 || microphone.format != va::audio::AudioFormat::SHORT) {
        spdlog::error("[LocalVQE] Needs 16 kHz mono 16-bit input, not {} Hz with {} channel(s), {} bytes a sample", microphone.sampleRate,
                      microphone.channels, microphone.getSampleSizeInBytes());
        return false;
    }
    if (_engine) localvqe_free(std::exchange(_engine, 0));

    const localvqe_options_t options = localvqe_options_new();
    const bool accepted = localvqe_options_set_model_path(options, _options.modelPath.c_str()) == 0 &&
                          localvqe_options_set_threads(options, _options.threads) == 0;
    if (accepted) _engine = localvqe_new_with_options(options);
    localvqe_options_free(options);
    if (!accepted) {
        spdlog::error("[LocalVQE] Needs a model path and 0 to 32 threads, not \"{}\" and {}", _options.modelPath, _options.threads);
        return false;
    }
    if (!_engine || localvqe_sample_rate(_engine) != modelSampleRate || localvqe_hop_length(_engine) != static_cast<int>(blockSamples)) {
        spdlog::error("[LocalVQE] Can't use the model {}", _options.modelPath);
        if (_engine) localvqe_free(std::exchange(_engine, 0));
        return false;
    }
    reset();
    return true;
}

bool LocalVqeEchoCancellationProvider::cancelEcho(const char* microphone, const char* played, char* output, size_t numSamples) {
    if (!_engine) return false;
    const auto* heard = reinterpret_cast<const int16_t*>(microphone);
    const auto* spoken = reinterpret_cast<const int16_t*>(played);
    _microphone.insert(_microphone.end(), heard, heard + numSamples);
    _played.insert(_played.end(), spoken, spoken + numSamples);

    size_t at = 0;
    for (; at + blockSamples <= _microphone.size(); at += blockSamples) {
        const size_t done = _cleaned.size();
        _cleaned.resize(done + blockSamples);
        if (localvqe_process_frame_s16(_engine, &_microphone[at], &_played[at], static_cast<int>(blockSamples), &_cleaned[done]) != 0) {
            spdlog::error("[LocalVQE] {}", localvqe_last_error(_engine));
            return false;
        }
    }
    _microphone.erase(_microphone.begin(), _microphone.begin() + static_cast<std::ptrdiff_t>(at));
    _played.erase(_played.begin(), _played.begin() + static_cast<std::ptrdiff_t>(at));

    // The block of silence from reset() covers what still waits above, so there is always enough
    std::copy_n(_cleaned.begin(), numSamples, reinterpret_cast<int16_t*>(output));
    _cleaned.erase(_cleaned.begin(), _cleaned.begin() + static_cast<std::ptrdiff_t>(numSamples));
    return true;
}

size_t LocalVqeEchoCancellationProvider::getLatencySamples() const {
    return 2 * blockSamples;   // LocalVQE's own overlap of one block, and the one that reset() puts in front
}

void LocalVqeEchoCancellationProvider::reset() {
    if (_engine) localvqe_reset(_engine);
    _microphone.clear();
    _played.clear();
    _cleaned.assign(blockSamples, 0);
}

} // namespace va::thirdparty::echo
