#include "voice_engine.h"
#include <algorithm>
#include <array>

namespace qs {

namespace {
constexpr int kMaxChunk = 1024;
}

CalibrationResult robustPitchStats(std::vector<float>& f) {
    CalibrationResult r;
    if (f.size() < 20) return r;
    constexpr int kBins = 224, kPerOct = 48;
    constexpr float kBase = 40.0f;
    std::array<float, kBins> hist{};
    for (float v : f) {
        if (v <= 0.0f) continue;
        const int b = (int)std::lround(kPerOct * std::log2(v / kBase));
        if (b >= 0 && b < kBins) hist[(size_t)b] += 1.0f;
    }
    int best = -1;
    float bestV = -1.0f;
    for (int i = 0; i < kBins; ++i) {
        float v = 0.0f;  // triangular smoothing over +-1.5 semitones
        for (int k = -6; k <= 6; ++k) {
            const int j = i + k;
            if (j >= 0 && j < kBins) v += hist[(size_t)j] * (float)(7 - std::abs(k));
        }
        if (v > bestV) { bestV = v; best = i; }
    }
    if (best < 0) return r;
    const float mode = kBase * std::exp2((float)best / (float)kPerOct);
    const size_t total = f.size();
    size_t n = 0, agree = 0;
    for (size_t i = 0; i < total; ++i) {
        float v = f[i];
        if (v <= 0.0f) continue;
        const float d = std::log2(v / mode);
        if (std::fabs(d) <= 0.5f) ++agree;                   // within +-6 semitones of the mode
        if (std::fabs(d - 1.0f) <= 0.25f) v *= 0.5f;          // almost exactly an octave up: error
        else if (std::fabs(d + 1.0f) <= 0.25f) v *= 2.0f;     // almost exactly an octave down: error
        else if (std::fabs(d) > 1.0f) continue;               // far outlier
        f[n++] = v;
    }
    f.resize(n);
    if (n < 10) return r;
    std::sort(f.begin(), f.end());
    r.medianF0 = f[n / 2];
    r.p10 = f[n / 10];
    r.p90 = f[n * 9 / 10];
    r.confidence = (float)agree / (float)total;
    r.valid = true;
    return r;
}

void VoiceEngine::prepare(int blockSize, bool lowLatency, bool denoise) {
    blockSize_ = std::max(1, blockSize);
    lowLatency_ = lowLatency;
    denoiseActive_ = denoise;
    const float fs = kFs;
    den_.prepare(blockSize_);
    gate_.prepare(fs);
    // Low-latency mode raises the pitch floor (shorter grains); 70 Hz still covers most voices.
    shifter_.prepare(fs, lowLatency, lowLatency ? 70.0f : 55.0f, 900.0f);
    // long enough to align the dry path with an external (AI) voice as well
    dryLine_.init(std::max(shifter_.latency(), kMaxExternalLatency) + 16);
    breath_.prepare(fs);
    eq_.prepare(fs);
    dist_.prepare(fs);
    ring_.prepare(fs);
    band_.prepare(fs);
    chorus_.prepare(fs);
    echo_.prepare(fs);
    reverb_.prepare(fs);
    comp_.prepare(fs);
    limiter_.prepare(fs);
    limiter_.setCeilingDb(-1.0f);
    buf_.assign(kMaxChunk, 0.0f);
    wet_.assign(kMaxChunk, 0.0f);
    dry_.assign(kMaxChunk, 0.0f);
    lvlCoef_ = onePoleCoef(0.35f, fs);
    calF0_.reserve(8192);
    calLvl_.reserve(8192);
    hpHz_ = -1.0f;
    setParams(p_);
    reset();
}

void VoiceEngine::reset() {
    hp1_.reset();
    hp2_.reset();
    den_.reset();
    gate_.reset();
    shifter_.reset();
    dryLine_.clear();
    breath_.reset();
    eq_.reset();
    dist_.reset();
    ring_.reset();
    crush_.reset();
    band_.reset();
    chorus_.reset();
    echo_.reset();
    reverb_.reset();
    comp_.reset();
    limiter_.reset();
    inGain_.reset(dbToGain(p_.inputGainDb));
    outGain_.reset(dbToGain(p_.outputGainDb));
    bypass_.reset(p_.voiceOn ? 0.0f : 1.0f);
    dryMix_.reset(p_.dryMix);
    voicedW_ = 0.0f;
    lvlIn_ = lvlOut_ = 0.0f;
    autoGain_ = 1.0f;
    m_ = EngineMeters{};
}

float VoiceEngine::effectiveSemitones() const {
    if (p_.pitchAdaptive && p_.targetF0 > 0.0f && userF0_ > 0.0f)
        return clampv(12.0f * std::log2(p_.targetF0 / userF0_), -24.0f, 24.0f);
    return p_.pitch;
}

void VoiceEngine::applyShifterParams() {
    ShifterParams sp;
    sp.semitones = effectiveSemitones();
    sp.formant = clampv(p_.formant, 0.6f, 1.7f);
    sp.expressiveness = clampv(p_.expressiveness, 0.0f, 2.5f);
    sp.refF0 = userF0_;
    sp.robot = p_.robot;
    sp.robotHz = p_.robotHz;
    sp.autotune = p_.autotune;
    sp.key = p_.autotuneKey;
    sp.scale = p_.autotuneScale;
    sp.retuneMs = p_.retuneMs;
    sp.autotuneAmount = p_.autotuneAmount;
    sp.vibratoRate = p_.vibratoRate;
    sp.vibratoCents = p_.vibratoCents;
    shifter_.setParams(sp);
}

void VoiceEngine::setParams(const VoiceParams& in) {
    // Everything downstream (and reset()) works on the clamped copy, so values from a damaged
    // settings file or an imported preset can never produce NaN/Inf coefficients.
    p_ = in;
    sanitize(p_);
    const VoiceParams& p = p_;
    const int ramp = (int)(0.01f * kFs);
    inGain_.set(dbToGain(clampv(p.inputGainDb, -30.0f, 40.0f)), ramp);
    outGain_.set(dbToGain(clampv(p.outputGainDb, -30.0f, 20.0f)), ramp);
    bypass_.set(p.voiceOn ? 0.0f : 1.0f, (int)(0.03f * kFs));
    dryMix_.set(clampv(p.dryMix, 0.0f, 1.0f), ramp);
    if (p.highpassHz != hpHz_) {
        hpHz_ = p.highpassHz;
        if (hpHz_ > 10.0f) {
            hp1_.highpass(kFs, hpHz_, 0.5412);
            hp2_.highpass(kFs, hpHz_, 1.3066);
        }
    }
    gate_.set(p.gateThresholdDb, -80.0f, p.gateReleaseMs);
    eq_.set(p.eqLowDb, p.eqMidDb, p.eqMidHz, p.eqHighDb);
    dist_.set(p.distDriveDb);
    ring_.set(p.ringHz);
    crush_.set(p.crushBits, p.crushDown);
    band_.set(p.bandLowHz, std::max(p.bandHighHz, p.bandLowHz * 1.5f));
    chorus_.set(p.chorusRate, p.chorusDepthMs);
    echo_.set(p.echoMs, p.echoFeedback);
    reverb_.set(p.reverbSize, p.reverbDamp);
    if (wasChorusOn_ && !p.chorusOn) chorus_.reset();
    if (wasEchoOn_ && !p.echoOn) echo_.reset();
    if (wasReverbOn_ && !p.reverbOn) reverb_.reset();
    wasChorusOn_ = p.chorusOn;
    wasEchoOn_ = p.echoOn;
    wasReverbOn_ = p.reverbOn;
    comp_.set(p.compThresholdDb, p.compRatio, 0.0f);
    applyShifterParams();
}

void VoiceEngine::resetAfterNonFinite() {
    hp1_.reset();
    hp2_.reset();
    gate_.reset();
    shifter_.reset();
    dryLine_.clear();
    breath_.reset();
    eq_.reset();
    dist_.reset();
    ring_.reset();
    crush_.reset();
    band_.reset();
    chorus_.reset();
    echo_.reset();
    reverb_.reset();
    comp_.reset();
    limiter_.reset();
    voicedW_ = 0.0f;
    lvlIn_ = lvlOut_ = 0.0f;
    autoGain_ = 1.0f;
    ++m_.nonFiniteResets;
}

int VoiceEngine::latencySamples() const {
    const ExternalVoice* ext = ext_.load(std::memory_order_acquire);
    const int voice = ext ? clampv(ext->latencySamples(), 0, kMaxExternalLatency) : shifter_.latency();
    return (denoiseActive_ ? den_.latency() : 0) + voice + limiter_.latency();
}

void VoiceEngine::startCalibration(float voicedSeconds) {
    calF0_.clear();
    calLvl_.clear();
    calVoicedSamples_ = 0;
    calTargetSamples_ = clampv((int)(voicedSeconds * kFs), (int)(0.5f * kFs), (int)(60.0f * kFs));
    cal_ = CalibrationResult{};
    calActive_ = true;
}

float VoiceEngine::calibrationProgress() const {
    if (!calActive_) return cal_.valid ? 1.0f : 0.0f;
    return clampv((float)calVoicedSamples_ / (float)std::max(1, calTargetSamples_), 0.0f, 0.999f);
}

void VoiceEngine::process(const float* in, float* out, int n, const float* sfx) {
    DenormalGuard dg;
    int off = 0;
    float maxInPeak = 0.0f, maxOutPeak = 0.0f;
    while (off < n) {
        const int len = std::min(kMaxChunk, n - off);
        const float* x = in + off;
        float* y = out + off;
        const float* s = sfx ? sfx + off : nullptr;

        float inPeak = 0.0f;
        bool nonFiniteIn = false;
        double blockEnergy = 0.0;
        const bool hp = hpHz_ > 10.0f;
        for (int i = 0; i < len; ++i) {
            float raw = x[i];
            if (!std::isfinite(raw)) { raw = 0.0f; nonFiniteIn = true; }
            float v = raw * inGain_.next();
            if (hp) v = hp2_.process(hp1_.process(v));
            buf_[(size_t)i] = v;
            inPeak = std::max(inPeak, std::fabs(v));
        }
        if (denoiseActive_) {
            den_.setMix(p_.denoiseMix);
            den_.process(buf_.data(), len);
            m_.vad = den_.vad();
        } else {
            m_.vad = 0.0f;
        }
        const bool vadOk = !(p_.gateUseVad && denoiseActive_) || den_.vad() > 0.2f;
        if (p_.gate) {
            for (int i = 0; i < len; ++i) buf_[(size_t)i] = gate_.process(buf_[(size_t)i], vadOk);
            m_.gateOpen = gate_.isOpen();
        } else {
            m_.gateOpen = true;
        }
        for (int i = 0; i < len; ++i) blockEnergy += (double)buf_[(size_t)i] * buf_[(size_t)i];

        ExternalVoice* ext = ext_.load(std::memory_order_acquire);
        // The latency is read before process(): the voice may be detached (and its owner gone) while
        // it runs, so nothing below may dereference ext any more.
        const int Ls = ext ? clampv(ext->latencySamples(), 0, kMaxExternalLatency) : shifter_.latency();
        if (ext) {
            // Skip full PSOLA + 2048-pt FFT synthesis while an external (AI) voice supplies audio;
            // only keep pitch tracking alive for UI meters and voice calibration.
            shifter_.processTrackOnly(buf_.data(), len);
            ext->process(buf_.data(), wet_.data(), len);
        } else {
            shifter_.process(buf_.data(), wet_.data(), len);
        }
        for (int i = 0; i < len; ++i) dry_[(size_t)i] = dryLine_.process(buf_[(size_t)i], Ls);

        const float vTarget = shifter_.voiced() ? 1.0f : 0.0f;
        const float vCoef = 1.0f - onePoleCoef(0.01f, kFs);
        float outPeak = 0.0f;
        bool nonFinite = false;
        for (int i = 0; i < len; ++i) {
            const float d = dry_[(size_t)i];
            // An AI voice never gets the original voice blended in: it would reach the other side
            // while the AI is loading or late (the bypass switch below is the user's explicit choice).
            const float dm = dryMix_.next();
            float v = wet_[(size_t)i] + (ext ? 0.0f : dm) * d;
            voicedW_ += (vTarget - voicedW_) * vCoef;
            if (!ext) {  // the PSOLA voices' colour; an AI voice is used as delivered
                if (p_.breath > 0.001f) v = breath_.process(v, p_.breath, voicedW_);
                v = eq_.process(v);
                if (p_.distOn) { const float e = dist_.process(v); v += p_.distMix * (e - v); }
                if (p_.ringOn) { const float e = ring_.process(v); v += p_.ringMix * (e - v); }
                if (p_.crushOn) { const float e = crush_.process(v); v += p_.crushMix * (e - v); }
                if (p_.bandOn) v = band_.process(v);
                if (p_.chorusOn) { const float e = chorus_.process(v); v += p_.chorusMix * (e - v); }
                if (p_.echoOn) v += p_.echoMix * echo_.process(v);
                if (p_.reverbOn) v += p_.reverbMix * reverb_.process(v);
            }

            // "Voice off" cross-fades to the original (time-aligned) voice.
            const float b = bypass_.next();
            float o = v + b * (d - v);
            if (p_.compOn) o = comp_.process(o);

            if (p_.autoLevel) {
                // Match the loudness of the original voice while someone is speaking.
                if (m_.gateOpen && voicedW_ > 0.5f) {
                    lvlIn_ = d * d + lvlCoef_ * (lvlIn_ - d * d);
                    lvlOut_ = o * o + lvlCoef_ * (lvlOut_ - o * o);
                }
                if ((i & 63) == 0 && lvlIn_ > 1e-7f && lvlOut_ > 1e-7f) {
                    const float target = clampv(std::sqrt(lvlIn_ / lvlOut_), 0.5f, 2.0f);
                    autoGain_ += (target - autoGain_) * 0.004f;
                }
            } else {
                autoGain_ += (1.0f - autoGain_) * 0.01f;
            }
            o *= autoGain_ * outGain_.next();
            if (s) o += s[i];
            o = limiter_.process(o);
            if (!std::isfinite(o)) nonFinite = true;
            y[i] = o;
            outPeak = std::max(outPeak, std::fabs(o));
        }
        if (nonFinite || nonFiniteIn) {
            // A NaN/Inf would otherwise stay in the filter states forever: silence this chunk
            // and start the chain afresh (no allocation; input was sanitized before RNNoise).
            if (nonFinite) {
                std::fill(y, y + len, 0.0f);
                outPeak = 0.0f;
            }
            resetAfterNonFinite();
        }

        maxInPeak = std::max(maxInPeak, inPeak);
        maxOutPeak = std::max(maxOutPeak, outPeak);
        m_.inPeakDb = gainToDb(maxInPeak);
        m_.outPeakDb = gainToDb(maxOutPeak);
        m_.voiced = shifter_.voiced();
        m_.inF0 = m_.voiced ? shifter_.inputF0() : 0.0f;
        m_.outF0 = m_.voiced && !ext ? shifter_.outputF0() : 0.0f;  // unknown for an external voice
        m_.medianF0 = shifter_.medianF0();
        m_.gainReductionDb = limiter_.gainReductionDb();
        m_.autoLevelDb = gainToDb(autoGain_);

        if (calActive_) {
            if (m_.gateOpen && shifter_.voiced() && shifter_.inputF0() > 0.0f) {
                calVoicedSamples_ += len;
                if (calF0_.size() < calF0_.capacity()) {
                    calF0_.push_back(shifter_.inputF0());
                    calLvl_.push_back(10.0f * std::log10((float)(blockEnergy / len) + 1e-12f));
                }
            }
            if (calVoicedSamples_ >= calTargetSamples_ || calF0_.size() >= calF0_.capacity()) {
                // in place: no allocation on the audio thread
                std::vector<float>& l = calLvl_;
                std::sort(l.begin(), l.end());
                const float lvl = l.empty() ? -120.0f : l[l.size() / 2];
                cal_ = robustPitchStats(calF0_);
                cal_.speechLevelDb = lvl;
                calActive_ = false;
            }
        }
        off += len;
    }
}

}  // namespace qs
