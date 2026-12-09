// T1: with every stage at identity the engine must reproduce its input (delayed by exactly the
// latency it reports). Normalized overlap-add baselines on these 8 s synthetic voices
// (2026-11): male 111.4 dB, female 111.5 dB, male in low-latency mode 111.1 dB. The
// thresholds sit 11 dB under those measurements to keep compiler/FFT-plan differences
// green, and lock in the improvement over the former 58.7/78.3/19.9 dB implementation.
#include "support/check.h"
#include "support/signals.h"

using namespace qstest;

int main() {
    const Signal male = makeVoice(120.0f, 8.0, 1);
    const Signal female = makeVoice(210.0f, 8.0, 2, true);

    struct Mode { const char* name; int block; bool lowLat; bool denoise; int expectLatency; };
    const Mode modes[] = {{"normal", 480, false, false, 1301}, {"low-latency", 240, true, false, 891}, {"with RNNoise", 480, false, true, 1781}};
    for (const Mode& m : modes) {
        const RenderResult r = render(male.x, neutralParams(), 0.0f, m.block, m.lowLat, m.denoise);
        QS_CHECK(r.latency == m.expectLatency, "%s: reported latency %d, expected %d", m.name, r.latency, m.expectLatency);
        QS_CHECK(r.nonFinite == 0, "%s: %zu non-finite samples", m.name, r.nonFinite);
        if (!m.denoise) {  // RNNoise reshapes the waveform; the lag check needs the pure path
            const int lag = bestLag(male.x, r.y, 600);
            QS_CHECK(lag == 0, "%s: output is %d samples away from the reported latency", m.name, lag);
        }
    }

    // RNNoise reshapes the waveform by design, so transparency is measured with it off.
    const double maleSnr = snrDb(male.x, render(male.x, neutralParams(), 0.0f, 480, false, false).y, 48000);
    const double femaleSnr = snrDb(female.x, render(female.x, neutralParams(), 0.0f, 480, false, false).y, 48000);
    const double maleLowLat = snrDb(male.x, render(male.x, neutralParams(), 0.0f, 240, true, false).y, 48000);
    QS_INFO("identity SNR: male %.1f dB, female %.1f dB, male low-latency %.1f dB", maleSnr, femaleSnr, maleLowLat);
    constexpr double kMaleBaseline = 100.0, kFemaleBaseline = 100.0, kLowLatBaseline = 100.0;
    QS_CHECK(maleSnr >= kMaleBaseline, "male identity SNR %.1f dB regressed (baseline %.1f)", maleSnr, kMaleBaseline);
    QS_CHECK(femaleSnr >= kFemaleBaseline, "female identity SNR %.1f dB regressed (baseline %.1f)", femaleSnr, kFemaleBaseline);
    QS_CHECK(maleLowLat >= kLowLatBaseline, "low-latency identity SNR %.1f dB regressed (baseline %.1f)", maleLowLat, kLowLatBaseline);
    return qsTestResult();
}
