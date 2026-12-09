// Post-processing effects and dynamics used by the voice engine.
#pragma once
#include <array>
#include "biquad.h"
#include "common.h"

namespace qs {

// ---------------------------------------------------------------- noise gate
class NoiseGate {
public:
    void prepare(float fs) {
        fs_ = fs;
        envCoef_ = onePoleCoef(0.005f, fs);
        attackCoef_ = onePoleCoef(0.002f, fs);
        holdSamples_ = (int)(0.12f * fs);
        reset();
    }
    void reset() { env_ = 0.0f; gain_ = 0.0f; hold_ = 0; open_ = false; }
    void set(float thresholdDb, float rangeDb, float releaseMs) {
        thr_ = dbToGain(thresholdDb);
        thrClose_ = dbToGain(thresholdDb - 6.0f);
        floor_ = dbToGain(rangeDb);
        releaseCoef_ = onePoleCoef(std::max(releaseMs, 5.0f) * 0.001f, fs_);
    }
    // vadOk: external voice-activity decision (true if unknown)
    inline float process(float x, bool vadOk) {
        const float e = x * x;
        env_ = e + envCoef_ * (env_ - e);
        const float lvl = std::sqrt(env_);
        if (lvl > thr_ && vadOk) { open_ = true; hold_ = holdSamples_; }
        else if (lvl < thrClose_ || !vadOk) { if (hold_ > 0) --hold_; else open_ = false; }
        else if (hold_ > 0) { --hold_; }
        const float target = open_ ? 1.0f : floor_;
        const float c = target > gain_ ? attackCoef_ : releaseCoef_;
        gain_ = target + c * (gain_ - target);
        return x * gain_;
    }
    bool isOpen() const { return open_; }
    float levelDb() const { return gainToDb(std::sqrt(env_)); }

private:
    float fs_ = 48000.0f, envCoef_ = 0, attackCoef_ = 0, releaseCoef_ = 0;
    float thr_ = 0.003f, thrClose_ = 0.0015f, floor_ = 0.0001f;
    float env_ = 0, gain_ = 0;
    int hold_ = 0, holdSamples_ = 0;
    bool open_ = false;
};

// ---------------------------------------------------------------- compressor
class Compressor {
public:
    void prepare(float fs) {
        envCoef_ = onePoleCoef(0.010f, fs);
        attack_ = onePoleCoef(0.004f, fs);
        release_ = onePoleCoef(0.120f, fs);
        reset();
    }
    void reset() { env_ = 0.0f; gr_ = 1.0f; }
    void set(float thresholdDb, float ratio, float makeupDb) {
        thrDb_ = thresholdDb;
        slope_ = 1.0f - 1.0f / std::max(ratio, 1.0f);
        makeup_ = dbToGain(makeupDb);
    }
    inline float process(float x) {
        const float e = x * x;
        env_ = e + envCoef_ * (env_ - e);
        const float lvlDb = 10.0f * std::log10(env_ + 1e-12f);
        const float over = lvlDb - thrDb_;
        // soft knee (6 dB)
        float grDb = 0.0f;
        if (over > 3.0f) grDb = -slope_ * over;
        else if (over > -3.0f) grDb = -slope_ * (over + 3.0f) * (over + 3.0f) / 12.0f;
        const float target = dbToGain(grDb);
        const float c = target < gr_ ? attack_ : release_;
        gr_ = target + c * (gr_ - target);
        return x * gr_ * makeup_;
    }
    float gainReductionDb() const { return gainToDb(gr_); }

private:
    float envCoef_ = 0, attack_ = 0, release_ = 0;
    float thrDb_ = -18.0f, slope_ = 0.66f, makeup_ = 1.0f;
    float env_ = 0, gr_ = 1;
};

// ---------------------------------------------------------------- look-ahead peak limiter
class Limiter {
public:
    void prepare(float fs) {
        look_ = std::max(1, (int)(0.0015f * fs));
        ring_.init((size_t)look_ * 4 + 8);
        release_ = onePoleCoef(0.060f, fs);
        attack_ = onePoleCoef((float)look_ / 3.0f / fs, fs);
        reset();
    }
    void reset() { ring_.clear(); pos_ = 0; gain_ = 1.0f; peakHold_ = 0.0f; holdLeft_ = 0; }
    void setCeilingDb(float db) { ceil_ = dbToGain(db); }
    int latency() const { return look_; }
    inline float process(float x) {
        ring_[pos_] = x;
        // peak of the look-ahead window, tracked with a hold so it decays only after it leaves
        const float a = std::fabs(x);
        if (a >= peakHold_) { peakHold_ = a; holdLeft_ = look_; }
        else if (--holdLeft_ <= 0) {
            float m = 0.0f;
            int bestAge = 0;
            for (int k = 0; k < look_; ++k) {
                const float v = std::fabs(ring_[pos_ - k]);
                if (v >= m) { m = v; bestAge = k; }
            }
            peakHold_ = m;
            holdLeft_ = std::max(1, look_ - bestAge);
        }
        const float need = peakHold_ > ceil_ ? ceil_ / peakHold_ : 1.0f;
        // fast attack within the look-ahead window, slow release
        gain_ = need + (need < gain_ ? attack_ : release_) * (gain_ - need);
        const float y = ring_[pos_ - look_] * gain_;
        ++pos_;
        return clampv(y, -ceil_, ceil_);
    }
    float gainReductionDb() const { return gainToDb(gain_); }

private:
    AbsRing ring_;
    int64_t pos_ = 0;
    int look_ = 72;
    float release_ = 0.99f, attack_ = 0.9f, gain_ = 1.0f, ceil_ = 0.89f, peakHold_ = 0.0f;
    int holdLeft_ = 0;
};

// ---------------------------------------------------------------- 3-band tone
class ToneEq {
public:
    void prepare(float fs) { fs_ = fs; set(0, 0, 1500, 0); }
    void reset() { lo_.reset(); mid_.reset(); hi_.reset(); }
    void set(float lowDb, float midDb, float midHz, float highDb) {
        if (lowDb == l_ && midDb == m_ && midHz == mf_ && highDb == h_) return;
        l_ = lowDb; m_ = midDb; mf_ = midHz; h_ = highDb;
        lo_.lowShelf(fs_, 180.0, lowDb);
        mid_.peak(fs_, midHz, 0.9, midDb);
        hi_.highShelf(fs_, 5500.0, highDb);
        active_ = std::fabs(lowDb) > 0.05f || std::fabs(midDb) > 0.05f || std::fabs(highDb) > 0.05f;
    }
    inline float process(float x) { return active_ ? hi_.process(mid_.process(lo_.process(x))) : x; }

private:
    float fs_ = 48000.0f, l_ = 1e9f, m_ = 1e9f, mf_ = 0, h_ = 1e9f;
    bool active_ = false;
    Biquad lo_, mid_, hi_;
};

// ---------------------------------------------------------------- band filter (telephone / radio)
class BandFilter {
public:
    void prepare(float fs) { fs_ = fs; set(300.0f, 3400.0f); }
    void reset() { h1_.reset(); h2_.reset(); l1_.reset(); l2_.reset(); }
    void set(float lowHz, float highHz) {
        if (lowHz == lo_ && highHz == hi_) return;
        lo_ = lowHz; hi_ = highHz;
        h1_.highpass(fs_, lowHz, 0.5412); h2_.highpass(fs_, lowHz, 1.3066);
        l1_.lowpass(fs_, highHz, 0.5412); l2_.lowpass(fs_, highHz, 1.3066);
    }
    inline float process(float x) { return l2_.process(l1_.process(h2_.process(h1_.process(x)))); }

private:
    float fs_ = 48000.0f, lo_ = 0, hi_ = 0;
    Biquad h1_, h2_, l1_, l2_;
};

// ---------------------------------------------------------------- distortion
class Distortion {
public:
    void prepare(float fs) { fs_ = fs; tone_.lowpass(fs, 6500.0, 0.707); }
    void reset() { tone_.reset(); }
    void set(float driveDb) { drive_ = dbToGain(driveDb); norm_ = 1.0f / std::tanh(drive_ * 0.5f + 1e-3f); }
    inline float process(float x) { return tone_.process(std::tanh(x * drive_) * norm_ * 0.5f); }

private:
    float fs_ = 48000.0f, drive_ = 1.0f, norm_ = 1.0f;
    Biquad tone_;
};

// ---------------------------------------------------------------- ring modulator
class RingMod {
public:
    void prepare(float fs) { fs_ = fs; phase_ = 0.0f; }
    void reset() { phase_ = 0.0f; }
    void set(float hz) { inc_ = kTwoPi * hz / fs_; }
    inline float process(float x) {
        const float y = x * std::sin(phase_);
        phase_ += inc_;
        if (phase_ > kTwoPi) phase_ -= kTwoPi;
        return y;
    }

private:
    float fs_ = 48000.0f, phase_ = 0.0f, inc_ = 0.0f;
};

// ---------------------------------------------------------------- bit crusher
class BitCrusher {
public:
    void reset() { hold_ = 0.0f; cnt_ = 0; }
    void set(float bits, float downsample) {
        levels_ = std::exp2(clampv(bits, 2.0f, 16.0f) - 1.0f);
        ds_ = std::max(1, (int)downsample);
    }
    inline float process(float x) {
        if (cnt_ <= 0) { hold_ = std::round(x * levels_) / levels_; cnt_ = ds_; }
        --cnt_;
        return hold_;
    }

private:
    float levels_ = 128.0f, hold_ = 0.0f;
    int ds_ = 1, cnt_ = 0;
};

// ---------------------------------------------------------------- chorus
class Chorus {
public:
    void prepare(float fs) { fs_ = fs; ring_.init((size_t)(0.06f * fs) + 8); reset(); }
    void reset() { ring_.clear(); pos_ = 0; ph_ = 0.0f; }
    void set(float rateHz, float depthMs) { inc_ = kTwoPi * rateHz / fs_; depth_ = depthMs * 0.001f * fs_; }
    inline float process(float x) {
        ring_[pos_] = x;
        const float base = 0.014f * fs_;
        const float d1 = base + depth_ * (0.5f + 0.5f * std::sin(ph_));
        const float d2 = base * 1.4f + depth_ * (0.5f + 0.5f * std::sin(ph_ + 2.1f));
        const float y = 0.5f * (ring_.readCubic((double)pos_ - d1) + ring_.readCubic((double)pos_ - d2));
        ph_ += inc_;
        if (ph_ > kTwoPi) ph_ -= kTwoPi;
        ++pos_;
        return y;
    }

private:
    float fs_ = 48000.0f, ph_ = 0.0f, inc_ = 0.0f, depth_ = 0.0f;
    AbsRing ring_;
    int64_t pos_ = 0;
};

// ---------------------------------------------------------------- echo
class Echo {
public:
    void prepare(float fs) { fs_ = fs; ring_.init((size_t)(1.3f * fs)); reset(); }
    void reset() { ring_.clear(); pos_ = 0; lp_ = 0.0f; }
    void set(float delayMs, float feedback) {
        delay_ = clampv((int)(delayMs * 0.001f * fs_), 1, (int)ring_.size() - 4);
        fb_ = clampv(feedback, 0.0f, 0.92f);
    }
    inline float process(float x) {
        const float d = ring_[pos_ - delay_];
        lp_ += 0.35f * (d - lp_);  // darker repeats
        ring_[pos_] = x + lp_ * fb_;
        ++pos_;
        return d;
    }

private:
    float fs_ = 48000.0f, fb_ = 0.3f, lp_ = 0.0f;
    int delay_ = 12000;
    AbsRing ring_;
    int64_t pos_ = 0;
};

// ---------------------------------------------------------------- reverb (Freeverb, mono)
class Reverb {
public:
    void prepare(float fs);
    void reset();
    void set(float size, float damp);
    float process(float x);

private:
    struct Comb {
        std::vector<float> buf;
        size_t idx = 0;
        float store = 0.0f;
        inline float process(float in, float fb, float d1, float d2) {
            const float out = buf[idx];
            store = out * d2 + store * d1;
            buf[idx] = in + store * fb;
            if (++idx >= buf.size()) idx = 0;
            return out;
        }
    };
    struct Allpass {
        std::vector<float> buf;
        size_t idx = 0;
        inline float process(float in) {
            const float b = buf[idx];
            const float out = -in + b;
            buf[idx] = in + b * 0.5f;
            if (++idx >= buf.size()) idx = 0;
            return out;
        }
    };
    std::array<Comb, 8> combs_;
    std::array<Allpass, 4> aps_;
    float fb_ = 0.84f, d1_ = 0.2f, d2_ = 0.8f;
    Biquad pre_;
};

// ---------------------------------------------------------------- DC blocker (~15 Hz at 48 kHz)
class DcBlocker {
public:
    void prepare(float fs) { r_ = std::exp(-kTwoPi * 15.0f / std::max(fs, 8000.0f)); reset(); }
    void reset() { x1_ = y1_ = 0.0f; }
    inline float process(float x) {
        const float y = x - x1_ + r_ * y1_;
        x1_ = x;
        y1_ = y;
        return y;
    }

private:
    float r_ = 0.998f, x1_ = 0.0f, y1_ = 0.0f;
};

// ---------------------------------------------------------------- breath / aspiration noise
class Breath {
public:
    void prepare(float fs) {
        hp_.highpass(fs, 1800.0, 0.707);
        lp_.lowpass(fs, 9000.0, 0.707);
        envCoef_ = onePoleCoef(0.008f, fs);
        reset();
    }
    void reset() { hp_.reset(); lp_.reset(); env_ = 0.0f; }
    // x: voice signal to follow, voicedW: 0..1 voicing weight
    inline float process(float x, float amount, float voicedW) {
        const float e = std::fabs(x);
        env_ = e + envCoef_ * (env_ - e);
        const float n = lp_.process(hp_.process(rng_.bipolar()));
        return x + n * env_ * amount * 1.8f * voicedW;
    }

private:
    Biquad hp_, lp_;
    float envCoef_ = 0.0f, env_ = 0.0f;
    Rng rng_;
};

}  // namespace qs
