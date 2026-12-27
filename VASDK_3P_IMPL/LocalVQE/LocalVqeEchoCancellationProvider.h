#pragma once
#include <VASDK/EchoCancellationProvider.h>

#include <cstdint>
#include <string>
#include <vector>

namespace va::thirdparty::echo {

/** Settings of LocalVqeEchoCancellationProvider; every field but the model path has a default. */
struct LocalVqeOptions {
    std::string modelPath;   ///< a GGUF file LocalVQE released; it refuses any other
    int threads = 1;         ///< one is about nine times faster than speech; 0: LocalVQE decides, up to 4
};

/**
 * @brief Echo cancellation with LocalVQE (https://github.com/localai-org/LocalVQE): an adaptive filter
 * and a small neural net that learn the room as the assistant speaks. It leaves background noise alone.
 *
 * 16 kHz mono 16-bit only. It works in blocks of 16 ms, so its output is 32 ms behind the
 * microphone, whatever the size of the pieces it is given.
 */
class LocalVqeEchoCancellationProvider : public va::audio::EchoCancellationProvider {
public:
    explicit LocalVqeEchoCancellationProvider(LocalVqeOptions options = {});
    ~LocalVqeEchoCancellationProvider() override;
    LocalVqeEchoCancellationProvider(const LocalVqeEchoCancellationProvider&) = delete;
    LocalVqeEchoCancellationProvider& operator=(const LocalVqeEchoCancellationProvider&) = delete;

    std::string getName() const override { return "LocalVQE"; }
    bool initialize(const va::audio::AudioConfig& microphone) override;
    bool cancelEcho(const char* microphone, const char* played, char* output, size_t numSamples) override;
    size_t getLatencySamples() const override;
    void reset() override;

private:
    const LocalVqeOptions _options;
    std::uintptr_t _engine = 0;                    // localvqe_ctx_t, from initialize()
    std::vector<int16_t> _microphone, _played;     // less than a block, waiting for the rest of it
    std::vector<int16_t> _cleaned;                 // done, not yet given out
};

} // namespace va::thirdparty::echo
