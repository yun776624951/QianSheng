// Baseline verification harness for QianSheng 1.0.1 (review work, NOT part of the project).
// Links the project's own DSP / config code unchanged and checks its behaviour against
// independently generated signals and an independent pitch estimator.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>
#include "src/app/config.h"
#include "src/app/platform.h"
#include "src/app/ring_buffer.h"
#include "src/dsp/denoise.h"
#include "src/dsp/presets.h"
#include "src/dsp/voice_engine.h"
#include "third_party/json.hpp"
#include "tools/wav_io.h"

using namespace qs;
static const float FS = 48000.0f;
static std::string gDir;

// ------------------------------------------------------------------ synthetic voice (known F0)
struct Formant { float f, bw; };
struct Vowel { Formant fm[4]; };
static const Vowel kVA = {{{730, 90}, {1090, 110}, {2440, 170}, {3400, 250}}};
static const Vowel kVI = {{{270, 60}, {2290, 100}, {3010, 170}, {3700, 250}}};
static const Vowel kVU = {{{300, 60}, {870, 90}, {2240, 150}, {3300, 250}}};

static float envAt(const Vowel& v, float f) {
    float g = 1.0f;
    for (const auto& r : v.fm) {
        const float q = r.f / r.bw, x = f / r.f;
        g *= 1.0f / std::sqrt((1 - x * x) * (1 - x * x) + (x / q) * (x / q));
    }
    return g;
}

struct Signal {
    std::vector<float> x;
    std::vector<float> f0;  // truth per sample, 0 = unvoiced
};

// Repeating "phrase": silence, /a/ glide, 's', /i/ with vibrato, gap, /u/ fall.
static Signal makeVoice(float base, double seconds, uint32_t seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<float> nd(0.0f, 1.0f);
    const size_t N = (size_t)(seconds * FS);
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
        const size_t len = std::min(N - pos, (size_t)(g.dur * FS));
        if (g.type == 1) {
            drift = std::clamp(drift * std::exp2(nd(rng) * 0.04f), 0.9f, 1.12f);
            std::vector<float> amp(64, 0.0f);
            for (size_t i = 0; i < len; ++i) {
                const double t = (double)i / (double)len;
                const double vib = g.vib > 0 ? std::exp2(g.vib / 1200.0 * std::sin(2 * M_PI * 5.5 * (double)i / FS)) : 1.0;
                const float f0 = (float)(base * drift * (g.a + (g.b - g.a) * t) * vib);
                if (i % 64 == 0) {
                    for (int k = 1; k < 64; ++k) amp[(size_t)k] = (k * f0 < 7000.0f) ? envAt(*g.v, k * f0) / (float)k : 0.0f;
                }
                phase += 2 * M_PI * f0 / FS;
                if (phase > 2 * M_PI * 1e6) phase -= 2 * M_PI * 1e6;
                double v = 0.0;
                for (int k = 1; k < 64 && amp[(size_t)k] > 0.0f; ++k) v += amp[(size_t)k] * std::sin(k * phase);
                const double ramp = std::min(1.0, std::min((double)i, (double)(len - i)) / (0.025 * FS));
                const double w = 0.5 - 0.5 * std::cos(M_PI * ramp);
                s.x[pos + i] = (float)(v * w);
                s.f0[pos + i] = ramp >= 1.0 ? f0 : 0.0f;
            }
        } else if (g.type == 2) {
            Biquad hp;
            hp.highpass(FS, 4200.0, 0.7);
            for (size_t i = 0; i < len; ++i) { s.f0[pos + i] = -1.0f; s.x[pos + i] = hp.process(nd(rng)); }  // -1 = fricative marker, scaled below
        }
        pos += len;
    }
    // normalise voiced part to a 0.35 peak, fricatives to 0.04 RMS, add a -66 dBFS noise floor
    float pk = 0.0f;
    for (size_t i = 0; i < N; ++i) if (s.f0[i] >= 0.0f) pk = std::max(pk, std::fabs(s.x[i]));
    double fe = 0.0; size_t fn = 0;
    for (size_t i = 0; i < N; ++i) if (s.f0[i] < 0.0f) { fe += (double)s.x[i] * s.x[i]; ++fn; }
    const float fg = fn ? (float)(0.04 / std::sqrt(fe / (double)fn)) : 0.0f;
    for (size_t i = 0; i < N; ++i) {
        if (s.f0[i] < 0.0f) { s.x[i] *= fg; s.f0[i] = 0.0f; }
        else s.x[i] *= 0.35f / pk;
        s.x[i] += 0.0005f * nd(rng);
    }
    return s;
}

static std::vector<float> highpass4(const std::vector<float>& x, float hz) {
    Biquad a, b;
    a.highpass(FS, hz, 0.5412);
    b.highpass(FS, hz, 1.3066);
    std::vector<float> y(x.size());
    for (size_t i = 0; i < x.size(); ++i) y[i] = b.process(a.process(x[i]));
    return y;
}

// ------------------------------------------------------------------ independent pitch estimator (NACF)
static float nacfF0(const std::vector<float>& x, long center, float fmin = 55.0f, float fmax = 1000.0f) {
    const int tmin = (int)std::floor(FS / fmax), tmax = (int)std::ceil(FS / fmin);
    const int W = 1536;
    const long start = center - (W + tmax) / 2;
    if (start < 0 || start + W + tmax + 2 >= (long)x.size()) return 0.0f;
    const float* a = &x[(size_t)start];
    double e0 = 0.0;
    for (int i = 0; i < W; ++i) e0 += (double)a[i] * a[i];
    if (e0 < 1e-6 * W) return 0.0f;  // < -60 dBFS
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
    return FS / tf;
}

static float median(std::vector<float> v) {
    if (v.empty()) return 0.0f;
    std::nth_element(v.begin(), v.begin() + (long)(v.size() / 2), v.end());
    return v[v.size() / 2];
}

// ------------------------------------------------------------------ engine helpers
struct RenderResult {
    std::vector<float> y;  // latency-compensated, same length as input
    int latency = 0;
    double rtf = 0.0;
    size_t nonFinite = 0;
    float peak = 0.0f;
};

static RenderResult render(const std::vector<float>& x, const VoiceParams& p, float userF0, int block = 480, bool lowLat = false,
                           bool denoise = true, int declaredBlock = -1) {
    VoiceEngine eng;
    VoiceParams pp = p;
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
    r.rtf = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / ((double)x.size() / FS);
    r.y.assign(y.begin() + r.latency, y.begin() + r.latency + (long)x.size());
    for (float v : y) { if (!std::isfinite(v)) ++r.nonFinite; else r.peak = std::max(r.peak, std::fabs(v)); }
    return r;
}

static VoiceParams neutral() {
    VoiceParams p;
    p.highpassHz = 0.0f;
    p.denoise = false;
    p.gate = false;
    p.compOn = false;
    p.autoLevel = false;
    p.voiceOn = true;
    return p;
}

static double rmsDb(const std::vector<float>& v) {
    double e = 0.0;
    for (float s : v) e += (double)s * s;
    return 10.0 * std::log10(e / std::max<size_t>(1, v.size()) + 1e-20);
}

// Pitch ratio statistics of output vs truth (synthetic) for a fixed shift.
struct PitchStats { size_t frames = 0; float medCents = 0, within50 = 0, octaveErr = 0, unvoicedOut = 0; };
static PitchStats pitchVsTruth(const Signal& s, const std::vector<float>& y, float semis) {
    PitchStats st;
    std::vector<float> errs;
    size_t within = 0, oct = 0, unv = 0;
    const long half = 1200;
    for (long c = 4000; c + 4000 < (long)y.size(); c += 960) {
        float mn = 1e9f, sum = 0.0f;
        for (long k = c - half; k < c + half; ++k) { mn = std::min(mn, s.f0[(size_t)k]); sum += s.f0[(size_t)k]; }
        if (mn <= 0.0f) continue;  // need a fully voiced window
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

static std::vector<float> f0Track(const std::vector<float>& y) {
    std::vector<float> f;
    for (long c = 4000; c + 4000 < (long)y.size(); c += 960) {
        const float v = nacfF0(y, c, 50.0f, 1100.0f);
        if (v > 0.0f) f.push_back(v);
    }
    return f;
}

static double snrDb(const std::vector<float>& ref, const std::vector<float>& y, size_t from) {
    double e = 0.0, d = 0.0;
    for (size_t i = from; i < std::min(ref.size(), y.size()); ++i) { e += (double)ref[i] * ref[i]; d += (double)(ref[i] - y[i]) * (ref[i] - y[i]); }
    return 10.0 * std::log10(e / (d + 1e-20));
}

static int bestLag(const std::vector<float>& a, const std::vector<float>& b, int maxLag) {
    // lag of b relative to a that maximises the cross-correlation
    double best = -1e30;
    int bl = 0;
    for (int L = -maxLag; L <= maxLag; ++L) {
        double c = 0.0;
        for (size_t i = (size_t)std::max(0, -L) + 48000; i + (size_t)std::max(0, L) < std::min(a.size(), b.size()) && i < 48000 * 4; ++i)
            c += (double)a[i] * b[i + (size_t)L];
        if (c > best) { best = c; bl = L; }
    }
    return bl;
}

static Signal loadWav(const std::string& name) {
    Signal s;
    wav::Audio a;
    if (!wav::read(gDir + name, a)) { std::printf("!! cannot read %s\n", name.c_str()); return s; }
    s.x.resize(a.frames());
    float pk = 0.0f;
    for (size_t i = 0; i < s.x.size(); ++i) { s.x[i] = a.data[i * (size_t)a.channels]; pk = std::max(pk, std::fabs(s.x[i])); }
    for (float& v : s.x) v *= 0.35f / std::max(pk, 1e-6f);  // same -9 dBFS peak as the synthetic voice: keeps the limiter out of it
    s.f0.assign(s.x.size(), 0.0f);
    return s;
}

static void saveWav(const std::string& name, const std::vector<float>& y) {
    wav::Audio o;
    o.sampleRate = 48000;
    o.channels = 1;
    o.data = y;
    wav::write(gDir + name, o);
}

static float calibrate(const std::vector<float>& x, CalibrationResult* out = nullptr) {
    VoiceEngine cal;
    cal.setParams(VoiceParams{});
    cal.prepare(480, false, true);
    cal.startCalibration(6.0f);
    std::vector<float> tmp(480);
    for (size_t i = 0; i + 480 <= x.size() && cal.calibrating(); i += 480) cal.process(&x[i], tmp.data(), 480);
    const CalibrationResult r = cal.calibrationResult();
    if (out) *out = r;
    return r.valid ? r.medianF0 : 0.0f;
}

// ------------------------------------------------------------------ tests
static void testIdentityAndLatency(const Signal& male, const Signal& zh) {
    std::printf("\n== T1 identity transparency + latency (all processing neutral, RNNoise off)\n");
    for (int ll = 0; ll < 2; ++ll)
        for (const auto* sig : {&male, &zh}) {
            const RenderResult r = render(sig->x, neutral(), 0.0f, ll ? 240 : 480, ll != 0, false);
            const int lag = bestLag(sig->x, r.y, 600);
            std::printf("  %-10s lowLatency=%d  reported latency=%d smp (%.1f ms)  residual lag=%d smp  SNR=%.1f dB\n", sig == &male ? "synthMale" : "ttsZh", ll,
                        r.latency, r.latency / 48.0, lag, snrDb(sig->x, r.y, 48000));
        }
    const RenderResult d = render(male.x, neutral(), 0.0f, 480, false, true);
    std::printf("  with RNNoise on: reported engine latency=%d smp (%.1f ms)\n", d.latency, d.latency / 48.0);
}

static void testPitchAccuracy(const Signal& male) {
    std::printf("\n== T2 pitch accuracy vs. ground truth (synthetic male ~120 Hz, independent NACF estimator, 50-cent tolerance)\n");
    const float shifts[] = {-12, -7, -4, 4, 7, 12};
    for (int ll = 0; ll < 2; ++ll)
        for (float formant : {1.0f, 1.17f})
            for (float st : shifts) {
                VoiceParams p = neutral();
                p.pitch = st;
                p.formant = formant;
                const RenderResult r = render(male.x, p, 0.0f, ll ? 240 : 480, ll != 0, false);
                const PitchStats ps = pitchVsTruth(male, r.y, st);
                std::printf("  lowLat=%d formant=%.2f shift=%+5.1f st: frames=%zu median err=%+6.1f c  within50c=%5.1f%%  octave errs=%4.1f%%  unvoiced out=%4.1f%%\n", ll,
                            formant, st, ps.frames, ps.medCents, ps.within50 * 100, ps.octaveErr * 100, ps.unvoicedOut * 100);
            }
    // laptop-mic simulation: no fundamental below 300 Hz
    const std::vector<float> lap = highpass4(male.x, 300.0f);
    Signal ls{lap, male.f0};
    VoiceParams p = neutral();
    p.pitch = 7;
    const RenderResult r = render(ls.x, p, 0.0f);
    const PitchStats ps = pitchVsTruth(ls, r.y, 7);
    std::printf("  laptop-mic sim (HP 300 Hz) +7 st: within50c=%.1f%% octave errs=%.1f%% median err=%+.1f c\n", ps.within50 * 100, ps.octaveErr * 100, ps.medCents);
}

static void testCalibration(const Signal& male, const Signal& zh, const Signal& en) {
    std::printf("\n== T3 voice measurement (calibration) accuracy\n");
    std::vector<float> truth;
    for (float f : male.f0) if (f > 0) truth.push_back(f);
    const float tmed = median(truth);
    CalibrationResult r;
    calibrate(male.x, &r);
    std::printf("  synthMale: truth median %.1f Hz -> measured %.1f Hz (p10 %.0f p90 %.0f conf %.2f valid %d)\n", tmed, r.medianF0, r.p10, r.p90, r.confidence, r.valid);
    calibrate(highpass4(male.x, 300.0f), &r);
    std::printf("  synthMale via laptop-mic sim (HP 300 Hz): measured %.1f Hz (conf %.2f)\n", r.medianF0, r.confidence);
    for (const auto* sig : {&zh, &en}) {
        const float ind = median(f0Track(sig->x));
        calibrate(sig->x, &r);
        std::printf("  %s: independent NACF median %.1f Hz -> measured %.1f Hz (p10 %.0f p90 %.0f conf %.2f)\n", sig == &zh ? "ttsZh" : "ttsEn", ind, r.medianF0, r.p10,
                    r.p90, r.confidence);
    }
}

static void testPresets(const Signal& male, const Signal& zh) {
    std::printf("\n== T4 all built-in presets (RNNoise on, block 480). userF0: male=measured, zh=measured\n");
    const float mF0 = calibrate(male.x), zF0 = calibrate(zh.x);
    std::printf("  calibrated userF0: synthMale=%.1f Hz  ttsZh=%.1f Hz\n", mF0, zF0);
    std::printf("  %-14s %-8s %6s %7s %7s %7s %8s %9s\n", "preset", "input", "RTF%", "peakdB", "inRMS", "outRMS", "nonFin", "outF0med");
    for (const Preset& pr : builtinPresets()) {
        for (const auto* sig : {&male, &zh}) {
            const RenderResult r = render(sig->x, pr.params, sig == &male ? mF0 : zF0);
            const float f0 = median(f0Track(r.y));
            std::printf("  %-14s %-8s %6.2f %7.1f %7.1f %7.1f %8zu %9.1f", pr.id.c_str(), sig == &male ? "male" : "zhTTS", r.rtf * 100, 20 * std::log10(r.peak + 1e-9),
                        rmsDb(sig->x), rmsDb(r.y), r.nonFinite, f0);
            if (pr.params.pitchAdaptive) std::printf("  (target %.0f)", pr.params.targetF0);
            std::printf("\n");
            if (pr.id == "m2f_natural" && sig == &male) saveWav("out_m2f_natural_male.wav", r.y);
            if (pr.id == "f2m_natural" && sig == &zh) saveWav("out_f2m_natural_zh.wav", r.y);
        }
    }
}

static void testBlockSizes(const Signal& male) {
    std::printf("\n== T5 block-size invariance (preset m2f_natural, RNNoise on); SNR vs block 480 reference\n");
    const Preset* pr = findBuiltinPreset("m2f_natural");
    const RenderResult ref = render(male.x, pr->params, 120.0f, 480);
    for (int bs : {32, 64, 128, 240, 256, 333, 512, 960, 1000, 1024, 2048, 4096}) {
        const RenderResult r = render(male.x, pr->params, 120.0f, bs);
        std::printf("  block %4d: latency %4d smp, nonFinite %zu, SNR vs ref %.1f dB, RTF %.2f%%\n", bs, r.latency, r.nonFinite, snrDb(ref.y, r.y, 48000), r.rtf * 100);
    }
    // deterministic variant (no RNG-driven parts: formant 1, no breath, RNNoise off) isolates the DSP itself
    VoiceParams dp = neutral();
    dp.pitch = 7.0f;
    const RenderResult dref = render(male.x, dp, 0.0f, 480, false, false);
    for (int bs : {32, 100, 256, 333, 1000, 4096}) {
        const RenderResult r = render(male.x, dp, 0.0f, bs, false, false);
        std::printf("  deterministic +7 st, block %4d: latency %4d smp, SNR vs block-480 output %.1f dB\n", bs, r.latency, snrDb(dref.y, r.y, 48000));
    }
    // contract mismatch: prepared for 480, fed 256 (a host with variable block sizes, e.g. a plugin)
    VoiceParams p = pr->params;
    p.denoiseMix = 0.5f;
    const RenderResult a = render(male.x, p, 120.0f, 480);
    const RenderResult b = render(male.x, p, 120.0f, 256, false, true, 480);
    const int lag = bestLag(a.y, b.y, 800);
    std::printf("  declared 480 but fed 256 (denoiseMix 0.5): residual lag vs reported latency = %d smp, SNR vs ref (unaligned) %.1f dB\n", lag, snrDb(a.y, b.y, 48000));
}

static void testParamFuzz(const Signal& male) {
    std::printf("\n== T6 one-parameter-at-a-time extreme values (what an imported preset file could contain)\n");
    const float vals[] = {-1e6f, -1e4f, -100.0f, -1.0f, 0.0f, 1e-6f, 1.0f, 100.0f, 1e4f, 1e6f, 1e30f, -1e30f};
    VoiceParams base = findBuiltinPreset("m2f_natural")->params;
    std::vector<float> clip(male.x.begin(), male.x.begin() + 48000);
    VoiceEngine eng;
    eng.setParams(base);
    eng.prepare(480, false, true);
    eng.setUserF0(120.0f);
    std::vector<float> y(480);
    int idx = 0, total = 0, bad = 0, poisoned = 0;
    std::string badList;
    VoiceParams probe;
    int nParams = 0;
    forEachParam(probe, [&](const char*, auto&) { ++nParams; });
    for (idx = 0; idx < nParams; ++idx) {
        for (float v : vals) {
            VoiceParams p = base;
            std::string pname;
            int k = 0;
            forEachParam(p, [&](const char* name, auto& m) {
                if (k++ != idx) return;
                pname = name;
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, bool>) m = v != 0.0f;
                else m = (T)v;  // NB: float->int of huge values is UB; mirrors the app's (T)d cast
            });
            eng.setParams(p);
            eng.reset();
            bool nf = false;
            const auto t0 = std::chrono::steady_clock::now();
            for (size_t i = 0; i + 480 <= clip.size(); i += 480) {
                eng.process(&clip[i], y.data(), 480);
                for (float s : y) if (!std::isfinite(s)) nf = true;
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            ++total;
            if (nf || secs > 0.5) {
                ++bad;
                char b[160];
                std::snprintf(b, sizeof b, "%s=%g%s; ", pname.c_str(), (double)v, nf ? "" : " (slow)");
                badList += b;
                // does the engine recover once sane params are restored (no reset)?
                eng.setParams(base);
                bool still = false;
                for (size_t i = 0; i + 480 <= clip.size(); i += 480) {
                    eng.process(&clip[i], y.data(), 480);
                    for (float s : y) if (!std::isfinite(s)) still = true;
                }
                if (still) ++poisoned;
            }
        }
    }
    std::printf("  %d params x %zu values = %d runs; non-finite/slow output in %d runs; still broken after restoring sane params: %d\n", nParams,
                sizeof(vals) / sizeof(vals[0]), total, bad, poisoned);
    if (!badList.empty()) std::printf("  offending: %s\n", badList.c_str());
}

static void testJson() {
    std::printf("\n== T7 settings / preset JSON robustness (the app has no try/catch around these)\n");
    const char* presets[] = {R"({"params":{}, "name": 5})", R"({"params":{}, "id": 7})", R"({"params":{"pitch":"high"}})", R"({"params":[]})", R"([1,2,3])",
                             R"({"params":{"crushDown": 1e30, "distDriveDb": 1e30}})"};
    for (const char* t : presets) {
        Preset p;
        try {
            const bool ok = presetFromJson(t, p);
            std::printf("  import preset %-52s -> %s\n", t, ok ? "ok" : "rejected");
        } catch (const std::exception& e) {
            std::printf("  import preset %-52s -> THROWS (%s) => app terminates\n", t, e.what());
        }
    }
    const char* cfgs[] = {R"({"language": 1})", R"({"audio": 5})", R"({"hotkeys":[{"vk":"A","mods":0}]})", R"({"sounds":[{"volume":"loud"}]})",
                          R"({"calibration": {"f0": "x"}})", R"({"windowW": 1e300})", R"({"favorites":[1,2]})"};
    const std::string path = settingsPath();
    for (const char* t : cfgs) {
        writeFileAtomic(path, t);
        AppSettings s;
        try {
            const bool ok = loadSettings(s);
            std::printf("  QianSheng.json %-44s -> loaded=%d (windowW=%d)\n", t, ok, s.windowW);
        } catch (const std::exception& e) {
            std::printf("  QianSheng.json %-44s -> THROWS (%s) => app crashes at every start\n", t, e.what());
        }
    }
    std::remove(path.c_str());
}

static void testDriftReader() {
    std::printf("\n== T8 jitter buffer over a long session (DriftReader simulation, 2 h, one 30 ms scheduling hiccup every 4 min)\n");
    SpscRing ring;
    ring.init(1 << 15);
    DriftReader rd;
    const int target0 = 480 + 144;
    rd.init(&ring, target0, target0 + 4800);
    std::vector<float> blk(480, 0.1f), out(480 * 2);
    const double capP = 0.010, playP = 0.010 * (1.0 + 0.0004);  // 400 ppm clock offset
    const double hiccupLen = 0.030, hiccupEvery = 240.0;
    double nextCap = capP, nextPlay = 0.005 + playP, hiccupStart = hiccupEvery, nextReport = 1800.0;
    int hiccups = 0;
    std::printf("  t=  0 min target=%d smp (%.1f ms)\n", rd.target(), rd.target() / 48.0);
    while (nextPlay < 7200.0) {
        // a capture callback due inside a hiccup is delivered late, then the backlog arrives back-to-back
        const bool late = nextCap >= hiccupStart && nextCap < hiccupStart + hiccupLen;
        const double capAt = late ? hiccupStart + hiccupLen : nextCap;
        if (capAt <= nextPlay) {
            ring.write(blk.data(), 480);
            nextCap += capP;
            if (nextCap >= hiccupStart + hiccupLen) { hiccupStart += hiccupEvery; ++hiccups; }
        } else {
            rd.read(out.data(), 480, 2, 1.0f);
            nextPlay += playP;
            if (nextPlay >= nextReport) {
                std::printf("  t=%3.0f min target=%d smp (%.1f ms) underruns=%u\n", nextReport / 60.0, rd.target(), rd.target() / 48.0, rd.underruns());
                nextReport += 1800.0;
            }
        }
    }
    const int t1 = rd.target();
    std::printf("  after %d hiccups: target=%d smp (%.1f ms), underruns=%u, skips=%u -> jitter buffer never shrinks (+%.1f ms latency kept)\n", hiccups, t1, t1 / 48.0,
                rd.underruns(), rd.skips(), (t1 - target0) / 48.0);
}

int main(int argc, char** argv) {
    std::string self = argv[0];
    const size_t k = self.find_last_of("\\/");
    gDir = k == std::string::npos ? std::string() : self.substr(0, k + 1);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const Signal male = makeVoice(120.0f, 14.0, 1);
    saveWav("synth_male.wav", male.x);
    const Signal zh = loadWav("tts_zh.wav");
    const Signal en = loadWav("tts_en.wav");
    const std::string only = argc > 1 ? argv[1] : "";
    auto want = [&](const char* t) { return only.empty() || only == t; };
    if (want("T1")) testIdentityAndLatency(male, zh);
    if (want("T2")) testPitchAccuracy(male);
    if (want("T3")) testCalibration(male, zh, en);
    if (want("T4")) testPresets(male, zh);
    if (want("T5")) testBlockSizes(male);
    if (want("T6")) testParamFuzz(male);
    if (want("T7")) testJson();
    if (want("T8")) testDriftReader();
    std::printf("\nDONE\n");
    return 0;
}
