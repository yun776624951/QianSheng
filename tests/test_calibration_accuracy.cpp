// T3: the voice measurement against known truth (relative error). Baseline 2026-11: synthetic
// male 124.1 -> 124.6 Hz (+0.4 %); through a 300 Hz high-pass (laptop array mics lose the
// fundamental) 124.8 Hz (+0.6 %); synthetic female 234.6 -> 230.3 Hz (-1.8 %, about -0.3
// semitone: the known measurement bias P2-05, locked here so it cannot get worse unnoticed).
#include <cmath>
#include "support/check.h"
#include "support/signals.h"

using namespace qstest;

static float truthMedian(const Signal& s) {
    std::vector<float> t;
    for (float f : s.f0)
        if (f > 0.0f) t.push_back(f);
    return median(t);
}

int main() {
    const Signal male = makeVoice(120.0f, 14.0, 1);
    const Signal female = makeVoice(210.0f, 14.0, 2, true);
    struct Case { const char* name; std::vector<float> x; float truth; float tol; };
    const Case cases[] = {
        {"male", male.x, truthMedian(male), 0.01f},
        {"male via 300 Hz high-pass", highpass4(male.x, 300.0f), truthMedian(male), 0.015f},
        {"female", female.x, truthMedian(female), 0.025f},
    };
    for (const Case& c : cases) {
        qs::CalibrationResult r;
        calibrate(c.x, &r);
        const float rel = r.medianF0 / c.truth - 1.0f;
        QS_INFO("%-26s truth %.1f Hz -> measured %.1f Hz (%+.1f %%, p10 %.0f, p90 %.0f, confidence %.2f)", c.name, c.truth, r.medianF0, rel * 100,
                r.p10, r.p90, r.confidence);
        QS_CHECK(r.valid, "%s: measurement invalid", c.name);
        QS_CHECK(std::fabs(rel) <= c.tol, "%s: %.1f Hz vs truth %.1f Hz (%+.1f %%, tolerance %.1f %%)", c.name, r.medianF0, c.truth, rel * 100, c.tol * 100);
    }
    return qsTestResult();
}
