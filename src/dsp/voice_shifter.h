// Pitch-synchronous overlap-add (TD-PSOLA) voice shifter with independent formant
// control, intonation scaling, auto-tune and vibrato.
//
// Two synthesis streams are produced and cross-faded by a voicing weight:
//   V (voiced):   pitch marks one period apart (YIN period refined by waveform
//                 correlation); asymmetric Hann grains between neighbouring marks are
//                 re-spaced at the target period. Pitch and formant ratios are independent:
//                 grains are resampled for pitch, then their cepstral envelope is warped.
//   U (unvoiced): time-aligned grains (75 % overlap) that only apply the formant ratio;
//                 used for consonants, breath and silence, so noise never gets "pitched".
// With all parameters at identity both streams reconstruct the input exactly.
#pragma once
#include <array>
#include <cstdint>
#include "common.h"
#include "pitch_tracker.h"

namespace qs {

enum class Scale : int { Chromatic = 0, Major = 1, Minor = 2, PentaMajor = 3, PentaMinor = 4 };

struct ShifterParams {
    float semitones = 0.0f;       // pitch shift, -24..+24
    float formant = 1.0f;         // spectral-envelope ratio, 0.65..1.6 (>1 = smaller/brighter)
    float expressiveness = 1.0f;  // intonation scaling around refF0: 0 = monotone, 1 = natural
    float refF0 = 0.0f;           // reference pitch for intonation scaling; 0 = running median
    bool robot = false;           // force a fixed pitch
    float robotHz = 110.0f;
    bool autotune = false;
    int key = 0;                  // 0 = C ... 11 = B
    int scale = 0;                // Scale
    float retuneMs = 25.0f;       // 0 = hard snap
    float autotuneAmount = 1.0f;  // 0..1
    float vibratoRate = 5.5f;     // Hz
    float vibratoCents = 0.0f;    // depth
    float unvoicedJitter = 1.0f;  // decorrelate noise grains when formant != 1 (0..1)
};

class VoiceShifter {
public:
    void prepare(float fs, bool lowLatency, float fminHz = 55.0f, float fmaxHz = 900.0f);
    void reset();
    int latency() const { return latency_; }
    void setParams(const ShifterParams& p) { p_ = p; }
    const ShifterParams& params() const { return p_; }
    void process(const float* in, float* out, int n);
    // Lightweight path when an external (AI) voice supplies the audio: keeps pitch meters,
    // voicing state, and calibration alive without running PSOLA grain synthesis or FFTs.
    void processTrackOnly(const float* in, int n);

    // Metering (written by the audio thread; plain floats are fine for display).
    float inputF0() const { return lastInF0_; }
    float outputF0() const { return lastOutF0_; }
    bool voiced() const { return vState_ == 1; }
    // octave-robust long-term pitch of the speaker (tracker histogram mode), else running median
    float medianF0() const { const float t = tracker_.speakerF0(); return t > 0.0f ? t : medianF0_; }
    void clearHistogram() { hist_.fill(0.0f); medianF0_ = 0.0f; }
    const PitchTracker& tracker() const { return tracker_; }

    // Diagnostics for tests.
    int64_t stalls() const { return stalls_; }
    int64_t voicedGrains() const { return voicedGrains_; }
    int64_t unvoicedGrains() const { return unvoicedGrains_; }

private:
    struct Mark {
        int64_t pos;
        float period;
        bool voiced;
    };

    struct Complex { float re = 0.0f, im = 0.0f; };
    static constexpr int kHannHalf = 1024;
    static constexpr int kFft = 2048;
    static constexpr int kCepstralKeep = 96;
    static constexpr int kMk = 1024;
    static constexpr int kMaxHold = 3;

    bool placeOneMark();
    int64_t refineMark(int64_t prevPos, int64_t pred, float T) const;
    int64_t peakNear(int64_t lo, int64_t hi) const;
    int nearestMark(double t) const;
    float mapF0(float f0in, float dtSec);
    void addGrainV(double inCenter, float lin, float rin, double outCenter, float pitchRatio, float formantRatio, float f0out, bool resetCep);
    void applyFormantCorrection(float pitchRatio, float formantRatio, float f0out, bool resetCep);
    void fft(std::array<Complex, kFft>& data, bool inverse) const;
    void addGrainU(double inCenter, float hin, double outCenter, float f, float gain);
    void runUnvoicedStream(int64_t outEnd);
    void runVoicedStream(int64_t outEnd);
    void resetSynthesisOnly();
    void updateHistogram(float f0);
    inline float hann(float u) const {  // u in (-1, 1): 0 at the ends, 1 in the middle
        if (!(u > -1.0f && u < 1.0f)) return 0.0f;
        const float x = (u + 1.0f) * (float)kHannHalf;
        const int i = (int)x;
        const float fr = x - (float)i;
        return hann_[(size_t)i] + fr * (hann_[(size_t)i + 1] - hann_[(size_t)i]);
    }
    Mark& markAt(int idx) { return mk_[(size_t)((mkHead_ + idx) & (kMk - 1))]; }
    const Mark& markAt(int idx) const { return mk_[(size_t)((mkHead_ + idx) & (kMk - 1))]; }
    void pushMark(const Mark& m);
    void popFrontMark() { mkHead_ = (mkHead_ + 1) & (kMk - 1); --mkCount_; }

    float fs_ = 48000.0f;
    int latency_ = 0;
    int hmax_ = 480;      // max right half-grain (input lookahead) for voiced grains
    int lmax_ = 576;      // max left half-grain (input) for voiced grains
    int loutMax_ = 645;   // max left half-grain on the output side
    int hu_ = 192;        // half-grain for the unvoiced stream
    int uStep_ = 120;     // timeline step while unvoiced
    float tMax_ = 873.0f, tMin_ = 53.0f;
    ShifterParams p_;
    float fV_ = 1.0f, fU_ = 1.0f;  // smoothed pitch ratio (V) and formant ratio (U)
    float formantV_ = 1.0f;        // smoothed formant ratio for voiced grains

    AbsRing in_, vacc_, uacc_, wacc_, vnorm_, unorm_;
    std::array<Complex, kFft> fft_{}, spectrum_{};
    std::array<float, kFft> logMag_{};
    std::array<float, kCepstralKeep + 1> cepSmooth_{};
    bool cepValid_ = false;
    std::array<uint16_t, kFft> bitRev_{};
    std::array<Complex, kFft / 2> twiddle_{};
    int64_t inPos_ = 0, outPos_ = 0;
    std::array<Mark, kMk> mk_{};
    int mkHead_ = 0, mkCount_ = 0;
    PitchTracker tracker_;
    std::vector<float> hann_;
    int holdCount_ = 0;
    Rng rng_;

    // unvoiced stream
    double uPos_ = 0.0;
    // voiced stream
    int vState_ = 0;           // 0 = unvoiced, 1 = inside a voiced segment
    double synPos_ = 0.0;      // next voiced grain centre (output time)
    double lastC_ = -1e18;     // centre of the last voiced grain
    double lastRout_ = 0.0;
    double scanFrom_ = -1e18;  // onset search starts after this input position
    int64_t lastMarkPos_ = 0;  // analysis mark used by the last voiced grain
    float lastRatio_ = 1.0f;   // pitch ratio used by the last voiced grain
    float lastPull_ = 0.0f;    // identity pull factor used by the last voiced grain
    bool pNextGuessed_ = false;  // last step used an estimated period (next mark unknown)
    bool wasTrackOnly_ = false;  // true after processTrackOnly(); the next process() resets synthesis and the pitch tracker

    float atCorr_ = 0.0f, vibPhase_ = 0.0f;
    float lastInF0_ = 0.0f, lastOutF0_ = 0.0f, medianF0_ = 0.0f;
    std::array<float, 256> hist_{};
    int histUpdates_ = 0;
    int64_t stalls_ = 0, voicedGrains_ = 0, unvoicedGrains_ = 0;
};

} // namespace qs
