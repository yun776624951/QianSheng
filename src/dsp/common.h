// 千声 QianSheng - real-time voice changer
// Shared DSP helpers. Header-only, no platform dependencies.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__SSE__) || defined(_M_X64) || defined(_M_AMD64) || defined(__x86_64__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define QS_HAS_SSE 1
#endif

namespace qs {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr double kPiD = 3.14159265358979323846;

template <class T>
inline T clampv(T v, T lo, T hi) { return v < lo ? lo : (v > hi ? hi : v); }

inline float dbToGain(float db) { return std::pow(10.0f, db * 0.05f); }
inline float gainToDb(float g) { return 20.0f * std::log10(std::max(g, 1e-9f)); }
inline float semitonesToRatio(float st) { return std::exp2(st / 12.0f); }
inline float ratioToSemitones(float r) { return 12.0f * std::log2(std::max(r, 1e-6f)); }

// Coefficient for y += (1-a)(x-y) one-pole smoothing with time constant tau.
inline float onePoleCoef(float tauSec, float fs) { return tauSec > 0.0f ? std::exp(-1.0f / (tauSec * fs)) : 0.0f; }

// 4-point, 3rd-order Hermite interpolation between x0 and x1 (t in [0,1)).
inline float hermite4(float xm1, float x0, float x1, float x2, float t) {
    const float c1 = 0.5f * (x1 - xm1);
    const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
    const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
    return ((c3 * t + c2) * t + c1) * t + x0;
}

// Small, fast PRNG (xorshift32).
struct Rng {
    uint32_t s = 0x9E3779B9u;
    inline uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    inline float bipolar() { return (float)(int32_t)next() * (1.0f / 2147483648.0f); }
    inline float unit() { return (float)(next() >> 8) * (1.0f / 16777216.0f); }
};

// Circular buffer addressed by absolute (monotonic, 64-bit) sample index.
class AbsRing {
public:
    void init(size_t minSize) {
        size_t n = 1;
        while (n < minSize) n <<= 1;
        buf_.assign(n, 0.0f);
        mask_ = (int64_t)n - 1;
    }
    void clear() { std::fill(buf_.begin(), buf_.end(), 0.0f); }
    inline float& operator[](int64_t i) { return buf_[(size_t)(i & mask_)]; }
    inline float operator[](int64_t i) const { return buf_[(size_t)(i & mask_)]; }
    size_t size() const { return buf_.size(); }
    inline float readCubic(double pos) const {
        const double fl = std::floor(pos);
        const int64_t i = (int64_t)fl;
        const float t = (float)(pos - fl);
        return hermite4((*this)[i - 1], (*this)[i], (*this)[i + 1], (*this)[i + 2], t);
    }

private:
    std::vector<float> buf_;
    int64_t mask_ = 0;
};

// Fixed-length delay line (integer delay).
class DelayLine {
public:
    void init(int maxDelay) { ring_.init((size_t)maxDelay + 4); pos_ = 0; }
    void clear() { ring_.clear(); }
    inline float process(float x, int delay) {
        ring_[pos_] = x;
        const float y = ring_[pos_ - delay];
        ++pos_;
        return y;
    }

private:
    AbsRing ring_;
    int64_t pos_ = 0;
};

// Flush denormals to zero for the lifetime of the guard (audio threads).
struct DenormalGuard {
#ifdef QS_HAS_SSE
    unsigned int old;
    DenormalGuard() : old(_mm_getcsr()) { _mm_setcsr(old | 0x8040u); }
    ~DenormalGuard() { _mm_setcsr(old); }
#endif
};

// Linear ramp to avoid zipper noise when a gain changes.
struct SmoothedValue {
    float cur = 0.0f, target = 0.0f, step = 0.0f;
    int remaining = 0;
    void reset(float v) { cur = target = v; remaining = 0; step = 0.0f; }
    void set(float v, int rampSamples) {
        if (v == target) return;
        target = v;
        if (rampSamples <= 0) { cur = v; remaining = 0; return; }
        remaining = rampSamples;
        step = (target - cur) / (float)rampSamples;
    }
    inline float next() {
        if (remaining > 0) { cur += step; if (--remaining == 0) cur = target; }
        return cur;
    }
};

} // namespace qs
