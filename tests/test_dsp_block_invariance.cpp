// T5: the deterministic DSP path must not depend on the host block size (plugin hosts and OBS
// use variable blocks). Baseline 2026-11: 64.7-71.9 dB against the 480-sample reference.
#include "support/check.h"
#include "support/signals.h"

using namespace qstest;

int main() {
    const Signal male = makeVoice(120.0f, 6.0, 1);
    qs::VoiceParams p = neutralParams();
    p.pitch = 7.0f;
    const RenderResult ref = render(male.x, p, 0.0f, 480, false, false);
    for (int bs : {32, 100, 256, 333, 1000, 4096}) {
        const RenderResult r = render(male.x, p, 0.0f, bs, false, false);
        const double snr = snrDb(ref.y, r.y, 48000);
        QS_INFO("block %4d: latency %d, SNR vs block 480 %.1f dB", bs, r.latency, snr);
        QS_CHECK(r.latency == ref.latency, "block %d: latency %d != %d", bs, r.latency, ref.latency);
        QS_CHECK(snr >= 60.0, "block %d: SNR %.1f dB < 60 dB", bs, snr);
    }
    return qsTestResult();
}
