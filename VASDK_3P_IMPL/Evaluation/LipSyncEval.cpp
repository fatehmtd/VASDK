// Lip sync: each clip's speech in 100 ms pieces, as a session gives it, and the strongest mouth shape
// at each moment compared with the sound being said (a set of its own, eval_lipsync_v1: read speech
// whose sounds a forced aligner placed). Per language: the visemes' mean F1, closed lips and lip on
// teeth seen and rightly shown, and how late the shapes are once the provider's latency is taken off.

#include "Metrics.h"
#include "Stages.h"

#include <VASDK/LipSyncProvider.h>
#include <VASDK/WavFile.h>

#include <algorithm>
#include <cstdio>

namespace va::thirdparty::evaluation {

namespace {

// HeadAudio's model knows English only: its other scores are for comparison.
bool gated(const std::string& provider, const std::string& language) { return provider != "headaudio" || language == "en-US"; }

} // namespace

StageResult evaluateLipSync(const StageContext& stage, const std::string& provider, Report& report) {
    if (!isBuilt<va::audio::LipSyncProvider>(*stage.registry, provider)) return {false, "lipsync " + provider + " isn't built"};
    std::string reason;
    auto lipSync = createProvider<va::audio::LipSyncProvider>(stage, provider, &reason);
    if (!lipSync || !lipSync->initialize(stage.context.audio)) return {false, "lipsync " + provider + " doesn't start: " + reason};
    const auto piece = static_cast<size_t>(stage.context.frameSize);
    const double step = lipSync->frameStepMs() / 1000.0, latency = lipSync->latencyMs() / 1000.0;

    double busy = 0, spoken = 0;
    int total = 0;
    for (const auto& language : stage.data->languages(vasdk::eval::LIP_SYNC, stage.tier)) {
        LipSyncCounts counts;
        const auto clips = stage.data->clips(vasdk::eval::LIP_SYNC, stage.tier, language);
        for (const auto* clip : clips) {
            std::vector<short> pcm;
            if (!stage.data->audio(*clip, pcm, &reason)) return {false, reason};
            auto samples = va::audio::fromPcm16(pcm.data(), pcm.size());
            spoken += static_cast<double>(samples.size()) / clipSampleRate;
            samples.resize(samples.size() + clipSampleRate / 5);   // the last shapes come `latency` later
            lipSync->reset();
            std::vector<va::audio::VisemeWeights> shapes;
            const double started = now();
            for (size_t at = 0; at < samples.size(); at += piece) {
                const auto more = lipSync->process(samples.data() + at, std::min(piece, samples.size() - at));
                shapes.insert(shapes.end(), more.begin(), more.end());
            }
            busy += now() - started;

            std::vector<MouthSpan> labelled;
            double from = 0;
            for (const auto& mouth : clip->mouth()) {
                labelled.push_back({static_cast<va::audio::Viseme>(mouth.viseme()), from, mouth.end_ms() / 1000.0});
                from = labelled.back().end;
            }
            counts.add(labelled, shapes, step, latency);
            if (stage.verbose) {
                LipSyncCounts one;
                one.add(labelled, shapes, step, latency);
                std::printf("lipsync %s %s: F1 %.3f, closures %.2f of %d\n", provider.c_str(), clip->id().c_str(), one.f1(), one.closureRecall(), one.closures());
            }
        }
        const auto count = static_cast<int>(clips.size());
        const bool gate = gated(provider, language);
        report.add({"lipsync", provider, "", language, "f1", counts.f1(), true, gate, Unit::Rate, count});
        report.add({"lipsync", provider, "", language, "closure_recall", counts.closureRecall(), true, gate, Unit::Rate, count});
        report.add({"lipsync", provider, "", language, "closure_precision", counts.closurePrecision(), true, gate, Unit::Rate, count});
        report.add({"lipsync", provider, "", language, "timing_offset", counts.timingOffset(), false, false, Unit::Seconds, count});
        std::string each = language + " F1:";
        for (size_t i = 0; i < va::audio::visemeCount; ++i)
            each += " " + vasdk::engine::LipSync::Viseme_Name(static_cast<int>(i)).substr(7) + " " + formatValue(counts.f1(static_cast<va::audio::Viseme>(i)), Unit::Rate);
        report.note("lipsync", provider, each);
        total += count;
    }
    if (total == 0) return {false, "no lip sync clips in the set (eval_lipsync_v1)"};
    report.add({"lipsync", provider, "", "", "rtf", spoken > 0 ? busy / spoken : 0, false, false, Unit::Ratio, total});
    return {true, {}};
}

} // namespace va::thirdparty::evaluation
