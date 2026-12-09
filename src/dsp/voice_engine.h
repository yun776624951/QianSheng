// Complete processing chain:
//   input gain -> high-pass -> RNNoise -> gate -> PSOLA voice shifter (+ dry blend)
//   -> breath -> EQ -> effects -> compressor -> auto level -> (+ soundboard) -> limiter
#pragma once
#include <atomic>
#include <vector>
#include "biquad.h"
#include "common.h"
#include "denoise.h"
#include "effects.h"
#include "external_voice.h"
#include "params.h"
#include "voice_shifter.h"

namespace qs {

struct EngineMeters {
    float inPeakDb = -120.0f;
    float outPeakDb = -120.0f;
    float inF0 = 0.0f;       // Hz, 0 when unvoiced
    float outF0 = 0.0f;
    float medianF0 = 0.0f;   // running median of the input pitch
    float vad = 0.0f;
    bool gateOpen = false;
    bool voiced = false;
    float gainReductionDb = 0.0f;
    float autoLevelDb = 0.0f;
    unsigned nonFiniteResets = 0;  // chunks where a NaN/Inf was caught and the chain was reset
};

struct CalibrationResult {
    bool valid = false;
    float medianF0 = 0.0f, p10 = 0.0f, p90 = 0.0f;
    float speechLevelDb = -120.0f;  // median RMS of voiced 10 ms blocks (after input gain)
    float confidence = 0.0f;        // share of frames that agreed with the main pitch cluster (0..1)
};

// Octave-robust pitch statistics: mode of the log-pitch histogram, octave errors folded back
// onto it, outliers dropped. Reorders/shrinks `f` in place (no allocation).
CalibrationResult robustPitchStats(std::vector<float>& f);

class VoiceEngine {
public:
    static constexpr float kFs = 48000.0f;

    // blockSize: typical host block size (480 recommended); structural settings need a re-prepare.
    void prepare(int blockSize, bool lowLatency, bool denoise);
    void reset();
    void setParams(const VoiceParams& p);
    const VoiceParams& params() const { return p_; }
    // Calibrated speaking pitch of the user (Hz, 0 = unknown).
    void setUserF0(float hz) { userF0_ = hz; applyShifterParams(); }
    // in/out may alias. sfx (optional) is mixed after the voice chain, before the limiter.
    void process(const float* in, float* out, int n, const float* sfx = nullptr);

    // Attach/detach an external voice (the AI worker); any thread, takes effect at the next chunk.
    // While attached, breath/EQ/effects are skipped (they are tuned for the PSOLA voices), the
    // "blend original" amount is ignored (privacy: the original voice must not leak while the AI
    // is loading or late), outF0 reads 0, and the PSOLA shifter keeps running only for the pitch
    // meters and the voice measurement. The object must outlive its attachment.
    void setExternalVoice(ExternalVoice* v) { ext_.store(v, std::memory_order_release); }
    bool externalVoice() const { return ext_.load(std::memory_order_acquire) != nullptr; }
    static constexpr int kMaxExternalLatency = 96000;  // 2 s: dry-path alignment limit

    int latencySamples() const;
    float latencyMs() const { return (float)latencySamples() * 1000.0f / kFs; }
    bool lowLatency() const { return lowLatency_; }
    bool denoiseActive() const { return denoiseActive_; }
    const EngineMeters& meters() const { return m_; }

    void startCalibration(float voicedSeconds);
    void cancelCalibration() { calActive_ = false; }
    float calibrationProgress() const;  // 0..1, 1 when finished
    CalibrationResult calibrationResult() const { return cal_; }
    bool calibrating() const { return calActive_; }

private:
    void applyShifterParams();
    float effectiveSemitones() const;
    void resetAfterNonFinite();

    VoiceParams p_;
    bool lowLatency_ = false, denoiseActive_ = true;
    int blockSize_ = 480;
    float userF0_ = 0.0f;

    Biquad hp1_, hp2_;
    DcBlocker dc_;
    float hpHz_ = -1.0f;
    bool wasChorusOn_ = false, wasEchoOn_ = false, wasReverbOn_ = false;
    Denoiser den_;
    NoiseGate gate_;
    VoiceShifter shifter_;
    DelayLine dryLine_;
    Breath breath_;
    ToneEq eq_;
    Distortion dist_;
    RingMod ring_;
    BitCrusher crush_;
    BandFilter band_;
    Chorus chorus_;
    Echo echo_;
    Reverb reverb_;
    Compressor comp_;
    Limiter limiter_;

    std::vector<float> buf_, wet_, dry_;
    std::atomic<ExternalVoice*> ext_{nullptr};
    SmoothedValue inGain_, outGain_, bypass_, dryMix_;
    float voicedW_ = 0.0f;
    // auto level
    float lvlIn_ = 0.0f, lvlOut_ = 0.0f, autoGain_ = 1.0f;
    float lvlCoef_ = 0.0f;

    EngineMeters m_;

    // calibration
    bool calActive_ = false;
    int calTargetSamples_ = 0;
    int calVoicedSamples_ = 0;
    std::vector<float> calF0_, calLvl_;
    CalibrationResult cal_;
};

}  // namespace qs
