#include "pitch_tracker.h"
#include <algorithm>

namespace qs {

void PitchTracker::prepare(float fs) {
    fs_ = fs;
    fsd_ = fs / (float)kD;
    ctxSpan_ = (int64_t)std::lround(0.040f * fs);
    // 4th-order low-pass well below the decimated Nyquist: also emphasises the fundamental.
    aa1_.lowpass(fs, 1700.0, 0.5412);
    aa2_.lowpass(fs, 1700.0, 1.3066);
    dbuf_.init(4096);
    hopD_ = std::max(1, (int)std::lround(0.0025f * fsd_));  // 2.5 ms hop
    W_ = std::max(16, (int)std::lround(0.010f * fsd_));     // 10 ms integration window
    setRange(fmin_, fmax_);
    reset();
}

void PitchTracker::reset() {
    aa1_.reset();
    aa2_.reset();
    dbuf_.clear();
    n_ = nd_ = 0;
    sinceHop_ = 0;
    head_ = count_ = 0;
    hist_.fill(PitchEstimate{});
    prevTau_ = 0.0f;
    prevAge_ = 1000;
    noiseFloorDb_ = -75.0f;
    medCount_ = 0;
    lhist_.fill(0.0f);
    lhMass_ = 0.0f;
    lhTick_ = 0;
    refTau_ = 0.0f;
}

void PitchTracker::setRange(float fminHz, float fmaxHz) {
    fmin_ = clampv(fminHz, 40.0f, 400.0f);
    fmax_ = clampv(fmaxHz, fmin_ * 2.0f, 1600.0f);
    tauMin_ = std::max(2, (int)std::floor(fsd_ / fmax_));
    tauMax_ = std::max(tauMin_ + 4, (int)std::ceil(fsd_ / fmin_));
    seg_.assign((size_t)(W_ + tauMax_ + 2), 0.0f);
    d_.assign((size_t)tauMax_ + 2, 0.0f);
    cm_.assign((size_t)tauMax_ + 2, 1.0f);
}

void PitchTracker::push(const float* x, int n) {
    for (int i = 0; i < n; ++i) {
        const float y = aa2_.process(aa1_.process(x[i]));
        ++n_;
        if ((n_ % kD) == 0) {
            dbuf_[nd_++] = y;
            if (++sinceHop_ >= hopD_) {
                sinceHop_ = 0;
                analyse();
            }
        }
    }
}

int PitchTracker::localMin(int tau) const {
    // walk downhill on the CMND curve from tau
    int t = clampv(tau, tauMin_, tauMax_);
    for (int guard = 0; guard < 8; ++guard) {
        if (t > tauMin_ && cm_[(size_t)t - 1] < cm_[(size_t)t]) --t;
        else if (t < tauMax_ && cm_[(size_t)t + 1] < cm_[(size_t)t]) ++t;
        else break;
    }
    return t;
}

void PitchTracker::analyse() {
    PitchEstimate e;
    e.end = n_;
    const int span = W_ + tauMax_;
    if (nd_ < span + 2) {
        e.center = n_;
        hist_[(size_t)head_] = e;
        head_ = (head_ + 1) % kHist;
        count_ = std::min(count_ + 1, kHist);
        return;
    }
    float* s = seg_.data();
    const int64_t base = nd_ - span;
    for (int k = 0; k < span; ++k) s[k] = dbuf_[base + k];

    // Backward-looking YIN: compare the newest W samples with the signal tau earlier.
    const int j0 = span - W_;
    double e0 = 0.0;
    for (int j = j0; j < span; ++j) e0 += (double)s[j] * s[j];
    double e1 = e0;
    double runSum = 0.0;
    cm_[0] = 1.0f;
    for (int tau = 1; tau <= tauMax_; ++tau) {
        e1 += (double)s[j0 - tau] * s[j0 - tau] - (double)s[span - tau] * s[span - tau];
        double cross = 0.0;
        const float* a = s + j0;
        const float* b = s + j0 - tau;
        for (int j = 0; j < W_; ++j) cross += (double)a[j] * b[j];
        double dv = e0 + e1 - 2.0 * cross;
        if (dv < 0.0) dv = 0.0;
        d_[(size_t)tau] = (float)dv;
        runSum += dv;
        cm_[(size_t)tau] = runSum > 1e-20 ? (float)(dv * tau / runSum) : 1.0f;
    }
    cm_[(size_t)tauMax_ + 1] = 1.0f;

    // Earliest dip that is nearly as deep as the deepest one. A margin relative to the
    // global minimum (instead of YIN's fixed absolute threshold) keeps a band-limited mic
    // (laptop arrays and headsets cut most of a male fundamental) from turning the
    // half-period dip into the pick, while still preferring the true period over its
    // sub-harmonics at 2x/3x.
    float gm = 2.0f;
    int gmTau = tauMin_;
    for (int tau = tauMin_; tau <= tauMax_; ++tau)
        if (cm_[(size_t)tau] < gm) { gm = cm_[(size_t)tau]; gmTau = tau; }
    const float margin = marginAbs_ + marginRel_ * gm;
    int tauSel = gmTau;
    for (int tau = tauMin_; tau <= tauMax_; ++tau) {
        if (cm_[(size_t)tau] <= gm + margin) {
            while (tau + 1 <= tauMax_ && cm_[(size_t)tau + 1] < cm_[(size_t)tau]) ++tau;
            tauSel = tau;
            break;
        }
    }

    // Octave arbitration: when the dip at 2x or 1/2 the lag is almost as good, prefer the
    // candidate closest to the recent pitch and to this speaker's long-term pitch. The
    // long-term prior matters most at voicing onsets, where there is no recent pitch.
    {
        const bool recent = prevTau_ > 0.0f && prevAge_ < 40;
        if (recent || refTau_ > 0.0f) {
            auto cost = [&](int t) {
                float c = cm_[(size_t)t];
                if (recent) c += contW_ * std::fabs(std::log2((float)t / prevTau_));
                if (refTau_ > 0.0f) c += refW_ * std::fabs(std::log2((float)t / refTau_));
                return c;
            };
            int best = tauSel;
            float bestCost = cost(tauSel);
            const int cands[2] = {tauSel * 2, tauSel / 2};
            for (int c : cands) {
                if (c < tauMin_ || c > tauMax_) continue;
                const int lm = localMin(c);
                if (std::abs(lm - c) > std::max(2, c / 8)) continue;
                if (cm_[(size_t)lm] > cm_[(size_t)tauSel] + contTie_) continue;
                const float cc = cost(lm);
                if (cc < bestCost) { bestCost = cc; best = lm; }
            }
            tauSel = best;
        }
    }

    // Octave alternatives, used later to repair short runs of octave errors with context.
    auto refineAt = [&](int t) {
        float tf = (float)t;
        if (t > 1 && t < tauMax_) {
            const float a = cm_[(size_t)t - 1], b = cm_[(size_t)t], c = cm_[(size_t)t + 1];
            const float den = a - 2.0f * b + c;
            if (den > 1e-9f) tf += clampv(0.5f * (a - c) / den, -0.5f, 0.5f);
        }
        return tf;
    };
    auto alt = [&](int t) -> float {
        if (t < tauMin_ || t > tauMax_) return 0.0f;
        const int lm = localMin(t);
        if (std::abs(lm - t) > std::max(2, t / 8) || cm_[(size_t)lm] > 0.5f) return 0.0f;
        return refineAt(lm) * (float)kD;
    };
    e.altLong = alt(tauSel * 2);
    e.altShort = alt((tauSel + 1) / 2);

    // Parabolic refinement.
    float tauF = (float)tauSel;
    if (tauSel > 1 && tauSel < tauMax_) {
        const float a = cm_[(size_t)tauSel - 1], b = cm_[(size_t)tauSel], c = cm_[(size_t)tauSel + 1];
        const float den = a - 2.0f * b + c;
        if (den > 1e-9f) tauF += clampv(0.5f * (a - c) / den, -0.5f, 0.5f);
    }
    const float ap = cm_[(size_t)tauSel];
    const float rms = (float)std::sqrt(e0 / (double)W_);
    const float lvl = gainToDb(rms);

    // Minimum-statistics style noise floor: drops instantly, rises slowly (~4 dB/s).
    if (lvl < noiseFloorDb_) noiseFloorDb_ = lvl;
    else noiseFloorDb_ = std::min(lvl, noiseFloorDb_ + 0.01f);

    const bool voiced = ap < voicingThr_ && lvl > minLevelDb_ && lvl > noiseFloorDb_ + 6.0f;

    float period = tauF * (float)kD;
    if (voiced) {
        // median-of-3 smoothing over consecutive voiced estimates
        if (prevAge_ > 2) medCount_ = 0;
        med_[medCount_ % 3] = period;
        ++medCount_;
        if (medCount_ >= 3) {
            float a = med_[0], b = med_[1], c = med_[2];
            period = std::max(std::min(a, b), std::min(std::max(a, b), c));
        }
        prevTau_ = tauF;
        prevAge_ = 0;
        addToSpeakerHistogram(tauF);
    } else {
        ++prevAge_;
    }

    e.period = period;
    e.aperiodicity = ap;
    e.rmsDb = lvl;
    e.voiced = voiced;
    e.center = n_ - (int64_t)std::lround((W_ + tauF) * 0.5f * kD);
    hist_[(size_t)head_] = e;
    head_ = (head_ + 1) % kHist;
    count_ = std::min(count_ + 1, kHist);
}

void PitchTracker::addToSpeakerHistogram(float tauD) {
    const float f = fsd_ / tauD;
    const int b = (int)std::lround(kBinsPerOct * std::log2(f / kHistBaseHz));
    if (b >= 0 && b < kBins) {
        lhist_[(size_t)b] += 1.0f;
        lhMass_ += 1.0f;
    }
    if (++lhTick_ >= 100) {  // every 0.25 s: slow decay (~10 s memory) and a new mode
        lhTick_ = 0;
        for (float& v : lhist_) v *= 0.975f;
        lhMass_ *= 0.975f;
        refTau_ = 0.0f;
        if (lhMass_ < 120.0f) return;  // ~0.3 s of voiced speech before trusting it
        float bestV = -1.0f;
        int best = -1;
        for (int i = 0; i < kBins; ++i) {
            float v = 0.0f;  // triangular smoothing over +-1.5 semitones
            for (int k = -6; k <= 6; ++k) {
                const int j = i + k;
                if (j >= 0 && j < kBins) v += lhist_[(size_t)j] * (float)(7 - std::abs(k));
            }
            if (v > bestV) { bestV = v; best = i; }
        }
        if (best >= 0) refTau_ = fsd_ / (kHistBaseHz * std::exp2((float)best / (float)kBinsPerOct));
    }
}

float PitchTracker::speakerF0() const { return refTau_ > 0.0f ? fsd_ / refTau_ : 0.0f; }

PitchEstimate PitchTracker::at(int64_t t, int64_t availableUntil) const {
    PitchEstimate best;
    int64_t bestDist = INT64_MAX;
    bool found = false;
    for (int i = 0; i < count_; ++i) {
        const PitchEstimate& e = hist_[(size_t)((head_ - 1 - i + 2 * kHist) % kHist)];
        if (e.end > availableUntil) continue;
        const int64_t dist = e.center > t ? e.center - t : t - e.center;
        if (dist < bestDist) { bestDist = dist; best = e; found = true; }
        else if (found && e.center < t) break;  // centres only get further away from here on
    }
    if (!found || !best.voiced || best.period <= 0.0f || ctxSpan_ <= 0) return best;

    // Context repair: compare with the median period of nearby voiced estimates. A short run
    // of octave errors (missing fundamental, reverb) is folded back onto the majority track.
    float ps[96];
    int np = 0;
    for (int i = 0; i < count_ && np < 96; ++i) {
        const PitchEstimate& e = hist_[(size_t)((head_ - 1 - i + 2 * kHist) % kHist)];
        if (e.end > availableUntil) continue;
        const int64_t dc = e.center - t;
        if (dc < -ctxSpan_) break;
        if (dc > ctxSpan_ || !e.voiced || e.period <= 0.0f) continue;
        ps[np++] = e.period;
    }
    if (np < 5) return best;
    std::nth_element(ps, ps + np / 2, ps + np);
    const float med = ps[np / 2];
    const float r = best.period / med;
    if (r < 0.62f && best.altLong > 0.0f && std::fabs(std::log2(best.altLong / med)) < 0.3f) best.period = best.altLong;
    else if (r > 1.6f && best.altShort > 0.0f && std::fabs(std::log2(best.altShort / med)) < 0.3f) best.period = best.altShort;
    return best;
}

} // namespace qs
