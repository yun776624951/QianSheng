// Test signals and measurements shared by the DSP tests (ported from the 2026-11 review
// harness, docs/review-2026-11/evidence/qs_tests.cpp). The pitch estimator here is an
// independent normalised-autocorrelation implementation: it shares no code with the YIN tracker.
#pragma once
#include <cstdint>
#include <vector>
#include "dsp/params.h"
#include "dsp/voice_engine.h"

namespace qstest {

constexpr float kFs = 48000.0f;

struct Signal {
    std::vector<float> x;
    std::vector<float> f0;  // per-sample truth, 0 = unvoiced
};

// Repeating phrase (silence, /a/ glide, /s/, /i/ with vibrato, gap, /u/ fall) with a -66 dBFS
// noise floor. female = formants x1.15 (use with a ~210 Hz base).
Signal makeVoice(float baseF0, double seconds, uint32_t seed, bool female = false);
std::vector<float> highpass4(const std::vector<float>& x, float hz);

float nacfF0(const std::vector<float>& x, long center, float fmin = 55.0f, float fmax = 1000.0f);
std::vector<float> f0Track(const std::vector<float>& y);
float median(std::vector<float> v);

struct RenderResult {
    std::vector<float> y;  // latency-compensated, same length as the input
    int latency = 0;
    double rtf = 0.0;
    size_t nonFinite = 0;
    float peak = 0.0f;
};
RenderResult render(const std::vector<float>& x, const qs::VoiceParams& p, float userF0, int block = 480, bool lowLat = false,
                    bool denoise = true, int declaredBlock = -1);
qs::VoiceParams neutralParams();  // every stage at identity, gate/denoise/comp/autolevel off

double rmsDb(const std::vector<float>& v);
double snrDb(const std::vector<float>& ref, const std::vector<float>& y, size_t from);
int bestLag(const std::vector<float>& a, const std::vector<float>& b, int maxLag);
float calibrate(const std::vector<float>& x, qs::CalibrationResult* out = nullptr);

struct PitchStats {
    size_t frames = 0;
    float medCents = 0, within50 = 0, octaveErr = 0, unvoicedOut = 0;
};
PitchStats pitchVsTruth(const Signal& s, const std::vector<float>& y, float semis);

}  // namespace qstest
