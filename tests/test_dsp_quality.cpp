#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>
#include "support/check.h"
#include "support/signals.h"
#include "dsp/voice_shifter.h"

using namespace qstest;

namespace {

struct ShifterRender {
    std::vector<float> y;
    float peak = 0.0f;
    size_t nonFinite = 0;
    double rtf = 0.0;
};

ShifterRender renderShifter(const std::vector<float>& x, float semitones, float formant, bool lowLatency) {
    qs::VoiceShifter shifter;
    shifter.prepare(kFs, lowLatency, lowLatency ? 70.0f : 55.0f, 900.0f);
    qs::ShifterParams p;
    p.semitones = semitones;
    p.formant = formant;
    shifter.setParams(p);
    const int latency = shifter.latency();
    std::vector<float> in = x;
    in.resize(x.size() + (size_t)latency + 480, 0.0f);
    std::vector<float> y(in.size(), 0.0f);
    const int block = lowLatency ? 240 : 480;
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i + (size_t)block <= in.size(); i += (size_t)block)
        shifter.process(&in[(size_t)i], &y[(size_t)i], block);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    ShifterRender r;
    r.rtf = seconds / (x.size() / (double)kFs);
    r.y.assign(y.begin() + latency, y.begin() + latency + (long)x.size());
    for (float v : r.y) {
        if (!std::isfinite(v)) ++r.nonFinite;
        else r.peak = std::max(r.peak, std::fabs(v));
    }
    return r;
}

struct LevelStats {
    double medianDb = 0.0;
    double p10Db = 0.0;
    double p90Db = 0.0;
    size_t windows = 0;
};

LevelStats levelStats(const Signal& signal, const std::vector<float>& y, int window) {
    std::vector<double> levels;
    for (size_t at = (size_t)kFs; at + (size_t)window < std::min(signal.x.size(), y.size()) - (size_t)kFs; at += 480) {
        double xe = 0.0, ye = 0.0;
        bool voiced = true;
        for (int i = 0; i < window; ++i) {
            if (signal.f0[at + (size_t)i] <= 0.0f) voiced = false;
            xe += (double)signal.x[at + (size_t)i] * signal.x[at + (size_t)i];
            ye += (double)y[at + (size_t)i] * y[at + (size_t)i];
        }
        if (voiced && xe > 1e-8 && ye > 1e-12)
            levels.push_back(10.0 * std::log10(ye / xe));
    }
    LevelStats s;
    s.windows = levels.size();
    if (levels.empty()) return s;
    std::sort(levels.begin(), levels.end());
    s.medianDb = levels[levels.size() / 2];
    s.p10Db = levels[levels.size() / 10];
    s.p90Db = levels[levels.size() * 9 / 10];
    return s;
}

std::vector<float> idealResample(const std::vector<float>& x, float ratio) {
    std::vector<float> y(x.size(), 0.0f);
    for (size_t i = 0; i < x.size(); ++i) {
        const double pos = (double)i * ratio;
        const size_t at = (size_t)pos;
        const float t = (float)(pos - (double)at);
        if (at + 1 < x.size()) y[i] = x[at] * (1.0f - t) + x[at + 1] * t;
    }
    return y;
}

double toneEnergy(const std::vector<float>& x, size_t begin, size_t end, double hz) {
    const double w = 2.0 * std::cos(2.0 * 3.14159265358979323846 * hz / kFs);
    double q1 = 0.0, q2 = 0.0;
    for (size_t i = begin; i < end; ++i) {
        const double q0 = x[i] + w * q1 - q2;
        q2 = q1;
        q1 = q0;
    }
    return q1 * q1 + q2 * q2 - w * q1 * q2;
}

double formantBandRatio(const std::vector<float>& x) {
    const size_t begin = (size_t)(0.15 * kFs), end = (size_t)(0.60 * kFs);
    double low = 0.0, high = 0.0;
    for (double hz : {600.0, 900.0, 1200.0}) low += toneEnergy(x, begin, end, hz);
    for (double hz : {1800.0, 2400.0, 3000.0}) high += toneEnergy(x, begin, end, hz);
    return high / std::max(low, 1e-20);
}

}  // namespace

int main() {
    const Signal voice = makeVoice(120.0f, 8.0, 11);
    for (int lowLatency = 0; lowLatency < 2; ++lowLatency) {
        for (float semitones : {-7.0f, 7.0f}) {
            const float formant = semitones > 0.0f ? 1.17f : 0.86f;
            const ShifterRender r = renderShifter(voice.x, semitones, formant, lowLatency != 0);
            const LevelStats levels = levelStats(voice, r.y, 2400);
            const double span = levels.p90Db - levels.p10Db;
            const std::vector<float> reference = idealResample(voice.x, std::exp2(semitones / 12.0f));
            const LevelStats shortLevels = levelStats(voice, r.y, 480);
            const LevelStats shortReference = levelStats(voice, reference, 480);
            const double shortSpan = shortLevels.p90Db - shortLevels.p10Db;
            const double shortReferenceSpan = shortReference.p90Db - shortReference.p10Db;
            QS_INFO("lowLat=%d shift=%+.0f formant=%.2f: level median %+.2f dB, p10-p90 span %.2f dB, short excess %.2f dB, peak %.3f, rtf %.4f",
                    lowLatency, semitones, formant, levels.medianDb, span, shortSpan - shortReferenceSpan, r.peak, r.rtf);
            QS_CHECK(levels.windows > 60, "too few steady voiced windows (%zu)", levels.windows);
            QS_CHECK(r.nonFinite == 0, "%zu non-finite samples", r.nonFinite);
            QS_CHECK(r.peak <= 1.000001f, "output peak %.4f exceeds full scale", r.peak);
            QS_CHECK(span < 3.0, "grain overlap causes %.2f dB level modulation", span);
            QS_CHECK(shortSpan <= shortReferenceSpan + 1.5, "short-window modulation exceeds ideal resampling by %.2f dB", shortSpan - shortReferenceSpan);
        }
    }
    const ShifterRender formantLow = renderShifter(voice.x, -7.0f, 0.86f, false);
    const ShifterRender formantHigh = renderShifter(voice.x, -7.0f, 1.17f, false);
    const double lowRatio = formantBandRatio(formantLow.y);
    const double highRatio = formantBandRatio(formantHigh.y);
    QS_INFO("formant control: high/low band ratio %.4f -> %.4f", lowRatio, highRatio);
    QS_CHECK(highRatio > lowRatio * 1.15, "formant control does not brighten the spectrum cleanly");

    // Unvoiced consonant RMS must stay near unity when formant != 1 (regression for addGrainU gain cancellation).
    {
        std::vector<float> noise((size_t)(2.0 * kFs), 0.0f);
        uint32_t rng = 0x12345678u;
        for (float& s : noise) {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            s = ((float)(rng & 0xFFFFu) / 32768.0f - 1.0f) * 0.15f;
        }
        const ShifterRender ur = renderShifter(noise, 7.0f, 1.20f, false);
        double inE = 0.0, outE = 0.0;
        for (size_t i = (size_t)(0.5 * kFs); i < (size_t)(1.5 * kFs); ++i) {
            inE += (double)noise[i] * noise[i];
            outE += (double)ur.y[i] * ur.y[i];
        }
        const double diffDb = 10.0 * std::log10(outE / std::max(inE, 1e-20));
        QS_INFO("unvoiced consonant level with formant=1.20: %+.2f dB", diffDb);
        QS_CHECK(ur.nonFinite == 0, "unvoiced render produced non-finite samples");
        QS_CHECK(std::fabs(diffDb) < 1.5, "unvoiced consonant level drifted by %+.2f dB", diffDb);
    }

    // Track-only mode (used while an external AI voice is attached) must skip synthesis yet track pitch cleanly.
    {
        qs::VoiceShifter sh;
        sh.prepare(kFs, false, 55.0f, 900.0f);
        int voicedBlocks = 0;
        for (size_t i = 0; i + 480 <= voice.x.size(); i += 480) {
            sh.processTrackOnly(&voice.x[i], 480);
            if (sh.voiced() && sh.inputF0() > 80.0f && sh.inputF0() < 200.0f) ++voicedBlocks;
        }
        QS_CHECK(sh.voicedGrains() == 0 && sh.unvoicedGrains() == 0, "track-only mode ran synthesis grains");
        QS_CHECK(voicedBlocks > 50, "track-only mode missed voiced pitch (%d blocks)", voicedBlocks);
        // Resuming synthesis must behave exactly like a freshly prepared shifter: the pitch tracker's
        // timeline restarts together with the synthesis buffers. (Regression: with the tracker left on
        // the old timeline every pitch lookup failed, so the output was the unshifted voice.)
        qs::ShifterParams p;
        p.semitones = 7.0f;
        p.formant = 1.17f;
        sh.setParams(p);
        const int latency = sh.latency();
        std::vector<float> out(480, 0.0f), all;
        all.reserve(voice.x.size());
        for (size_t i = 0; i + 480 <= voice.x.size(); i += 480) {
            sh.process(&voice.x[i], out.data(), 480);
            all.insert(all.end(), out.begin(), out.end());
        }
        for (float v : all) QS_CHECK(std::isfinite(v), "non-finite sample after resuming from track-only");
        QS_CHECK(sh.voicedGrains() > 100, "no voiced grains after resuming from track-only (%lld)", (long long)sh.voicedGrains());
        // Same pitch, same timbre and level as a freshly prepared shifter. (Not sample-exact: a fresh
        // shifter smooths the formant ratio from 1.0 to the target, a resumed one starts at the target.)
        const ShifterRender base = renderShifter(voice.x, 7.0f, 1.17f, false);
        const float resumedF0 = median(f0Track(all)), baseF0 = median(f0Track(base.y));
        const double resumedRatio = formantBandRatio(all), baseRatio = formantBandRatio(base.y);
        const double levelDb = rmsDb(all) - rmsDb(base.y);
        QS_INFO("resumed from track-only: voiced grains %lld, median F0 %.1f Hz (fresh %.1f Hz), formant band ratio %.4f (fresh %.4f), level %+.2f dB",
                (long long)sh.voicedGrains(), resumedF0, baseF0, resumedRatio, baseRatio, levelDb);
        QS_CHECK(std::fabs(resumedF0 - baseF0) < 0.02f * baseF0, "output pitch %.1f Hz after resuming from track-only, fresh shifter %.1f Hz",
                 resumedF0, baseF0);
        QS_CHECK(std::fabs(resumedRatio - baseRatio) < 0.15 * baseRatio, "formant band ratio %.4f after resuming from track-only, fresh shifter %.4f",
                 resumedRatio, baseRatio);
        QS_CHECK(std::fabs(levelDb) < 1.0, "output level differs by %+.2f dB after resuming from track-only", levelDb);
    }
    return qsTestResult();
}
