#include "support/signals.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include "dsp/biquad.h"

namespace qstest {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct Formant { float f, bw; };
struct Vowel { Formant fm[4]; };
const Vowel kVA = {{{730, 90}, {1090, 110}, {2440, 170}, {3400, 250}}};
const Vowel kVI = {{{270, 60}, {2290, 100}, {3010, 170}, {3700, 250}}};
const Vowel kVU = {{{300, 60}, {870, 90}, {2240, 150}, {3300, 250}}};

float envAt(const Vowel& v, float f, float scale) {
    float g = 1.0f;
    for (const auto& r : v.fm) {
        const float fr = r.f * scale, q = fr / (r.bw * scale), x = f / fr;
        g *= 1.0f / std::sqrt((1 - x * x) * (1 - x * x) + (x / q) * (x / q));
    }
    return g;
}

// Normal deviates that are identical on every platform. std::normal_distribution is
// implementation-defined: MSVC and libstdc++ consume the engine differently, so one seed used to
// synthesise a different voice per standard library and the numeric baselines in the DSP tests
// meant different things on Windows and Linux (the Linux sanitizer job failed on values that pass
// on Windows). This reproduces MSVC's std::normal_distribution<float> on mt19937 - Knuth's
// algorithm P with the second deviate cached, fed by generate_canonical<float, 24>, which on a
// power-of-two range is the top 24 bits scaled by 2^-24 - so the baselines documented in the
// tests stay valid on every platform. Only logf can differ by an ulp between standard libraries,
// which moves the voice by ~1e-7; the sequence of engine draws is identical.
class CanonicalNormal {
public:
    explicit CanonicalNormal(uint32_t seed) : rng_(seed) {}
    float operator()() {
        if (valid_) {
            valid_ = false;
            return xx2_;
        }
        float v1, v2, s;
        for (;;) {  // reject bad values to avoid NaN/Inf below
            v1 = 2.0f * canonical() - 1.0f;
            v2 = 2.0f * canonical() - 1.0f;
            s = v1 * v1 + v2 * v2;
            if (s < 1.0f && v1 != 0.0f && v2 != 0.0f) break;
        }
        float logS;
        if (s > 1e-4f) {
            logS = std::log(s);
        } else {  // very small s would overflow log(s) / s: rescale first
            const float ln2 = 0.69314718055994530941723212145818f;
            const float maxAbs = std::max(std::fabs(v1), std::fabs(v2));
            const int expMax = std::ilogb(maxAbs);
            v1 = std::scalbn(v1, -expMax);
            v2 = std::scalbn(v2, -expMax);
            s = v1 * v1 + v2 * v2;
            logS = std::log(s) + (float)expMax * (ln2 * 2.0f);
        }
        const float f = std::sqrt(-2.0f * logS / s);
        xx2_ = f * v2;  // the second deviate of this pair
        valid_ = true;
        return f * v1;
    }

private:
    float canonical() { return (float)(rng_() >> 8) * (1.0f / 16777216.0f); }  // [0, 1)
    std::mt19937 rng_;
    bool valid_ = false;
    float xx2_ = 0.0f;
};

}  // namespace

Signal makeVoice(float base, double seconds, uint32_t seed, bool female) {
    CanonicalNormal nd(seed);
    const float fscale = female ? 1.15f : 1.0f;
    const size_t N = (size_t)(seconds * kFs);
    Signal s;
    s.x.assign(N, 0.0f);
    s.f0.assign(N, 0.0f);
    struct Seg { int type; double dur; const Vowel* v; float a, b, vib; };
    const Seg pat[] = {{0, 0.12, nullptr, 0, 0, 0},      {1, 0.55, &kVA, 1.00f, 1.25f, 0}, {2, 0.09, nullptr, 0, 0, 0},
                       {1, 0.50, &kVI, 1.15f, 0.95f, 30}, {0, 0.06, nullptr, 0, 0, 0},     {1, 0.48, &kVU, 1.05f, 0.85f, 0}};
    size_t pos = 0;
    double phase = 0.0;
    int si = 0;
    float drift = 1.0f;
    while (pos < N) {
        const Seg& g = pat[si % 6];
        ++si;
        const size_t len = std::min(N - pos, (size_t)(g.dur * kFs));
        if (g.type == 1) {
            drift = std::clamp(drift * std::exp2(nd() * 0.04f), 0.9f, 1.12f);
            std::vector<float> amp(64, 0.0f);
            for (size_t i = 0; i < len; ++i) {
                const double t = (double)i / (double)len;
                const double vib = g.vib > 0 ? std::exp2(g.vib / 1200.0 * std::sin(2 * kPi * 5.5 * (double)i / kFs)) : 1.0;
                const float f0 = (float)(base * drift * (g.a + (g.b - g.a) * t) * vib);
                if (i % 64 == 0)
                    for (int k = 1; k < 64; ++k) amp[(size_t)k] = (k * f0 < 7000.0f) ? envAt(*g.v, k * f0, fscale) / (float)k : 0.0f;
                phase += 2 * kPi * f0 / kFs;
                if (phase > 2 * kPi * 1e6) phase -= 2 * kPi * 1e6;
                double v = 0.0;
                for (int k = 1; k < 64 && amp[(size_t)k] > 0.0f; ++k) v += amp[(size_t)k] * std::sin(k * phase);
                const double ramp = std::min(1.0, std::min((double)i, (double)(len - i)) / (0.025 * kFs));
                const double w = 0.5 - 0.5 * std::cos(kPi * ramp);
                s.x[pos + i] = (float)(v * w);
                s.f0[pos + i] = ramp >= 1.0 ? f0 : 0.0f;
            }
        } else if (g.type == 2) {
            qs::Biquad hp;
            hp.highpass(kFs, 4200.0, 0.7);
            for (size_t i = 0; i < len; ++i) { s.f0[pos + i] = -1.0f; s.x[pos + i] = hp.process(nd()); }  // -1 marks the fricative
        }
        pos += len;
    }
    float pk = 0.0f;
    for (size_t i = 0; i < N; ++i)
        if (s.f0[i] >= 0.0f) pk = std::max(pk, std::fabs(s.x[i]));
    double fe = 0.0;
    size_t fn = 0;
    for (size_t i = 0; i < N; ++i)
        if (s.f0[i] < 0.0f) { fe += (double)s.x[i] * s.x[i]; ++fn; }
    const float fg = fn ? (float)(0.04 / std::sqrt(fe / (double)fn)) : 0.0f;
    for (size_t i = 0; i < N; ++i) {
        if (s.f0[i] < 0.0f) { s.x[i] *= fg; s.f0[i] = 0.0f; }
        else s.x[i] *= 0.35f / pk;
        s.x[i] += 0.0005f * nd();
    }
    return s;
}

std::vector<float> highpass4(const std::vector<float>& x, float hz) {
    qs::Biquad a, b;
    a.highpass(kFs, hz, 0.5412);
    b.highpass(kFs, hz, 1.3066);
    std::vector<float> y(x.size());
    for (size_t i = 0; i < x.size(); ++i) y[i] = b.process(a.process(x[i]));
    return y;
}

float nacfF0(const std::vector<float>& x, long center, float fmin, float fmax) {
    const int tmin = (int)std::floor(kFs / fmax), tmax = (int)std::ceil(kFs / fmin);
    const int W = 1536;
    const long start = center - (W + tmax) / 2;
    if (start < 0 || start + W + tmax + 2 >= (long)x.size()) return 0.0f;
    const float* a = &x[(size_t)start];
    double e0 = 0.0;
    for (int i = 0; i < W; ++i) e0 += (double)a[i] * a[i];
    if (e0 < 1e-6 * W) return 0.0f;
    std::vector<float> r((size_t)tmax + 2, 0.0f);
    double e1 = 0.0;
    for (int i = 0; i < W; ++i) e1 += (double)a[i + tmin] * a[i + tmin];
    for (int t = tmin; t <= tmax; ++t) {
        double c = 0.0;
        for (int i = 0; i < W; ++i) c += (double)a[i] * a[i + t];
        r[(size_t)t] = (float)(c / std::sqrt(e0 * e1 + 1e-20));
        e1 += (double)a[t + W] * a[t + W] - (double)a[t] * a[t];
    }
    float rmax = -1.0f;
    for (int t = tmin; t <= tmax; ++t) rmax = std::max(rmax, r[(size_t)t]);
    if (rmax < 0.6f) return 0.0f;
    int sel = -1;
    for (int t = tmin + 1; t < tmax; ++t)
        if (r[(size_t)t] >= 0.9f * rmax && r[(size_t)t] >= r[(size_t)t - 1] && r[(size_t)t] >= r[(size_t)t + 1]) { sel = t; break; }
    if (sel < 0) return 0.0f;
    float tf = (float)sel;
    const float y0 = r[(size_t)sel - 1], y1 = r[(size_t)sel], y2 = r[(size_t)sel + 1], den = y0 - 2 * y1 + y2;
    if (std::fabs(den) > 1e-9f) tf += std::clamp(0.5f * (y0 - y2) / den, -0.5f, 0.5f);
    return kFs / tf;
}

std::vector<float> f0Track(const std::vector<float>& y) {
    std::vector<float> f;
    for (long c = 4000; c + 4000 < (long)y.size(); c += 960) {
        const float v = nacfF0(y, c, 50.0f, 1100.0f);
        if (v > 0.0f) f.push_back(v);
    }
    return f;
}

float median(std::vector<float> v) {
    if (v.empty()) return 0.0f;
    std::nth_element(v.begin(), v.begin() + (long)(v.size() / 2), v.end());
    return v[v.size() / 2];
}

RenderResult render(const std::vector<float>& x, const qs::VoiceParams& p, float userF0, int block, bool lowLat, bool denoise, int declaredBlock) {
    qs::VoiceEngine eng;
    qs::VoiceParams pp = p;
    pp.denoise = denoise;
    eng.setParams(pp);
    eng.prepare(declaredBlock > 0 ? declaredBlock : block, lowLat, denoise);
    eng.setUserF0(userF0);
    RenderResult r;
    r.latency = eng.latencySamples();
    std::vector<float> in(x);
    in.resize(x.size() + (size_t)r.latency + (size_t)block * 2, 0.0f);
    std::vector<float> y(in.size(), 0.0f);
    const auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i + (size_t)block <= in.size(); i += (size_t)block) eng.process(&in[i], &y[i], block);
    r.rtf = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / ((double)x.size() / kFs);
    r.y.assign(y.begin() + r.latency, y.begin() + r.latency + (long)x.size());
    for (float v : y) {
        if (!std::isfinite(v)) ++r.nonFinite;
        else r.peak = std::max(r.peak, std::fabs(v));
    }
    return r;
}

qs::VoiceParams neutralParams() {
    qs::VoiceParams p;
    p.highpassHz = 0.0f;
    p.denoise = false;
    p.gate = false;
    p.compOn = false;
    p.autoLevel = false;
    p.voiceOn = true;
    return p;
}

double rmsDb(const std::vector<float>& v) {
    double e = 0.0;
    for (float s : v) e += (double)s * s;
    return 10.0 * std::log10(e / (double)std::max<size_t>(1, v.size()) + 1e-20);
}

double snrDb(const std::vector<float>& ref, const std::vector<float>& y, size_t from) {
    double e = 0.0, d = 0.0;
    for (size_t i = from; i < std::min(ref.size(), y.size()); ++i) {
        e += (double)ref[i] * ref[i];
        d += (double)(ref[i] - y[i]) * (ref[i] - y[i]);
    }
    return 10.0 * std::log10(e / (d + 1e-20));
}

int bestLag(const std::vector<float>& a, const std::vector<float>& b, int maxLag) {
    double best = -1e30;
    int bl = 0;
    const long n = (long)std::min(a.size(), b.size());
    for (int L = -maxLag; L <= maxLag; ++L) {
        double c = 0.0;
        for (long i = 48000 + std::max(0, -L); i + std::max(0, L) < n && i < 48000 * 4; ++i) c += (double)a[(size_t)i] * b[(size_t)(i + L)];
        if (c > best) { best = c; bl = L; }
    }
    return bl;
}

float calibrate(const std::vector<float>& x, qs::CalibrationResult* out) {
    qs::VoiceEngine cal;
    cal.setParams(qs::VoiceParams{});
    cal.prepare(480, false, true);
    cal.startCalibration(6.0f);
    std::vector<float> tmp(480);
    for (size_t i = 0; i + 480 <= x.size() && cal.calibrating(); i += 480) cal.process(&x[i], tmp.data(), 480);
    const qs::CalibrationResult r = cal.calibrationResult();
    if (out) *out = r;
    return r.valid ? r.medianF0 : 0.0f;
}

PitchStats pitchVsTruth(const Signal& s, const std::vector<float>& y, float semis) {
    PitchStats st;
    std::vector<float> errs;
    size_t within = 0, oct = 0, unv = 0;
    const long half = 1200;
    for (long c = 4000; c + 4000 < (long)y.size(); c += 960) {
        float mn = 1e9f, sum = 0.0f;
        for (long k = c - half; k < c + half; ++k) {
            mn = std::min(mn, s.f0[(size_t)k]);
            sum += s.f0[(size_t)k];
        }
        if (mn <= 0.0f) continue;  // only fully voiced windows
        const float truth = sum / (float)(2 * half);
        const float expect = truth * std::exp2(semis / 12.0f);
        const float got = nacfF0(y, c, 50.0f, 1100.0f);
        ++st.frames;
        if (got <= 0.0f) { ++unv; continue; }
        const float cents = 1200.0f * std::log2(got / expect);
        errs.push_back(cents);
        if (std::fabs(cents) <= 50.0f) ++within;
        if (std::fabs(std::fabs(cents) - 1200.0f) < 150.0f) ++oct;
    }
    if (st.frames) {
        st.medCents = median(errs);
        st.within50 = (float)within / (float)st.frames;
        st.octaveErr = (float)oct / (float)st.frames;
        st.unvoicedOut = (float)unv / (float)st.frames;
    }
    return st;
}

}  // namespace qstest
