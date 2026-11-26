// Streaming YIN pitch tracker with continuity-aware octave correction.
#pragma once
#include <array>
#include "biquad.h"
#include "common.h"

namespace qs {

struct PitchEstimate {
    int64_t center = 0;      // absolute full-rate sample index of the evidence centre
    int64_t end = 0;         // absolute full-rate index where the analysis window ended
    float period = 0.0f;     // in full-rate samples (0 = unknown)
    float aperiodicity = 1;  // YIN CMND value at the chosen lag (0 = perfectly periodic)
    float rmsDb = -120.0f;   // level of the analysis window
    float altLong = 0.0f;    // period of the dip near 2x the chosen lag (0 = none), full-rate samples
    float altShort = 0.0f;   // period of the dip near 1/2 the chosen lag (0 = none)
    bool voiced = false;
};

class PitchTracker {
public:
    void prepare(float fs);
    void reset();
    void setRange(float fminHz, float fmaxHz);
    void setVoicingThreshold(float t) { voicingThr_ = t; }
    void setMinLevelDb(float db) { minLevelDb_ = db; }
    // tuning hooks (tests)
    void setSelection(float marginAbs, float marginRel, float contW, float contTie) {
        marginAbs_ = marginAbs; marginRel_ = marginRel; contW_ = contW; contTie_ = contTie;
    }
    void setContextSpanMs(float ms) { ctxSpan_ = (int64_t)std::lround(ms * 0.001f * fs_); }
    void setSpeakerPriorWeight(float w) { refW_ = w; }
    // Long-term typical pitch of this speaker (mode of an octave-robust histogram), 0 = unknown.
    float speakerF0() const;
    float minHz() const { return fmin_; }
    float maxHz() const { return fmax_; }

    // Feed consecutive samples (absolute indices continue from the previous call).
    void push(const float* x, int n);

    const PitchEstimate& latest() const { return hist_[(size_t)((head_ + kHist - 1) % kHist)]; }
    // Estimate whose centre is closest to t, using only estimates whose analysis window
    // ended at or before `availableUntil` (keeps decisions independent of block size).
    PitchEstimate at(int64_t t, int64_t availableUntil) const;
    float noiseFloorDb() const { return noiseFloorDb_; }

private:
    void analyse();
    int localMin(int tau) const;
    void addToSpeakerHistogram(float tauD);

    static constexpr int kD = 4;      // decimation factor (48 kHz -> 12 kHz)
    static constexpr int kHist = 256; // estimate history (~0.6 s at 2.5 ms hop)

    float fs_ = 48000.0f, fsd_ = 12000.0f;
    float fmin_ = 55.0f, fmax_ = 900.0f;
    Biquad aa1_, aa2_;
    AbsRing dbuf_;
    int64_t n_ = 0;   // full-rate samples seen
    int64_t nd_ = 0;  // decimated samples written
    int hopD_ = 30, sinceHop_ = 0;
    int tauMin_ = 13, tauMax_ = 218, W_ = 120;
    std::vector<float> seg_, d_, cm_;
    std::array<PitchEstimate, kHist> hist_{};
    int head_ = 0, count_ = 0;
    float prevTau_ = 0.0f;
    int prevAge_ = 1000;
    float voicingThr_ = 0.30f;
    float marginAbs_ = 0.04f, marginRel_ = 0.25f, contW_ = 0.10f, contTie_ = 0.06f, refW_ = 0.08f;
    static constexpr int kBins = 224, kBinsPerOct = 48;
    static constexpr float kHistBaseHz = 40.0f;
    std::array<float, kBins> lhist_{};
    float lhMass_ = 0.0f, refTau_ = 0.0f;  // refTau_ in decimated samples
    int lhTick_ = 0;
    int64_t ctxSpan_ = 1920;
    float minLevelDb_ = -68.0f;
    float noiseFloorDb_ = -75.0f;
    float med_[3] = {0, 0, 0};
    int medCount_ = 0;
};

} // namespace qs
