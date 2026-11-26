// T4: every built-in preset on a synthetic male voice: finite, never above the limiter ceiling,
// loudness close to the input (auto level), and the gender presets land on their target pitch.
#include <cmath>
#include "dsp/presets.h"
#include "support/check.h"
#include "support/signals.h"

using namespace qstest;

int main() {
    const Signal male = makeVoice(120.0f, 8.0, 1);
    const float userF0 = calibrate(male.x);
    QS_CHECK(userF0 > 100.0f && userF0 < 150.0f, "calibration failed (%.1f Hz)", userF0);
    const double inRms = rmsDb(male.x);
    for (const qs::Preset& pr : qs::builtinPresets()) {
        const RenderResult r = render(male.x, pr.params, userF0);
        const double peakDb = 20.0 * std::log10(r.peak + 1e-9);
        const double outRms = rmsDb(r.y);
        QS_CHECK(r.nonFinite == 0, "%s: %zu non-finite samples", pr.id.c_str(), r.nonFinite);
        QS_CHECK(peakDb <= -0.9, "%s: peak %.2f dBFS above the -1 dBFS ceiling", pr.id.c_str(), peakDb);
        QS_CHECK(std::fabs(outRms - inRms) <= 2.0, "%s: output RMS %.1f dB vs input %.1f dB", pr.id.c_str(), outRms, inRms);
        if (pr.params.pitchAdaptive && pr.params.targetF0 > 0.0f) {
            const float f0 = median(f0Track(r.y));
            const float err = std::fabs(f0 / pr.params.targetF0 - 1.0f);
            QS_INFO("%-12s median F0 %.1f Hz (target %.0f, %.1f %%)", pr.id.c_str(), f0, pr.params.targetF0, err * 100);
            QS_CHECK(err <= 0.03f, "%s: median F0 %.1f Hz is %.1f %% away from %.0f Hz", pr.id.c_str(), f0, err * 100, pr.params.targetF0);
        }
    }
    return qsTestResult();
}
