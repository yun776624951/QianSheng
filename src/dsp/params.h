// All user-facing voice parameters. The X-macro keeps the struct, the preset
// serializer and the UI in sync.
#pragma once

namespace qs {

// X(type, name, default)
#define QS_VOICE_PARAMS(X)                                                                 \
    /* ---- input & cleanup ---- */                                                        \
    X(float, inputGainDb, 0.0f)       /* -20..+30 dB */                                    \
    X(float, highpassHz, 80.0f)       /* 0 = off */                                        \
    X(bool, denoise, true)            /* RNNoise (changes latency) */                      \
    X(float, denoiseMix, 1.0f)                                                             \
    X(bool, gate, true)                                                                    \
    X(float, gateThresholdDb, -50.0f)                                                      \
    X(float, gateReleaseMs, 150.0f)                                                        \
    X(bool, gateUseVad, true)         /* keep the gate shut on non-speech (keyboard) */    \
    /* ---- voice ---- */                                                                  \
    X(bool, voiceOn, true)            /* false = original voice */                         \
    X(float, pitch, 0.0f)             /* semitones (fallback when not adaptive) */         \
    X(bool, pitchAdaptive, false)     /* aim the median pitch at targetF0 */               \
    X(float, targetF0, 0.0f)          /* Hz */                                             \
    X(float, formant, 1.0f)           /* spectral envelope ratio */                        \
    X(float, expressiveness, 1.0f)    /* intonation scaling */                             \
    X(float, breath, 0.0f)            /* 0..1 aspiration noise */                          \
    X(bool, robot, false)                                                                  \
    X(float, robotHz, 110.0f)                                                              \
    X(bool, autotune, false)                                                               \
    X(int, autotuneKey, 0)                                                                 \
    X(int, autotuneScale, 0)                                                               \
    X(float, retuneMs, 25.0f)                                                              \
    X(float, autotuneAmount, 1.0f)                                                         \
    X(float, vibratoRate, 5.5f)                                                            \
    X(float, vibratoCents, 0.0f)                                                           \
    X(float, dryMix, 0.0f)            /* blend in the original voice */                    \
    /* ---- tone ---- */                                                                   \
    X(float, eqLowDb, 0.0f)                                                                \
    X(float, eqMidDb, 0.0f)                                                                \
    X(float, eqMidHz, 1500.0f)                                                             \
    X(float, eqHighDb, 0.0f)                                                               \
    /* ---- effects ---- */                                                                \
    X(bool, distOn, false)                                                                 \
    X(float, distDriveDb, 12.0f)                                                           \
    X(float, distMix, 0.5f)                                                                \
    X(bool, ringOn, false)                                                                 \
    X(float, ringHz, 60.0f)                                                                \
    X(float, ringMix, 0.5f)                                                                \
    X(bool, crushOn, false)                                                                \
    X(float, crushBits, 8.0f)                                                              \
    X(float, crushDown, 4.0f)                                                              \
    X(float, crushMix, 1.0f)                                                               \
    X(bool, bandOn, false)                                                                 \
    X(float, bandLowHz, 300.0f)                                                            \
    X(float, bandHighHz, 3400.0f)                                                          \
    X(bool, chorusOn, false)                                                               \
    X(float, chorusRate, 0.8f)                                                             \
    X(float, chorusDepthMs, 3.0f)                                                          \
    X(float, chorusMix, 0.5f)                                                              \
    X(bool, echoOn, false)                                                                 \
    X(float, echoMs, 280.0f)                                                               \
    X(float, echoFeedback, 0.35f)                                                          \
    X(float, echoMix, 0.3f)                                                                \
    X(bool, reverbOn, false)                                                               \
    X(float, reverbSize, 0.5f)                                                             \
    X(float, reverbDamp, 0.5f)                                                             \
    X(float, reverbMix, 0.25f)                                                             \
    /* ---- output ---- */                                                                 \
    X(bool, compOn, true)                                                                  \
    X(float, compThresholdDb, -22.0f)                                                      \
    X(float, compRatio, 3.0f)                                                              \
    X(bool, autoLevel, true)          /* keep loudness close to the original voice */      \
    X(float, outputGainDb, 0.0f)

struct VoiceParams {
#define QS_DECLARE_PARAM(type, name, def) type name = def;
    QS_VOICE_PARAMS(QS_DECLARE_PARAM)
#undef QS_DECLARE_PARAM
};

// Calls f(name, member&) for every parameter.
template <class F>
void forEachParam(VoiceParams& p, F&& f) {
#define QS_VISIT_PARAM(type, name, def) f(#name, p.name);
    QS_VOICE_PARAMS(QS_VISIT_PARAM)
#undef QS_VISIT_PARAM
}

template <class F>
void forEachParam(const VoiceParams& p, F&& f) {
#define QS_VISIT_PARAM_C(type, name, def) f(#name, p.name);
    QS_VOICE_PARAMS(QS_VISIT_PARAM_C)
#undef QS_VISIT_PARAM_C
}

}  // namespace qs
