#include "Metrics.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace va::thirdparty::evaluation {

namespace {

bool inside(const std::vector<Interval>& intervals, double time) {
    for (const auto& interval : intervals)
        if (time >= interval.start && time < interval.end) return true;
    return false;
}

bool nearBoundary(const std::vector<Interval>& intervals, double time, double collar) {
    for (const auto& interval : intervals)
        if (std::fabs(time - interval.start) < collar || std::fabs(time - interval.end) < collar) return true;
    return false;
}

} // namespace

DetectionCounts& DetectionCounts::operator+=(const DetectionCounts& other) {
    truePositive += other.truePositive;
    falsePositive += other.falsePositive;
    falseNegative += other.falseNegative;
    trueNegative += other.trueNegative;
    return *this;
}

DetectionCounts scoreDetection(const std::vector<Interval>& labelled, const std::vector<Interval>& detected, double duration,
                               double step, double collar) {
    DetectionCounts counts;
    const auto frames = static_cast<long>(std::floor(duration / step));
    for (long frame = 0; frame < frames; ++frame) {
        const double time = (frame + 0.5) * step;
        if (collar > 0 && nearBoundary(labelled, time, collar)) continue;
        const bool speech = inside(labelled, time), found = inside(detected, time);
        if (speech && found) counts.truePositive += step;
        else if (found) counts.falsePositive += step;
        else if (speech) counts.falseNegative += step;
        else counts.trueNegative += step;
    }
    return counts;
}

std::vector<Interval> merged(std::vector<Interval> intervals, double gap) {
    std::sort(intervals.begin(), intervals.end(), [](const Interval& a, const Interval& b) { return a.start < b.start; });
    std::vector<Interval> out;
    for (const auto& interval : intervals) {
        if (!out.empty() && interval.start <= out.back().end + gap) out.back().end = std::max(out.back().end, interval.end);
        else out.push_back(interval);
    }
    return out;
}

std::vector<double> onsetDelays(const std::vector<Interval>& labelled, const std::vector<Interval>& detected) {
    std::vector<double> delays;
    for (const auto& label : labelled) {
        for (const auto& found : detected) {
            if (found.end > label.start && found.start < label.end) {
                delays.push_back(found.start - label.start);
                break;
            }
        }
    }
    return delays;
}

std::vector<double> offsetDelays(const std::vector<Interval>& labelled, const std::vector<Interval>& detected) {
    std::vector<double> delays;
    for (const auto& label : labelled) {
        const Interval* last = nullptr;
        for (const auto& found : detected)
            if (found.end > label.start && found.start < label.end) last = &found;
        if (last) delays.push_back(last->end - label.end);
    }
    return delays;
}

double equalErrorRate(const std::vector<float>& same, const std::vector<float>& different, float* threshold) {
    if (same.empty() || different.empty()) return 0.0;
    std::vector<float> candidates(same);
    candidates.insert(candidates.end(), different.begin(), different.end());
    std::sort(candidates.begin(), candidates.end());
    double best = 1.0, bestGap = 2.0;
    float bestThreshold = candidates.front();
    for (const float candidate : candidates) {
        const double falseReject = static_cast<double>(std::count_if(same.begin(), same.end(), [&](float s) { return s < candidate; })) / same.size();
        const double falseAccept =
            static_cast<double>(std::count_if(different.begin(), different.end(), [&](float s) { return s >= candidate; })) / different.size();
        const double gap = std::fabs(falseReject - falseAccept);
        if (gap < bestGap) {
            bestGap = gap;
            best = (falseReject + falseAccept) / 2;
            bestThreshold = candidate;
        }
    }
    if (threshold) *threshold = bestThreshold;
    return best;
}

double accuracyAt(const std::vector<float>& same, const std::vector<float>& different, float threshold) {
    const size_t total = same.size() + different.size();
    if (total == 0) return 0.0;
    const auto right = std::count_if(same.begin(), same.end(), [&](float s) { return s >= threshold; }) +
                       std::count_if(different.begin(), different.end(), [&](float s) { return s < threshold; });
    return static_cast<double>(right) / total;
}

float cosine(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.empty() || a.size() != b.size()) return 0.0f;
    double dot = 0, normA = 0, normB = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        dot += a[i] * b[i];
        normA += a[i] * a[i];
        normB += b[i] * b[i];
    }
    return normA > 0 && normB > 0 ? static_cast<float>(dot / std::sqrt(normA * normB)) : 0.0f;
}

void LipSyncCounts::add(const std::vector<MouthSpan>& labelled, const std::vector<va::audio::VisemeWeights>& shapes, double step, double latency) {
    using va::audio::Viseme;
    if (labelled.empty() || shapes.empty()) return;
    constexpr double kGrid = 0.01, kReach = 0.03;
    std::vector<Viseme> strongest;
    for (const auto& shape : shapes) strongest.push_back(static_cast<Viseme>(std::max_element(shape.begin(), shape.end()) - shape.begin()));
    const auto shownAt = [&](double time) {
        const double index = std::floor((time + latency) / step + 1e-9);
        return index >= 0 && index < static_cast<double>(strongest.size()) ? strongest[static_cast<size_t>(index)] : Viseme::Silence;
    };
    for (const auto& span : labelled) {
        for (double time = span.start + kGrid / 2; time < span.end; time += kGrid) {
            const Viseme shown = shownAt(time);
            _times[static_cast<size_t>(span.viseme)].labelled += kGrid;
            _times[static_cast<size_t>(shown)].shown += kGrid;
            if (shown == span.viseme) _times[static_cast<size_t>(shown)].right += kGrid;
            if (span.viseme == Viseme::Silence) continue;
            for (size_t i = 0; i < _agreement.size(); ++i) _agreement[i] += shownAt(time + (static_cast<int>(i) - 20) * kGrid) == span.viseme;
        }
    }
    for (const Viseme closure : {Viseme::PP, Viseme::FF}) {
        std::vector<Interval> wanted, shown;
        for (const auto& span : labelled)
            if (span.viseme == closure) wanted.push_back({span.start, span.end});
        for (size_t i = 0; i < strongest.size(); ++i)
            if (strongest[i] == closure) shown.push_back({static_cast<double>(i) * step - latency, static_cast<double>(i + 1) * step - latency});
        wanted = merged(wanted, 1e-6);
        shown = merged(shown, 1e-6);
        const auto meetsOne = [&](const Interval& one, const std::vector<Interval>& others) {
            return std::any_of(others.begin(), others.end(), [&](const Interval& other) { return one.start < other.end + kReach && other.start < one.end + kReach; });
        };
        _labelledClosures += static_cast<int>(wanted.size());
        _closureRuns += static_cast<int>(shown.size());
        for (const auto& one : wanted) _shownClosures += meetsOne(one, shown);
        for (const auto& one : shown) _rightClosureRuns += meetsOne(one, wanted);
    }
}

double LipSyncCounts::f1(va::audio::Viseme viseme) const {
    const Times& times = _times[static_cast<size_t>(viseme)];
    return times.labelled + times.shown > 0 ? 2 * times.right / (times.labelled + times.shown) : 0.0;
}

double LipSyncCounts::f1() const {
    std::vector<double> each;
    for (size_t i = 0; i < _times.size(); ++i)
        if (_times[i].labelled > 0) each.push_back(f1(static_cast<va::audio::Viseme>(i)));
    return mean(each);
}

double LipSyncCounts::timingOffset() const {
    return (static_cast<double>(std::max_element(_agreement.begin(), _agreement.end()) - _agreement.begin()) - 20) * 0.01;
}

double rms(const std::vector<float>& samples) {
    if (samples.empty()) return 0.0;
    double sum = 0;
    for (const float sample : samples) sum += static_cast<double>(sample) * sample;
    return std::sqrt(sum / samples.size());
}

std::vector<float> mixAtSnr(const std::vector<float>& speech, const std::vector<float>& noise, double snrDb) {
    std::vector<float> out(speech);
    if (noise.empty()) return out;
    std::vector<float> looped(speech.size());
    for (size_t i = 0; i < looped.size(); ++i) looped[i] = noise[i % noise.size()];
    const double noiseLevel = rms(looped);
    if (noiseLevel <= 0) return out;
    const double gain = rms(speech) / (noiseLevel * std::pow(10.0, snrDb / 20.0));
    for (size_t i = 0; i < out.size(); ++i) out[i] += static_cast<float>(looped[i] * gain);
    return out;
}

double median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const size_t middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

double mean(const std::vector<double>& values) {
    return values.empty() ? 0.0 : std::accumulate(values.begin(), values.end(), 0.0) / values.size();
}

} // namespace va::thirdparty::evaluation
