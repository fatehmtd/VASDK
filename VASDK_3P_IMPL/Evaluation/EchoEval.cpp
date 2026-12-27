// Echo cancellation: one session in each simulated room. The assistant (the clips of half the English
// speakers) talks alone, then over the user (the other half), then the user talks alone. How much
// quieter the echo gets, and what the judge hears of the user before and after. Real rooms, devices and
// their clocks are harder than these.

#include "Metrics.h"
#include "Stages.h"

#include <VASDK/EchoCancellationProvider.h>
#include <VASDK/GenericTranscriptionProvider.h>
#include <VASDK/WavFile.h>
#include <VASDK/metrics/TranscriptScore.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <random>

namespace va::thirdparty::evaluation {

namespace {

using Samples = std::vector<float>;

struct Room {
    const char* name;
    double delaySeconds;       // from the speaker's samples to the microphone's: devices and air
    double decaySeconds;       // until the reflections are 60 dB down
    double echoOverUser;       // dB
    double drive;              // how hard the speaker is driven: more distorts more
};
constexpr Room simulatedRooms[] = {
    {"small_room", 0.060, 0.25, 0, 1.0},
    {"living_room", 0.120, 0.50, 10, 2.0},
};
constexpr double speechRms = 0.05;    // -26 dBFS
constexpr float hissLevel = 0.001f;        // the microphone's own noise, -60 dBFS
constexpr size_t aloneSamples = 15 * clipSampleRate, learningSamples = 3 * clipSampleRate;

void scaleTo(Samples& samples, double wanted) {
    const double loudness = rms(samples);
    if (loudness > 0) for (auto& sample : samples) sample = static_cast<float>(sample * wanted / loudness);
}

/// A small speaker (little below 250 Hz, distorting when loud), then the room: the delay, the direct sound, its reflections
Samples echoOf(const Samples& played, const Room& room, std::mt19937& random) {
    Samples driven(played.size());
    double high = 0, before = 0;
    for (size_t i = 0; i < played.size(); ++i) {
        high = 0.906 * (high + played[i] - before);
        before = played[i];
        driven[i] = static_cast<float>(std::tanh(high * room.drive * 3) / 3);
    }
    const auto length = static_cast<size_t>(room.decaySeconds * clipSampleRate * 0.8), delay = static_cast<size_t>(room.delaySeconds * clipSampleRate);
    std::normal_distribution<float> gauss;
    Samples echo(played.size(), 0.0f);
    for (size_t k = 0; k < length; k += k < 480 ? 1 : 3) {   // a sparser tail keeps this quick
        const double decay = std::exp(-6.9 * static_cast<double>(k) / (room.decaySeconds * clipSampleRate));
        const float reflection = k == 0 ? 1.0f : gauss(random) * 0.1f * static_cast<float>(decay);
        for (size_t i = delay + k; i < echo.size(); ++i) echo[i] += reflection * driven[i - delay - k];
    }
    return echo;
}

double loudness(const std::vector<short>& pcm, size_t from, size_t to) {
    return rms(va::audio::fromPcm16(pcm.data() + from, to - from));
}

} // namespace

StageResult evaluateEcho(const StageContext& stage, const std::string& provider, Report& report) {
    if (!isBuilt<va::audio::EchoCancellationProvider>(*stage.registry, provider)) return {false, "echo " + provider + " isn't built"};
    if (stage.judge.empty()) return {false, "no STT is built to judge echo cancellation"};
    std::string reason;
    auto engine = createProvider<va::audio::EchoCancellationProvider>(stage, provider, &reason);
    if (!engine || !engine->initialize(stage.context.audio)) return {false, "echo " + provider + " doesn't start: " + reason};
    auto judge = createProvider<va::audio::GenericTranscriptionProvider>(stage, stage.judge, &reason);
    if (!judge || !judge->initializeTranscriptionProvider()) return {false, "the judge, stt " + stage.judge + ", doesn't start: " + reason};
    judge->setAudioConfiguration(stage.context.audio);
    judge->startTranscriptionProvider();

    struct Said {
        std::string text;
        Samples audio;
        size_t over = 0, alone = 0;   // where it starts, over the assistant and by itself
    };
    std::vector<Said> users;
    Samples assistant;
    std::map<std::string, bool> assistants;   // by speaker, taking turns
    for (const auto* clip : stage.data->clips(vasdk::eval::SPEECH, stage.tier, "en-US")) {
        std::vector<short> pcm;
        if (!stage.data->audio(*clip, pcm, &reason)) return {false, reason};
        Samples audio = va::audio::fromPcm16(pcm.data(), pcm.size());
        scaleTo(audio, speechRms);
        if (assistants.emplace(clip->speaker(), assistants.size() % 2 == 0).first->second) {
            assistant.insert(assistant.end(), audio.begin(), audio.end());
            assistant.insert(assistant.end(), clipSampleRate / 5, 0.0f);
        } else {
            users.push_back({clip->text(), std::move(audio)});
        }
    }
    if (users.empty() || assistant.empty()) return {false, "no English speech of two speakers in the set"};

    size_t end = clipSampleRate + aloneSamples;   // a quiet second first
    for (auto& said : users) said.over = end + clipSampleRate, end = said.over + said.audio.size();
    const size_t assistantEnds = end + clipSampleRate / 2;
    end = assistantEnds + 2 * clipSampleRate;
    for (auto& said : users) said.alone = end, end += said.audio.size() + clipSampleRate;
    Samples played(end, 0.0f), user(end, 0.0f);
    for (size_t i = clipSampleRate; i < assistantEnds; ++i) played[i] = assistant[(i - clipSampleRate) % assistant.size()];
    for (const auto& said : users) {
        std::copy(said.audio.begin(), said.audio.end(), user.begin() + static_cast<std::ptrdiff_t>(said.over));
        std::copy(said.audio.begin(), said.audio.end(), user.begin() + static_cast<std::ptrdiff_t>(said.alone));
    }

    const size_t latency = engine->getLatencySamples();
    const auto frame = static_cast<size_t>(stage.context.frameSize);
    const auto clips = static_cast<int>(users.size());
    const std::string judged = "judge " + stage.judge;
    const auto errors = [&](const std::vector<short>& pcm, size_t Said::*start, size_t late, const std::string& what) {
        va::metrics::EditCounts counts;
        for (const auto& said : users) {
            const size_t from = said.*start + late, to = std::min(from + said.audio.size() + clipSampleRate / 5, pcm.size());
            const auto heard = transcribeOnce(*judge, {pcm.begin() + static_cast<std::ptrdiff_t>(from), pcm.begin() + static_cast<std::ptrdiff_t>(to)}, &reason);
            if (stage.verbose) std::printf("echo %s %s: \"%s\", heard \"%s\"\n", provider.c_str(), what.c_str(), said.text.c_str(), heard.c_str());
            counts += va::metrics::scoreWords(said.text, heard);
        }
        return counts;
    };

    va::metrics::EditCounts alone, aloneCancelled;
    double engineSeconds = 0;
    std::mt19937 random(7);
    const auto playedPcm = va::audio::toPcm16(played.data(), played.size());
    for (const Room& room : simulatedRooms) {
        Samples microphone = echoOf(played, room, random);
        const Samples whileItSpeaks(microphone.begin() + clipSampleRate, microphone.begin() + static_cast<std::ptrdiff_t>(assistantEnds));
        const double gain = speechRms * std::pow(10, room.echoOverUser / 20) / rms(whileItSpeaks);
        std::normal_distribution<float> hiss(0.0f, hissLevel);
        for (size_t i = 0; i < end; ++i)
            microphone[i] = std::clamp(static_cast<float>(microphone[i] * gain) + user[i] + hiss(random), -1.0f, 1.0f);
        const auto heard = va::audio::toPcm16(microphone.data(), microphone.size());

        std::vector<short> cleaned(end);
        engine->reset();
        const double started = now();
        for (size_t at = 0; at < end; at += frame) {
            if (!engine->cancelEcho(reinterpret_cast<const char*>(&heard[at]), reinterpret_cast<const char*>(&playedPcm[at]),
                                    reinterpret_cast<char*>(&cleaned[at]), std::min(frame, end - at)))
                return {false, "echo " + provider + " failed while running"};
        }
        engineSeconds += now() - started;

        const std::string name = room.name;
        const size_t learned = clipSampleRate + learningSamples, aloneEnds = clipSampleRate + aloneSamples;
        const double reduction = 20 * std::log10(loudness(heard, learned, aloneEnds) / std::max(1e-6, loudness(cleaned, learned + latency, aloneEnds)));
        report.add({"echo", provider, "", "", "echo_reduction_db_" + name, reduction, true, true, Unit::Ratio, 1});
        report.add({"echo", provider, judged, "en-US", "wer_over_echo_" + name, errors(heard, &Said::over, 0, name).errorRate(), false, false, Unit::Rate, clips});
        report.add({"echo", provider, judged, "en-US", "wer_cancelled_" + name, errors(cleaned, &Said::over, latency, name + " cancelled").errorRate(), false,
                    true, Unit::Rate, clips});
        alone += errors(heard, &Said::alone, 0, "user alone");
        aloneCancelled += errors(cleaned, &Said::alone, latency, "user alone, cancelled");
        if (!stage.outputFolder.empty()) {
            const auto folder = std::filesystem::path(stage.outputFolder) / "echo" / provider;
            std::filesystem::create_directories(folder);
            const auto samples = va::audio::fromPcm16(cleaned.data(), cleaned.size());
            va::audio::writeWav((folder / (name + "_microphone.wav")).string(), microphone.data(), microphone.size(), clipSampleRate, 1);
            va::audio::writeWav((folder / (name + "_cancelled.wav")).string(), samples.data(), samples.size(), clipSampleRate, 1);
        }
    }
    const auto rooms = static_cast<int>(std::size(simulatedRooms));
    report.add({"echo", provider, judged, "en-US", "wer_user_alone", alone.errorRate(), false, false, Unit::Rate, clips * rooms});
    report.add({"echo", provider, judged, "en-US", "wer_user_alone_cancelled", aloneCancelled.errorRate(), false, true, Unit::Rate, clips * rooms});
    report.add({"echo", provider, "", "", "rtf", engineSeconds * clipSampleRate / static_cast<double>(end * std::size(simulatedRooms)), false, false, Unit::Ratio, rooms});
    judge->stopTranscriptionProvider();
    judge->releaseTranscriptionProvider();
    return {true, {}};
}

} // namespace va::thirdparty::evaluation
