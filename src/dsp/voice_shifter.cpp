#include "voice_shifter.h"

namespace qs {

namespace {
// Scale masks relative to the key (bit i = semitone i above the key is allowed).
constexpr int kScaleMasks[5] = {
    0xFFF,                                                                          // chromatic
    (1 << 0) | (1 << 2) | (1 << 4) | (1 << 5) | (1 << 7) | (1 << 9) | (1 << 11),    // major
    (1 << 0) | (1 << 2) | (1 << 3) | (1 << 5) | (1 << 7) | (1 << 8) | (1 << 10),    // natural minor
    (1 << 0) | (1 << 2) | (1 << 4) | (1 << 7) | (1 << 9),                          // major pentatonic
    (1 << 0) | (1 << 3) | (1 << 5) | (1 << 7) | (1 << 10),                         // minor pentatonic
};

float snapToScale(float note, int key, int scale) {
    const int mask = kScaleMasks[clampv(scale, 0, 4)];
    const int base = (int)std::lround(note);
    float best = (float)base, bestDist = 1e9f;
    for (int d = -6; d <= 6; ++d) {
        const int nn = base + d;
        const int deg = ((nn - key) % 12 + 12) % 12;
        if (!(mask & (1 << deg))) continue;
        const float dist = std::fabs((float)nn - note);
        if (dist < bestDist) { bestDist = dist; best = (float)nn; }
    }
    return best;
}
}  // namespace

void VoiceShifter::prepare(float fs, bool lowLatency, float fminHz, float fmaxHz) {
    fs_ = fs;
    tracker_.prepare(fs);
    tracker_.setRange(fminHz, fmaxHz);
    tMax_ = fs / tracker_.minHz();
    tMin_ = fs / tracker_.maxHz();
    hmax_ = (int)std::lround((lowLatency ? 0.0065 : 0.010) * fs);
    lmax_ = (int)std::lround((lowLatency ? 0.0075 : 0.012) * fs);
    loutMax_ = (int)std::lround(lmax_ * 1.12);
    hu_ = (int)std::lround(0.004 * fs);
    uStep_ = (int)std::lround(0.0025 * fs);
    latency_ = loutMax_ + hmax_ + (int)std::lround(0.0015 * fs) + 32;
    in_.init(1 << 15);
    vacc_.init(1 << 15);
    uacc_.init(1 << 15);
    wacc_.init(1 << 15);
    vnorm_.init(1 << 15);
    unorm_.init(1 << 15);
    hann_.resize(2 * kHannHalf + 2);
    for (int i = 0; i <= 2 * kHannHalf; ++i) {
        const double u = (double)i / kHannHalf - 1.0;
        hann_[(size_t)i] = (float)(0.5 + 0.5 * std::cos(kPiD * u));
    }
    hann_[2 * kHannHalf + 1] = 0.0f;
    const int bits = 11;
    for (int i = 0; i < kFft; ++i) {
        int r = 0;
        for (int b = 0; b < bits; ++b) r = (r << 1) | ((i >> b) & 1);
        bitRev_[(size_t)i] = (uint16_t)r;
    }
    for (int i = 0; i < kFft / 2; ++i) {
        const double a = -kTwoPi * (double)i / kFft;
        twiddle_[(size_t)i] = {(float)std::cos(a), (float)std::sin(a)};
    }
    reset();
}

void VoiceShifter::resetSynthesisOnly() {
    in_.clear();
    vacc_.clear();
    uacc_.clear();
    wacc_.clear();
    vnorm_.clear();
    unorm_.clear();
    inPos_ = 0;
    outPos_ = -latency_;
    mkHead_ = mkCount_ = 0;
    holdCount_ = kMaxHold;
    fV_ = 1.0f;
    fU_ = clampv(p_.formant, 0.5f, 2.0f);
    formantV_ = fU_;
    uPos_ = 0.0;
    vState_ = 0;
    synPos_ = 0.0;
    lastC_ = -1e18;
    lastRout_ = 0.0;
    scanFrom_ = -1e18;
    lastMarkPos_ = 0;
    lastRatio_ = 1.0f;
    lastPull_ = 0.0f;
    pNextGuessed_ = false;
    wasTrackOnly_ = false;
    cepValid_ = false;
    cepSmooth_.fill(0.0f);
    atCorr_ = 0.0f;
    vibPhase_ = 0.0f;
    lastInF0_ = lastOutF0_ = 0.0f;
}

void VoiceShifter::reset() {
    tracker_.reset();
    resetSynthesisOnly();
    stalls_ = voicedGrains_ = unvoicedGrains_ = 0;
}

void VoiceShifter::pushMark(const Mark& m) {
    if (mkCount_ == kMk) popFrontMark();
    mk_[(size_t)((mkHead_ + mkCount_) & (kMk - 1))] = m;
    ++mkCount_;
}

int64_t VoiceShifter::peakNear(int64_t lo, int64_t hi) const {
    int64_t best = lo;
    float bv = -1.0f;
    for (int64_t i = lo; i <= hi; ++i) {
        // light smoothing so a single noisy sample cannot win
        const float v = std::fabs(in_[i - 1] + 2.0f * in_[i] + in_[i + 1]);
        if (v > bv) { bv = v; best = i; }
    }
    return best;
}

int64_t VoiceShifter::refineMark(int64_t prevPos, int64_t pred, float T) const {
    const int half = std::max(8, (int)std::min(0.375f * T, 0.6f * (float)hmax_));
    const int r = std::max(2, (int)std::min(0.2f * T, 0.33f * (float)hmax_));
    double eref = 0.0;
    for (int k = -half; k < half; ++k) { const float a = in_[prevPos + k]; eref += (double)a * a; }
    if (eref < 1e-12) return pred;
    auto score = [&](int64_t c) {
        double cr = 0.0, ec = 0.0;
        for (int k = -half; k < half; ++k) {
            const float b = in_[c + k];
            cr += (double)in_[prevPos + k] * b;
            ec += (double)b * b;
        }
        return cr / std::sqrt(eref * ec + 1e-20);
    };
    double best = -2.0;
    int64_t bestPos = pred;
    for (int64_t c = pred - r; c <= pred + r; c += 2) {
        const double s = score(c);
        if (s > best) { best = s; bestPos = c; }
    }
    const int64_t c0 = bestPos;
    for (int64_t c = c0 - 1; c <= c0 + 1; c += 2) {
        const double s = score(c);
        if (s > best) { best = s; bestPos = c; }
    }
    return bestPos;
}

bool VoiceShifter::placeOneMark() {
    if (mkCount_ == 0) {
        pushMark({0, (float)uStep_, false});
        return true;
    }
    const Mark last = markAt(mkCount_ - 1);
    const int64_t probe = last.pos + (last.voiced ? (int64_t)std::lround(last.period) : (int64_t)uStep_);
    const int decideLook = (int)std::lround(0.004f * fs_);
    if (inPos_ < probe + decideLook) return false;

    const PitchEstimate e = tracker_.at(probe, probe + decideLook);
    bool voiced = e.voiced && e.period >= tMin_ * 0.9f && e.period <= tMax_ * 1.1f;
    float T = e.period;
    int hold = holdCount_;
    if (voiced) {
        hold = 0;
    } else if (last.voiced && hold < kMaxHold && e.rmsDb > std::max(-66.0f, tracker_.noiseFloorDb() + 3.0f) && e.aperiodicity < 0.5f) {
        // Brief dropout inside a vowel: keep going instead of flipping to unvoiced.
        voiced = true;
        T = (e.period > 0.0f && std::fabs(std::log2(e.period / last.period)) < 0.25f) ? e.period : last.period;
        ++hold;
    }

    if (!voiced) {
        holdCount_ = kMaxHold;
        const int64_t pos = last.voiced ? last.pos + (int64_t)std::lround(last.period * 0.5f) : last.pos + uStep_;
        pushMark({pos, (float)uStep_, false});
        return true;
    }

    T = clampv(T, tMin_, tMax_);
    int64_t pos;
    if (last.voiced) {
        // Limit period jumps between consecutive marks (protects against tracker glitches).
        const float Tc = clampv(T, last.period * 0.8f, last.period * 1.25f);
        const int64_t pred = last.pos + (int64_t)std::lround(Tc);
        const int need = (int)std::min(0.2f * Tc, 0.33f * (float)hmax_) + (int)std::min(0.375f * Tc, 0.6f * (float)hmax_) + 8;
        if (inPos_ < pred + need) return false;  // wait for the correlation window
        pos = refineMark(last.pos, pred, Tc);
        T = Tc;
    } else {
        // Voicing onset: anchor on the strongest peak of the most recent ~0.6 period,
        // looking back over the unvoiced marks that preceded it.
        int64_t lo = probe - (int64_t)std::lround(0.6f * T);
        for (int i = mkCount_ - 1; i >= 0; --i) {
            const Mark& m = markAt(i);
            if (m.voiced) { lo = std::max(lo, m.pos + (int64_t)std::lround(0.6f * m.period)); break; }
        }
        lo = std::min(lo, probe);
        pos = peakNear(lo, probe + 4);
        while (mkCount_ > 1 && !markAt(mkCount_ - 1).voiced && markAt(mkCount_ - 1).pos >= pos) --mkCount_;
    }
    holdCount_ = hold;
    pushMark({pos, T, true});
    return true;
}

int VoiceShifter::nearestMark(double t) const {
    if (mkCount_ == 0) return -1;
    int i = mkCount_ - 1;
    while (i > 0 && (double)markAt(i).pos > t) --i;
    if (i + 1 < mkCount_) {
        const double dA = std::fabs((double)markAt(i).pos - t);
        const double dB = std::fabs((double)markAt(i + 1).pos - t);
        if (dB < dA) return i + 1;
    }
    return i;
}

float VoiceShifter::mapF0(float f0in, float dtSec) {
    float lf = std::log2(std::max(f0in, 20.0f));
    const float ref = p_.refF0 > 0.0f ? p_.refF0 : medianF0();
    if (ref > 0.0f && std::fabs(p_.expressiveness - 1.0f) > 1e-3f) {
        const float lr = std::log2(ref);
        lf = lr + p_.expressiveness * (lf - lr);
    }
    lf += p_.semitones / 12.0f;
    if (p_.robot) lf = std::log2(std::max(p_.robotHz, 30.0f));
    if (p_.autotune && p_.autotuneAmount > 0.0f) {
        const float note = 12.0f * (lf - std::log2(440.0f)) + 69.0f;
        const float target = snapToScale(note, p_.key, p_.scale);
        const float corr = target - note;
        const float alpha = p_.retuneMs <= 0.5f ? 1.0f : 1.0f - std::exp(-dtSec / (p_.retuneMs * 0.001f));
        if (std::fabs(corr - atCorr_) > 2.0f) atCorr_ = corr;  // new note: no glide from far away
        atCorr_ += alpha * (corr - atCorr_);
        lf += clampv(p_.autotuneAmount, 0.0f, 1.0f) * atCorr_ / 12.0f;
    }
    if (p_.vibratoCents > 0.0f) {
        lf += p_.vibratoCents / 1200.0f * std::sin(vibPhase_);
        vibPhase_ += kTwoPi * p_.vibratoRate * dtSec;
        if (vibPhase_ > kTwoPi) vibPhase_ -= kTwoPi;
    }
    lf = clampv(lf, std::log2(40.0f), std::log2(1500.0f));
    return std::exp2(lf);
}

void VoiceShifter::updateHistogram(float f0) {
    const int bin = (int)(48.0f * std::log2(f0 / 40.0f));
    if (bin < 0 || bin >= (int)hist_.size()) return;
    constexpr float kDecay = 0.99967f;  // ~20 s memory at ~150 updates/s
    for (float& h : hist_) h *= kDecay;
    hist_[(size_t)bin] += 1.0f;
    if (++histUpdates_ % 32 == 0) {
        float total = 0.0f;
        for (float h : hist_) total += h;
        if (total < 20.0f) return;
        float acc = 0.0f;
        for (size_t i = 0; i < hist_.size(); ++i) {
            acc += hist_[i];
            if (acc >= total * 0.5f) { medianF0_ = 40.0f * std::exp2(((float)i + 0.5f) / 48.0f); break; }
        }
    }
}

void VoiceShifter::fft(std::array<Complex, kFft>& data, bool inverse) const {
    for (int i = 0; i < kFft; ++i) {
        const int j = bitRev_[(size_t)i];
        if (j > i) std::swap(data[(size_t)i], data[(size_t)j]);
    }
    for (int len = 2; len <= kFft; len <<= 1) {
        const int half = len >> 1, stride = kFft / len;
        for (int i = 0; i < kFft; i += len) {
            for (int j = 0; j < half; ++j) {
                const Complex w = twiddle_[(size_t)(j * stride)];
                const Complex wc = inverse ? Complex{w.re, -w.im} : w;
                const Complex a = data[(size_t)(i + j)];
                const Complex b = data[(size_t)(i + j + half)];
                const Complex v{b.re * wc.re - b.im * wc.im, b.re * wc.im + b.im * wc.re};
                data[(size_t)(i + j)] = {a.re + v.re, a.im + v.im};
                data[(size_t)(i + j + half)] = {a.re - v.re, a.im - v.im};
            }
        }
    }
    if (inverse) {
        const float scale = 1.0f / kFft;
        for (Complex& v : data) { v.re *= scale; v.im *= scale; }
    }
}

void VoiceShifter::applyFormantCorrection(float pitchRatio, float formantRatio, float f0out, bool resetCep) {
    spectrum_ = fft_;
    float maxMagSq = 0.0f;
    for (int k = 0; k <= kFft / 2; ++k) {
        const Complex v = fft_[(size_t)k];
        maxMagSq = std::max(maxMagSq, v.re * v.re + v.im * v.im);
    }
    // Relative -50 dB spectral floor prevents deep stop-band cliffs above voice harmonics from
    // inducing cepstral Gibbs ripple across the low-frequency pitch/F1 region.
    const float floorSq = maxMagSq * 1e-5f + 1e-12f;
    for (int k = 0; k < kFft; ++k) {
        const Complex v = fft_[(size_t)k];
        logMag_[(size_t)k] = 0.5f * std::log(v.re * v.re + v.im * v.im + floorSq);
        fft_[(size_t)k] = {logMag_[(size_t)k], 0.0f};
    }
    fft(fft_, true);
    // Keep smooth vocal-tract quefrencies (<= 64 bins = 1.33 ms @ 48 kHz, and safely below f0)
    // and smooth the cepstrum across consecutive voiced grains so truncated-grain variance
    // never causes grain-to-grain formant warble or waveform decorrelation.
    const int maxKeep = std::min(kCepstralKeep, 64);
    const int keep = clampv((int)(0.75f * fs_ / std::max(f0out, 60.0f)), 20, maxKeep);
    const float cepAlpha = (resetCep || !cepValid_) ? 1.0f : 0.30f;
    for (int k = 0; k <= maxKeep; ++k) {
        cepSmooth_[(size_t)k] += cepAlpha * (fft_[(size_t)k].re - cepSmooth_[(size_t)k]);
    }
    cepValid_ = true;
    fft_.fill({});
    const int taperStart = (keep * 2) / 3;
    fft_[0] = {cepSmooth_[0], 0.0f};
    for (int k = 1; k <= keep; ++k) {
        float w = 1.0f;
        if (k > taperStart) {
            const float u = (float)(k - taperStart) / (float)std::max(1, keep - taperStart + 1);
            w = 0.5f * (1.0f + std::cos(kPi * u));
        }
        const float c = cepSmooth_[(size_t)k] * w;
        fft_[(size_t)k] = {c, 0.0f};
        fft_[(size_t)(kFft - k)] = {c, 0.0f};
    }
    fft(fft_, false);

    constexpr int half = kFft / 2;
    auto envelope = [&](float bin) {
        const float b = clampv(bin, 0.0f, (float)half);
        const int i = (int)b;
        const int j = std::min(i + 1, half);
        const float t = b - (float)i;
        return fft_[(size_t)i].re * (1.0f - t) + fft_[(size_t)j].re * t;
    };
    const float sampleRatio = pitchRatio / formantRatio;
    const float binHz = fs_ / (float)kFft;
    const float f0Safe = std::max(f0out, 60.0f);
    constexpr float kMaxGain = 3.9810717f;  // +12 dB (24 dB peak-to-valley formant contrast)
    // Apply identical real gain to positive and conjugate-negative bins so the IFFT stays
    // strictly real-valued (preserving Hermitian symmetry). Smoothly preserve the fundamental
    // bin region (<= f0) so extreme downward pitch + upward formant shifts never hollow out F0.
    for (int k = 0; k <= half; ++k) {
        const float hz = (float)k * binHz;
        const float blend = clampv((hz - f0Safe) / f0Safe, 0.0f, 1.0f);
        const float logDiff = (envelope((float)k * sampleRatio) - envelope((float)k)) * blend;
        const float correction = clampv(std::exp(logDiff), 1.0f / kMaxGain, kMaxGain);
        Complex& pos = spectrum_[(size_t)k];
        pos.re *= correction;
        pos.im *= correction;
        if (k > 0 && k < half) {
            Complex& neg = spectrum_[(size_t)(kFft - k)];
            neg.re *= correction;
            neg.im *= correction;
        }
    }
    fft_ = spectrum_;
    fft(fft_, true);
}

void VoiceShifter::addGrainV(double inCenter, float lin, float rin, double outCenter, float pitchRatio, float formantRatio, float f0out, bool resetCep) {
    const int64_t j0 = (int64_t)std::ceil(outCenter - (double)lin / pitchRatio);
    const int64_t j1 = (int64_t)std::floor(outCenter + (double)rin / pitchRatio);
    const int count = (int)(j1 - j0 + 1);
    const bool correct = std::fabs(formantRatio / pitchRatio - 1.0f) > 0.01f && count > 0 && count <= kFft;
    const float invL = 1.0f / lin, invR = 1.0f / rin;
    int pad = 0;
    if (correct) {
        fft_.fill({});
        // Filter a slightly wider softly-tapered neighborhood around the grain, then apply the
        // exact synthesis Hann window `w` afterward so `vacc_ / vnorm_` never divides filter
        // ringing by tiny edge weights `w -> 0`.
        const int maxGuard = std::min(64, (kFft - count) / 2);
        const int64_t g0 = j0 - maxGuard;
        const int64_t g1 = j1 + maxGuard;
        const int gCount = (int)(g1 - g0 + 1);
        pad = (kFft - gCount) / 2;
        const double maxIn = (double)(inPos_ - 3);
        const double minIn = (double)(inPos_ - (int64_t)in_.size() + 4);
        double energy = 0.0;
        for (int64_t j = g0; j <= g1; ++j) {
            const double u = ((double)j - outCenter) * pitchRatio;
            const double pos = clampv(inCenter + u, minIn, maxIn);
            float s = in_.readCubic(pos);
            // Smooth cosine fade over the outer guard bands into the zero-padded FFT buffer.
            if (maxGuard > 0) {
                const int dL = (int)(j - g0);
                const int dR = (int)(g1 - j);
                const int d = std::min(dL, dR);
                if (d < maxGuard) {
                    const float t = 0.5f * (1.0f - std::cos(kPi * (float)(d + 1) / (float)(maxGuard + 1)));
                    s *= t;
                }
            }
            fft_[(size_t)(pad + (int)(j - g0))] = {s, 0.0f};
            if (j >= j0 && j <= j1) {
                const float uw = u < 0.0f ? (float)u * invL : (float)u * invR;
                const float w = (uw <= -1.0f || uw >= 1.0f) ? 0.0f : hann(uw);
                const float ws = w * s;
                energy += (double)ws * ws;
            }
        }
        fft(fft_, false);
        applyFormantCorrection(pitchRatio, formantRatio, f0out, resetCep);
        const int grainOff = pad + maxGuard;
        double correctedEnergy = 0.0;
        for (int k = 0; k < count; ++k) {
            const int64_t j = j0 + k;
            const double u = ((double)j - outCenter) * pitchRatio;
            const float uw = u < 0.0f ? (float)u * invL : (float)u * invR;
            const float w = (uw <= -1.0f || uw >= 1.0f) ? 0.0f : hann(uw);
            const float ws = w * fft_[(size_t)(grainOff + k)].re;
            correctedEnergy += (double)ws * ws;
        }
        const float scale = correctedEnergy > 1e-20 ? (float)std::sqrt(energy / correctedEnergy) : 0.0f;
        for (int k = 0; k < count; ++k) fft_[(size_t)(grainOff + k)].re *= scale;
        pad = grainOff;
    }
    const int64_t jStart = std::max(j0, outPos_);
    for (int64_t j = jStart; j <= j1; ++j) {
        const double u = ((double)j - outCenter) * pitchRatio;
        const float uw = u < 0.0f ? (float)u * invL : (float)u * invR;
        if (uw <= -1.0f || uw >= 1.0f) continue;
        const float w = hann(uw);
        const float sample = w * (correct ? fft_[(size_t)(pad + (int)(j - j0))].re : in_.readCubic(inCenter + u));
        vacc_[j] += sample;
        vnorm_[j] += w;
    }
}

void VoiceShifter::addGrainU(double inCenter, float hin, double outCenter, float f, float gain) {
    const double hout = (double)hin / f;
    const int64_t j0 = (int64_t)std::ceil(outCenter - hout);
    const int64_t j1 = (int64_t)std::floor(outCenter + hout);
    const int64_t jStart = std::max(j0, outPos_);
    const float invH = 1.0f / hin;
    for (int64_t j = jStart; j <= j1; ++j) {
        const double u = ((double)j - outCenter) * f;
        const float uw = (float)u * invH;
        if (uw <= -1.0f || uw >= 1.0f) continue;
        const float w = hann(uw);
        // unorm_ stays at 0.5*sum(w) ~= 1.0 (matching vnorm_ ~= 1.0) so `gain` is NOT cancelled
        // by OLA normalization when incoherent jitter boosts consonant RMS.
        uacc_[j] += gain * w * in_.readCubic(inCenter + u);
        unorm_[j] += 0.5f * w;
    }
}

void VoiceShifter::runUnvoicedStream(int64_t outEnd) {
    const float fTarget = clampv(p_.formant, 0.5f, 2.0f);
    for (int guard = 0; guard < 16384; ++guard) {
        const float f = fU_;
        const float hin = (float)hu_;
        const double hout = (double)hin / f;
        if (uPos_ - hout >= (double)outEnd) return;
        // Decorrelate overlapping noise grains when the formant ratio is not 1,
        // otherwise they comb-filter each other ("metallic" consonants).
        const float jAmt = clampv(std::fabs(f - 1.0f) * 8.0f, 0.0f, 1.0f) * clampv(p_.unvoicedJitter, 0.0f, 1.0f);
        double src = uPos_ + (double)(jAmt * rng_.bipolar() * hin * 0.5f);
        src = std::min(src, (double)(inPos_ - (int64_t)hin - 3));
        const float gain = 0.5f + (0.8165f - 0.5f) * jAmt;  // coherent (sum w = 2) .. incoherent (sum w^2 = 1.5)
        addGrainU(src, hin, uPos_, f, gain);
        const double step = hout * 0.5;
        uPos_ += step;
        fU_ += (fTarget - fU_) * (1.0f - std::exp(-(float)step / (0.03f * fs_)));
        ++unvoicedGrains_;
    }
}

void VoiceShifter::runVoicedStream(int64_t outEnd) {
    for (int guard = 0; guard < 4096; ++guard) {
        bool onset = false;
        int idx = -1;
        if (vState_ == 0) {
            for (int i = 0; i < mkCount_; ++i) {
                const Mark& mm = markAt(i);
                if (mm.voiced && (double)mm.pos > scanFrom_) { idx = i; break; }
            }
            if (idx < 0) return;
            const Mark& m0 = markAt(idx);
            const double lout = std::min(m0.period, (float)hmax_) / fV_;
            if ((double)m0.pos - lout >= (double)outEnd) return;
            synPos_ = (double)m0.pos;
            vState_ = 1;
            onset = true;
        } else {
            if (pNextGuessed_) {
                // The previous step guessed the period; correct it now that the next mark exists.
                for (int i = mkCount_ - 1; i >= 0; --i) {
                    const Mark& mm = markAt(i);
                    if (mm.pos <= lastMarkPos_) break;
                    if (i > 0 && markAt(i - 1).pos == lastMarkPos_) {
                        if (mm.voiced)
                            synPos_ = lastC_ + (double)(mm.pos - lastMarkPos_) / lastRatio_ +
                                      (double)lastPull_ * ((double)lastMarkPos_ - lastC_);
                        pNextGuessed_ = false;
                        break;
                    }
                }
            }
            idx = nearestMark(synPos_);
            if (idx < 0) return;
        }
        const Mark& m = markAt(idx);
        if (!onset) {
            // Running ahead of the analysis: wait unless the output needs this grain now.
            if (idx == mkCount_ - 1 && synPos_ - (double)m.pos > 0.5 * m.period) {
                const double loutEst = std::min(m.period, (float)lmax_) / fV_;
                if (synPos_ - loutEst >= (double)outEnd) return;
                ++stalls_;
            }
            // Only treat a large distance from the newest voiced mark as a gap once analysis has
            // actually moved past it (or it is far behind); brief low-latency analysis stalls
            // inside a sustained vowel should reuse the latest voiced grain instead of dropping to noise.
            const double maxDist = (idx + 1 < mkCount_) ? 0.75 * m.period : 1.35 * m.period;
            const bool gap = !m.voiced || std::fabs((double)m.pos - synPos_) > maxDist;
            if (gap) {
                // Voiced segment ended: fade the voicing weight out over the last grain's tail.
                const int64_t start = std::max((int64_t)std::ceil(lastC_), outPos_);
                const double rl = std::max(lastRout_, 0.002 * fs_);
                const int64_t end = start + (int64_t)rl;
                for (int64_t j = start; j <= end; ++j) wacc_[j] = hann((float)((double)(j - start) / rl));
                const int64_t clearTo = (int64_t)std::floor(synPos_) + 1;
                for (int64_t j = end + 1; j <= clearTo; ++j) wacc_[j] = 0.0f;
                vState_ = 0;
                scanFrom_ = m.voiced ? std::max(lastC_, synPos_ - 0.5 * m.period) : (double)m.pos;
                if (m.voiced && (double)m.pos > synPos_) scanFrom_ = (double)m.pos - 1.0;
                continue;
            }
        }

        const Mark* prev = idx > 0 ? &markAt(idx - 1) : nullptr;
        const Mark* next = idx + 1 < mkCount_ ? &markAt(idx + 1) : nullptr;
        const float Ta = m.period;
        const float pNext = (next && next->voiced) ? (float)(next->pos - m.pos) :
                            (!onset && prev && prev->voiced) ? (float)(m.pos - prev->pos) : Ta;
        const float pPrev = (!onset && prev && prev->voiced) ? (float)(m.pos - prev->pos) : Ta;
        const float f0in = fs_ / Ta;
        const float f0out = mapF0(f0in, lastOutF0_ > 0.0f ? 1.0f / lastOutF0_ : 0.005f);
        const float ratio = f0out / f0in;
        const float f = ratio;
        float lin = onset ? std::min(Ta, (float)hmax_) : std::min(pPrev, (float)lmax_);
        lin = std::max(8.0f, std::min(lin, (float)loutMax_ * f));
        float rin = std::min(pNext, (float)hmax_);
        rin = std::max(8.0f, std::min(rin, (float)(inPos_ - 3 - m.pos)));
        const double lout = (double)lin / f;
        if (!onset && synPos_ - lout >= (double)outEnd) return;

        float Ts = pNext / ratio;
        // Near identity, pull the synthesis instants back onto the analysis marks so that
        // "no change" really is transparent (no drift between the V and U streams).
        const float pull = clampv(1.0f - std::fabs(ratio - 1.0f) / 0.02f, 0.0f, 1.0f);
        Ts += pull * (float)((double)m.pos - synPos_);
        Ts = clampv(Ts, 16.0f, 4.0f * tMax_);
        addGrainV((double)m.pos, lin, rin, synPos_, f, formantV_, f0out, onset);

        if (onset) {
            const int64_t a = std::max((int64_t)std::ceil(synPos_ - lout), outPos_);
            // Accumulate (not overwrite): a previous segment's fade-out may still overlap.
            for (int64_t j = a; j <= (int64_t)std::floor(synPos_); ++j)
                wacc_[j] = std::min(1.0f, wacc_[j] + hann((float)(((double)j - synPos_) / lout)));
        }
        const int64_t fillTo = (int64_t)std::floor(synPos_ + Ts);
        const int64_t fillFrom = onset ? (int64_t)std::floor(synPos_) + 1 : (int64_t)std::floor(std::min(lastC_, synPos_)) + 1;
        for (int64_t j = std::max(fillFrom, outPos_); j <= fillTo; ++j) wacc_[j] = 1.0f;

        lastMarkPos_ = m.pos;
        lastRatio_ = ratio;
        lastPull_ = pull;
        pNextGuessed_ = !(next && next->voiced);
        lastC_ = synPos_;
        lastRout_ = (double)rin / f;
        synPos_ += Ts;
        fV_ += (ratio - fV_) * (1.0f - std::exp(-Ts / (0.03f * fs_)));
        formantV_ += (clampv(p_.formant, 0.5f, 2.0f) - formantV_) * (1.0f - std::exp(-Ts / (0.03f * fs_)));
        lastInF0_ = f0in;
        lastOutF0_ = f0out;
        updateHistogram(f0in);
        ++voicedGrains_;
    }
}

void VoiceShifter::processTrackOnly(const float* x, int n) {
    tracker_.push(x, n);
    inPos_ += n;
    wasTrackOnly_ = true;
    const PitchEstimate e = tracker_.at(inPos_ - 1, inPos_);
    const bool voiced = e.voiced && e.period >= tMin_ * 0.9f && e.period <= tMax_ * 1.1f;
    vState_ = voiced ? 1 : 0;
    if (voiced) {
        lastInF0_ = fs_ / clampv(e.period, tMin_, tMax_);
        updateHistogram(lastInF0_);
    } else {
        lastInF0_ = 0.0f;
    }
    lastOutF0_ = 0.0f;
}

void VoiceShifter::process(const float* x, float* y, int n) {
    // Coming back from track-only mode the synthesis buffers restart at inPos_ = 0, so the pitch
    // tracker has to restart as well. Its estimates live on its own absolute timeline and at() only
    // accepts estimates that ended before the requested position: with the tracker left on the old
    // timeline every lookup fails, every mark is placed as unvoiced, and the output is the unshifted
    // voice until the audio engine is restarted.
    if (wasTrackOnly_) reset();
    for (int i = 0; i < n; ++i) in_[inPos_ + i] = x[i];
    tracker_.push(x, n);
    inPos_ += n;
    const int64_t outEnd = inPos_ - latency_;
    while (placeOneMark()) {}
    runUnvoicedStream(outEnd);
    runVoicedStream(outEnd);

    for (int i = 0; i < n; ++i) {
        const int64_t j = outPos_ + i;
        float w = clampv(wacc_[j], 0.0f, 1.0f);
        const float vn = vnorm_[j], un = unorm_[j];
        const float denom = vn * w + un * (1.0f - w);
        y[i] = denom > 1e-6f ? (vacc_[j] * w + uacc_[j] * (1.0f - w)) / denom : 0.0f;
        vacc_[j] = uacc_[j] = wacc_[j] = vnorm_[j] = unorm_[j] = 0.0f;
    }
    outPos_ += n;
    const double keep = std::min(synPos_, (double)outPos_) - 2.0 * tMax_;
    while (mkCount_ > 2 && (double)markAt(1).pos < keep) popFrontMark();
    if (vState_ == 0 && lastC_ < (double)outPos_ - 0.1 * fs_) lastOutF0_ = 0.0f;
}

}  // namespace qs
