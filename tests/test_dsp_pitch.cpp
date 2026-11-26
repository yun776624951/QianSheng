// T2: pitch shifting accuracy against per-sample ground truth, measured with an independent
// estimator. Baseline 2026-11: median error +0.4..+3.7 cents, 99.6-100 % within 50 cents.
#include <cmath>
#include "support/check.h"
#include "support/signals.h"

using namespace qstest;

int main() {
    const Signal male = makeVoice(120.0f, 10.0, 1);
    const float shifts[] = {-12, -7, -4, 4, 7, 12};
    for (int ll = 0; ll < 2; ++ll)
        for (float formant : {1.0f, 1.17f})
            for (float st : shifts) {
                qs::VoiceParams p = neutralParams();
                p.pitch = st;
                p.formant = formant;
                const RenderResult r = render(male.x, p, 0.0f, ll ? 240 : 480, ll != 0, false);
                const PitchStats ps = pitchVsTruth(male, r.y, st);
                QS_INFO("lowLat=%d formant=%.2f shift=%+5.1f: frames %zu, median %+.1f c, within 50 c %.1f %%, octave %.1f %%", ll, formant, st,
                        ps.frames, ps.medCents, ps.within50 * 100, ps.octaveErr * 100);
                QS_CHECK(ps.frames > 100, "too few voiced frames (%zu)", ps.frames);
                QS_CHECK(std::fabs(ps.medCents) <= 5.0f, "median error %.1f cents", ps.medCents);
                QS_CHECK(ps.within50 >= 0.99f, "only %.1f %% within 50 cents", ps.within50 * 100);
                QS_CHECK(ps.octaveErr == 0.0f, "%.1f %% octave errors", ps.octaveErr * 100);
            }
    return qsTestResult();
}
