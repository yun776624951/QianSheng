// All user-facing voice parameters. The X-macro keeps the struct, the preset
// serializer, the range checks and the UI in sync.
#pragma once
#include <cmath>

namespace qs {

// X(type, name, default, min, max). min/max is the accepted range (bools: 0/1). The ranges
// contain every UI slider range and every built-in preset value; anything that comes from a
// settings or preset file is clamped into them by sanitize() before it reaches the DSP.
#define QS_VOICE_PARAMS(X)                                                                   \
    /* ---- input & cleanup ---- */                                                          \
    X(float, inputGainDb, 0.0f, -30.0f, 40.0f)                                               \
    X(float, highpassHz, 80.0f, 0.0f, 250.0f)        /* 0 = off */                           \
    X(bool, denoise, true, 0, 1)                     /* RNNoise (changes latency) */         \
    X(float, denoiseMix, 1.0f, 0.0f, 1.0f)                                                   \
    X(bool, gate, true, 0, 1)                                                                \
    X(float, gateThresholdDb, -50.0f, -90.0f, -10.0f)                                        \
    X(float, gateReleaseMs, 150.0f, 5.0f, 2000.0f)                                           \
    X(bool, gateUseVad, true, 0, 1)                  /* keep the gate shut on non-speech */  \
    /* ---- voice ---- */                                                                    \
    X(bool, voiceOn, true, 0, 1)                     /* false = original voice */            \
    X(float, pitch, 0.0f, -24.0f, 24.0f)             /* semitones (when not adaptive) */     \
    X(bool, pitchAdaptive, false, 0, 1)              /* aim the median pitch at targetF0 */  \
    X(float, targetF0, 0.0f, 0.0f, 1000.0f)          /* Hz, 0 = unset */                     \
    X(float, formant, 1.0f, 0.6f, 1.7f)              /* spectral envelope ratio */           \
    X(float, expressiveness, 1.0f, 0.0f, 2.5f)       /* intonation scaling */                \
    X(float, breath, 0.0f, 0.0f, 1.0f)               /* aspiration noise */                  \
    X(bool, robot, false, 0, 1)                                                              \
    X(float, robotHz, 110.0f, 30.0f, 800.0f)                                                 \
    X(bool, autotune, false, 0, 1)                                                           \
    X(int, autotuneKey, 0, 0, 11)                                                            \
    X(int, autotuneScale, 0, 0, 4)                                                           \
    X(float, retuneMs, 25.0f, 0.0f, 1000.0f)                                                 \
    X(float, autotuneAmount, 1.0f, 0.0f, 1.0f)                                               \
    X(float, vibratoRate, 5.5f, 0.1f, 20.0f)                                                 \
    X(float, vibratoCents, 0.0f, 0.0f, 300.0f)                                               \
    X(float, dryMix, 0.0f, 0.0f, 1.0f)               /* blend in the original voice */       \
    /* ---- tone ---- */                                                                     \
    X(float, eqLowDb, 0.0f, -24.0f, 24.0f)                                                   \
    X(float, eqMidDb, 0.0f, -24.0f, 24.0f)                                                   \
    X(float, eqMidHz, 1500.0f, 100.0f, 10000.0f)                                             \
    X(float, eqHighDb, 0.0f, -24.0f, 24.0f)                                                  \
    /* ---- effects ---- */                                                                  \
    X(bool, distOn, false, 0, 1)                                                             \
    X(float, distDriveDb, 12.0f, 0.0f, 48.0f)                                                \
    X(float, distMix, 0.5f, 0.0f, 1.0f)                                                      \
    X(bool, ringOn, false, 0, 1)                                                             \
    X(float, ringHz, 60.0f, 1.0f, 4000.0f)                                                   \
    X(float, ringMix, 0.5f, 0.0f, 1.0f)                                                      \
    X(bool, crushOn, false, 0, 1)                                                            \
    X(float, crushBits, 8.0f, 2.0f, 16.0f)                                                   \
    X(float, crushDown, 4.0f, 1.0f, 64.0f)                                                   \
    X(float, crushMix, 1.0f, 0.0f, 1.0f)                                                     \
    X(bool, bandOn, false, 0, 1)                                                             \
    X(float, bandLowHz, 300.0f, 20.0f, 8000.0f)                                              \
    X(float, bandHighHz, 3400.0f, 100.0f, 20000.0f)                                          \
    X(bool, chorusOn, false, 0, 1)                                                           \
    X(float, chorusRate, 0.8f, 0.05f, 10.0f)                                                 \
    X(float, chorusDepthMs, 3.0f, 0.0f, 20.0f)                                               \
    X(float, chorusMix, 0.5f, 0.0f, 1.0f)                                                    \
    X(bool, echoOn, false, 0, 1)                                                             \
    X(float, echoMs, 280.0f, 1.0f, 1200.0f)                                                  \
    X(float, echoFeedback, 0.35f, 0.0f, 0.92f)                                               \
    X(float, echoMix, 0.3f, 0.0f, 1.0f)                                                      \
    X(bool, reverbOn, false, 0, 1)                                                           \
    X(float, reverbSize, 0.5f, 0.0f, 1.0f)                                                   \
    X(float, reverbDamp, 0.5f, 0.0f, 1.0f)                                                   \
    X(float, reverbMix, 0.25f, 0.0f, 1.0f)                                                   \
    /* ---- output ---- */                                                                   \
    X(bool, compOn, true, 0, 1)                                                              \
    X(float, compThresholdDb, -22.0f, -60.0f, 0.0f)                                          \
    X(float, compRatio, 3.0f, 1.0f, 20.0f)                                                   \
    X(bool, autoLevel, true, 0, 1)                   /* keep loudness close to the original */ \
    X(float, outputGainDb, 0.0f, -30.0f, 20.0f)

struct VoiceParams {
#define QS_DECLARE_PARAM(type, name, def, lo, hi) type name = def;
    QS_VOICE_PARAMS(QS_DECLARE_PARAM)
#undef QS_DECLARE_PARAM
};

// Calls f(name, member&) for every parameter.
template <class F>
void forEachParam(VoiceParams& p, F&& f) {
#define QS_VISIT_PARAM(type, name, def, lo, hi) f(#name, p.name);
    QS_VOICE_PARAMS(QS_VISIT_PARAM)
#undef QS_VISIT_PARAM
}

template <class F>
void forEachParam(const VoiceParams& p, F&& f) {
#define QS_VISIT_PARAM_C(type, name, def, lo, hi) f(#name, p.name);
    QS_VOICE_PARAMS(QS_VISIT_PARAM_C)
#undef QS_VISIT_PARAM_C
}

namespace detail {
inline void clampParam(float& v, float def, double lo, double hi) {
    if (!std::isfinite(v)) { v = def; return; }
    if (v < lo) v = (float)lo;
    else if (v > hi) v = (float)hi;
}
inline void clampParam(int& v, int, double lo, double hi) {
    if (v < (int)lo) v = (int)lo;
    else if (v > (int)hi) v = (int)hi;
}
inline void clampParam(bool&, bool, double, double) {}
}  // namespace detail

// Clamps every numeric parameter into its accepted range; non-finite values become the default.
inline void sanitize(VoiceParams& p) {
#define QS_SANITIZE_PARAM(type, name, def, lo, hi) detail::clampParam(p.name, (type)(def), (double)(lo), (double)(hi));
    QS_VOICE_PARAMS(QS_SANITIZE_PARAM)
#undef QS_SANITIZE_PARAM
}

// Calls f(name, min, max) for every numeric parameter (tests and UI checks).
template <class F>
void forEachParamRange(F&& f) {
#define QS_VISIT_RANGE(type, name, def, lo, hi) f(#name, (double)(lo), (double)(hi));
    QS_VOICE_PARAMS(QS_VISIT_RANGE)
#undef QS_VISIT_RANGE
}

}  // namespace qs
