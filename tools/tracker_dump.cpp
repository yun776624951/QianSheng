// Dump PitchTracker estimates (time, f0, voiced, aperiodicity, level).
// usage: tracker_dump in.wav [fminHz] [lookaheadMs]
//   lookaheadMs = 0: raw latest() estimate every 10 ms
//   lookaheadMs > 0: what the shifter sees: at(t, t + lookahead) every 5 ms (with octave repair)
// Tuning env vars (tests only): TR_MA TR_MR TR_CW TR_CT TR_CTX TR_VT TR_ML
#include <cstdio>
#include <cstdlib>
#include "../src/dsp/pitch_tracker.h"
#include "wav_io.h"

static float envf(const char* k, float d) {
    const char* v = std::getenv(k);
    return v ? (float)std::atof(v) : d;
}

int main(int argc, char** argv) {
    if (argc < 2) return 1;
    wav::Audio a;
    if (!wav::read(argv[1], a)) return 1;
    qs::PitchTracker t;
    t.prepare(48000.0f);
    t.setRange(argc > 2 ? (float)atof(argv[2]) : 55.0f, 900.0f);
    const float look = argc > 3 ? (float)atof(argv[3]) : 0.0f;
    t.setSelection(envf("TR_MA", 0.04f), envf("TR_MR", 0.25f), envf("TR_CW", 0.10f), envf("TR_CT", 0.06f));
    t.setContextSpanMs(envf("TR_CTX", 40.0f));
    t.setSpeakerPriorWeight(envf("TR_RW", 0.08f));
    t.setVoicingThreshold(envf("TR_VT", 0.30f));
    t.setMinLevelDb(envf("TR_ML", -68.0f));
    std::vector<float> x(a.frames());
    for (size_t i = 0; i < x.size(); ++i) x[i] = a.data[i * a.channels];
    const size_t step = look > 0.0f ? 240 : 480;
    const int64_t L = (int64_t)(look * 48.0f);
    for (size_t i = 0; i + step <= x.size(); i += step) {
        t.push(&x[i], (int)step);
        const int64_t n = (int64_t)(i + step);
        const qs::PitchEstimate e = look > 0.0f ? t.at(n - L, n) : t.latest();
        std::printf("%.4f %.2f %d %.3f %.1f\n", e.center / 48000.0, e.period > 0 ? 48000.0 / e.period : 0.0, e.voiced ? 1 : 0,
                    e.aperiodicity, e.rmsDb);
    }
    return 0;
}
