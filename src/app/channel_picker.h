// Reduces a multi-channel microphone to one channel.
// Laptop "microphone arrays" often deliver 2-4 raw capsules; on some machines one channel is
// in anti-phase, so the usual (L+R)/2 down-mix cancels most of the voice (quiet, thin, no
// fundamental -> pitch errors and a weak effect). Picking the strongest single channel is
// immune to that and to dead channels, and costs at most ~3 dB of noise averaging.
#pragma once
#include <algorithm>
#include <cmath>

namespace qs {

class ChannelPicker {
public:
    static constexpr int kMaxCh = 8;
    static constexpr int kFade = 480;  // 10 ms cross-fade when switching channel

    void reset() {
        sel_ = prev_ = fade_ = blocks_ = 0;
        std::fill(energy_, energy_ + kMaxCh, 0.0f);
        cxy_ = cxx_ = cyy_ = 0.0;
        corr_ = 0.0f;
    }

    // x: n interleaved frames of ch channels -> out: n mono samples.
    void process(const float* x, int ch, int n, float* out) {
        if (ch <= 1) {
            std::copy(x, x + n, out);
            return;
        }
        const int nc = std::min(ch, kMaxCh);
        float e[kMaxCh] = {};
        double xy = 0.0, xx = 0.0, yy = 0.0;
        for (int i = 0; i < n; ++i) {
            const float* f = x + (size_t)i * (size_t)ch;
            for (int c = 0; c < nc; ++c) e[c] += f[c] * f[c];
            xy += (double)f[0] * f[1];
            xx += (double)f[0] * f[0];
            yy += (double)f[1] * f[1];
        }
        const float inv = 1.0f / (float)std::max(1, n);
        for (int c = 0; c < nc; ++c) energy_[c] += 0.02f * (e[c] * inv - energy_[c]);  // ~0.5 s at 10 ms blocks
        cxy_ = 0.98 * cxy_ + xy;
        cxx_ = 0.98 * cxx_ + xx;
        cyy_ = 0.98 * cyy_ + yy;
        if (sel_ >= nc) sel_ = 0;
        if (++blocks_ >= 50) {  // re-evaluate about twice a second, with 3 dB hysteresis
            blocks_ = 0;
            int best = sel_;
            for (int c = 0; c < nc; ++c)
                if (energy_[c] > 2.0f * energy_[best]) best = c;
            if (best != sel_) {
                prev_ = sel_;
                sel_ = best;
                fade_ = kFade;
            }
            const double den = std::sqrt(cxx_ * cyy_);
            corr_ = den > 1e-12 ? (float)(cxy_ / den) : 0.0f;
        }
        for (int i = 0; i < n; ++i) {
            const float* f = x + (size_t)i * (size_t)ch;
            float v = f[sel_];
            if (fade_ > 0) {
                const float a = (float)fade_ / (float)kFade;
                v = a * f[prev_] + (1.0f - a) * v;
                --fade_;
            }
            out[i] = v;
        }
    }

    int selected() const { return sel_; }
    float correlation() const { return corr_; }  // ch0 vs ch1, -1 = anti-phase

private:
    int sel_ = 0, prev_ = 0, fade_ = 0, blocks_ = 0;
    float energy_[kMaxCh] = {};
    double cxy_ = 0.0, cxx_ = 0.0, cyy_ = 0.0;
    float corr_ = 0.0f;
};

}  // namespace qs
