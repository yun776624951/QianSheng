// The AI voice hook in VoiceEngine (ExternalVoice):
//  - while the external voice is silent (loading / late) nothing of the original voice reaches the
//    output, even with "blend original" at 100 % (the same setting without an external voice
//    does pass the voice: proof that the check can fail),
//  - its output replaces the PSOLA voice, delayed by exactly the latency the engine reports,
//  - "voice off" bypasses to the original voice aligned with that latency,
//  - a NaN coming out of it is contained (finite output, chain reset, recovery),
//  - detaching restores the PSOLA voice.
#include <algorithm>
#include <cmath>
#include <vector>
#include "dsp/external_voice.h"
#include "dsp/voice_engine.h"
#include "support/check.h"
#include "support/signals.h"

namespace {

class DelayVoice final : public qs::ExternalVoice {
public:
    enum class Mode { Copy, Silent, Nan };
    DelayVoice(int delay, float gain) : delay_(delay), gain_(gain), line_((size_t)delay + 1, 0.0f) {}
    Mode mode = Mode::Copy;
    void process(const float* in, float* out, int n) noexcept override {
        for (int i = 0; i < n; ++i) {
            line_[pos_] = in[i];
            pos_ = (pos_ + 1) % line_.size();  // now the oldest sample: `delay` samples ago
            float v = line_[pos_] * gain_;
            if (mode == Mode::Silent) v = 0.0f;
            else if (mode == Mode::Nan && i == n / 2) v = std::nanf("");
            out[i] = v;
        }
    }
    int latencySamples() const noexcept override { return delay_; }

private:
    int delay_;
    float gain_;
    std::vector<float> line_;
    size_t pos_ = 0;
};

std::vector<float> run(qs::VoiceEngine& e, const std::vector<float>& x, size_t from = 0, size_t to = (size_t)-1, int block = 480) {
    to = std::min(to, x.size());
    std::vector<float> y(to - from, 0.0f);
    for (size_t off = from; off < to; off += (size_t)block) {
        const int n = (int)std::min<size_t>((size_t)block, to - off);
        e.process(x.data() + off, y.data() + (off - from), n);
    }
    return y;
}

float maxAbs(const std::vector<float>& v, size_t from = 0) {
    float m = 0.0f;
    for (size_t i = from; i < v.size(); ++i) m = std::max(m, std::fabs(v[i]));
    return m;
}

size_t countNonFinite(const std::vector<float>& v) {
    size_t n = 0;
    for (float s : v) n += std::isfinite(s) ? 0 : 1;
    return n;
}

std::vector<float> slice(const std::vector<float>& v, size_t a, size_t b) { return std::vector<float>(v.begin() + (long)a, v.begin() + (long)std::min(b, v.size())); }

}  // namespace

int main() {
    using namespace qstest;
    const Signal sig = makeVoice(120.0f, 6.0, 7);
    const std::vector<float>& x = sig.x;
    qs::VoiceParams p = neutralParams();
    p.dryMix = 1.0f;  // worst case for the privacy rule

    // 1. privacy: silent external voice, blend original 100 % -> exact silence
    {
        qs::VoiceEngine ref;
        ref.prepare(480, false, false);
        ref.setParams(p);
        const std::vector<float> yRef = run(ref, x);
        QS_CHECK(maxAbs(yRef, 4800) > 0.01f, "without an external voice the blend passes the voice (peak %.4f)", maxAbs(yRef, 4800));

        qs::VoiceEngine e;
        e.prepare(480, false, false);
        e.setParams(p);
        DelayVoice ext(4800, 1.0f);
        ext.mode = DelayVoice::Mode::Silent;
        e.setExternalVoice(&ext);
        QS_CHECK(e.externalVoice(), "attached");
        const std::vector<float> y = run(e, x);
        QS_CHECK(maxAbs(y) == 0.0f, "silent external voice must give exact silence, peak %.6f", maxAbs(y));
        QS_INFO("privacy: reference peak %.3f, AI-silent peak %.6f", maxAbs(yRef, 4800), maxAbs(y));
    }

    // 2. the external voice replaces the PSOLA voice, delayed by the reported latency
    p.dryMix = 0.0f;
    {
        qs::VoiceEngine e;
        e.prepare(480, false, false);
        e.setParams(p);
        DelayVoice ext(4800, 0.5f);
        e.setExternalVoice(&ext);
        const std::vector<float> y = run(e, x);
        const int lat = e.latencySamples();
        const int lag = bestLag(x, y, 8000);
        QS_CHECK(std::abs(lag - lat) <= 1, "measured delay %d vs reported latency %d", lag, lat);
        QS_CHECK(lat >= 4800 && lat <= 4800 + 480, "latency includes the external delay: %d", lat);
        std::vector<float> xa = slice(x, 0, x.size() - (size_t)lag), ya = slice(y, (size_t)lag, y.size());
        const double gainDb = rmsDb(ya) - rmsDb(xa);
        QS_CHECK(std::fabs(gainDb + 6.02) < 0.5, "output is the external voice (x0.5): %.2f dB", gainDb);
        QS_CHECK(e.meters().outF0 == 0.0f, "outF0 is unknown with an external voice");
        QS_INFO("replace: latency %d, measured %d, gain %.2f dB", lat, lag, gainDb);

        // 3. voice off: the original voice, aligned with the external latency
        qs::VoiceParams off = p;
        off.voiceOn = false;
        e.setParams(off);
        const std::vector<float> yb = run(e, x, 0, x.size());
        const int lagB = bestLag(x, yb, 8000);
        QS_CHECK(std::abs(lagB - lat) <= 1, "bypass delay %d vs latency %d", lagB, lat);
        std::vector<float> xb = slice(x, 0, x.size() - (size_t)lagB), yb2 = slice(yb, (size_t)lagB + 4800, yb.size());
        xb = slice(xb, 4800, xb.size());
        QS_CHECK(std::fabs(rmsDb(yb2) - rmsDb(xb)) < 0.5, "bypass passes the original at unity: %.2f dB", rmsDb(yb2) - rmsDb(xb));

        // 4. NaN from the external voice: contained, then recovers
        e.setParams(p);
        ext.mode = DelayVoice::Mode::Nan;
        const unsigned before = e.meters().nonFiniteResets;
        const std::vector<float> yn = run(e, x, 0, 48000);
        QS_CHECK(countNonFinite(yn) == 0, "no NaN/Inf reaches the output (%zu)", countNonFinite(yn));
        QS_CHECK(e.meters().nonFiniteResets > before, "the chain was reset (%u -> %u)", before, e.meters().nonFiniteResets);
        ext.mode = DelayVoice::Mode::Copy;
        const std::vector<float> yr = run(e, x, 48000, 48000 * 4);
        QS_CHECK(countNonFinite(yr) == 0, "finite after recovery");
        QS_CHECK(rmsDb(slice(yr, 48000, yr.size())) > rmsDb(slice(x, 96000, 48000 * 4)) - 9.0, "voice is back after the NaN: %.1f dB",
                 rmsDb(slice(yr, 48000, yr.size())));

        // 5. detach: the PSOLA voice again
        e.setExternalVoice(nullptr);
        QS_CHECK(!e.externalVoice(), "detached");
        const int psolaLat = e.latencySamples();
        QS_CHECK(psolaLat < 4800, "latency is the PSOLA one again: %d", psolaLat);
        const std::vector<float> yp = run(e, x);
        const double dDb = rmsDb(slice(yp, 48000, yp.size())) - rmsDb(slice(x, 48000, x.size()));
        QS_CHECK(std::fabs(dDb) < 3.0, "PSOLA identity voice level %.2f dB", dDb);
        QS_INFO("detach: PSOLA latency %d, level %.2f dB", psolaLat, dDb);
    }
    return qsTestResult();
}
