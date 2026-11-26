#include "effects.h"

namespace qs {

void Reverb::prepare(float fs) {
    // Freeverb tunings (44.1 kHz) scaled to the running rate.
    static const int combT[8] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
    static const int apT[4] = {556, 441, 341, 225};
    const float k = fs / 44100.0f;
    for (int i = 0; i < 8; ++i) combs_[(size_t)i].buf.assign((size_t)std::max(8, (int)(combT[i] * k)), 0.0f);
    for (int i = 0; i < 4; ++i) aps_[(size_t)i].buf.assign((size_t)std::max(8, (int)(apT[i] * k)), 0.0f);
    pre_.highpass(fs, 200.0, 0.707);
    reset();
}

void Reverb::reset() {
    for (auto& c : combs_) { std::fill(c.buf.begin(), c.buf.end(), 0.0f); c.idx = 0; c.store = 0.0f; }
    for (auto& a : aps_) { std::fill(a.buf.begin(), a.buf.end(), 0.0f); a.idx = 0; }
    pre_.reset();
}

void Reverb::set(float size, float damp) {
    fb_ = 0.70f + 0.28f * clampv(size, 0.0f, 1.0f);
    d1_ = 0.4f * clampv(damp, 0.0f, 1.0f);
    d2_ = 1.0f - d1_;
}

float Reverb::process(float x) {
    const float in = pre_.process(x) * 0.03f;
    float acc = 0.0f;
    for (auto& c : combs_) acc += c.process(in, fb_, d1_, d2_);
    for (auto& a : aps_) acc = a.process(acc);
    return acc;
}

}  // namespace qs
