#pragma once
#include "TypeName.h"

#include "CommonAudioUtils.h"
#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace va {
namespace audio {

/**
 * @brief The mouth shapes: the 15 visemes avatars are commonly rigged for (Oculus / Meta).
 * Shapes, not letters or a language's sounds; each names sounds it is seen in, in IPA.
 */
enum class Viseme {
    Silence,  ///< mouth at rest
    PP,       ///< p b m: lips closed
    FF,       ///< f v: lower lip on the teeth
    TH,       ///< θ ð: tongue between the teeth
    DD,       ///< t d
    KK,       ///< k g
    CH,       ///< tʃ dʒ ʃ
    SS,       ///< s z
    NN,       ///< n l
    RR,       ///< ɹ
    AA,       ///< a: jaw dropped
    E,        ///< e
    I,        ///< i: lips spread
    O,        ///< o: lips round
    U         ///< u: lips round and narrow
};
constexpr size_t kVisemeCount = 15;

/// How much of each shape the mouth has, 0 to 1, indexed by Viseme. They blend: Mandarin's "ü" is U and I at once.
using VisemeWeights = std::array<float, kVisemeCount>;

/**
 * @brief Abstract interface for lip sync providers: the assistant's speech in, mouth shapes out.
 *
 * It hears audio only, never the text, so it works for every voice and every script.
 * LipSyncProcessor owns the frames, the timing against playback and interrupts. One instance per
 * session, called from one thread.
 */
class LipSyncProvider {
public:
    virtual ~LipSyncProvider() = default;
    virtual std::string getName() const { return shortTypeName(typeid(*this)); }  ///< for logs and UIs

    /**
     * @brief Called once, before any audio.
     * @param audioConfig The speech's sample rate; process() gets it as mono float.
     * @return false if the provider can't work with it.
     */
    virtual bool initialize(const AudioConfig& audioConfig) = 0;

    /**
     * @brief The next audio of the reply, in pieces of any size.
     * @param samples    Mono samples in [-1, 1].
     * @param numSamples Number of samples.
     * @return The mouth for each frameStepMs() of audio completed by it, in order, already smooth
     *         enough to show; empty when none is. What's left over is kept for the next call.
     */
    virtual std::vector<VisemeWeights> process(const float* samples, size_t numSamples) = 0;

    /** @brief How much audio each result of process() covers. */
    virtual int frameStepMs() const = 0;

    /**
     * @brief How late the shapes are against the sounds they belong to: smoothing and voting delay
     * them. The processor moves them earlier by as much, as it has the audio before it plays.
     */
    virtual int latencyMs() const { return 0; }

    /** @brief Forgets the audio so far: a new reply starts, or this one was cut off. */
    virtual void reset() = 0;
};

} // namespace audio
} // namespace va
