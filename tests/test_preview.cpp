// v1.5.0 A/B preview kernel: the rolling input tap, the offline render and the cross-fading mixer.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <vector>

#include "app/preview.h"
#include "support/check.h"
#include "support/signals.h"

using namespace qstest;

namespace {

const double kTwoPi = 6.283185307179586;  // M_PI needs _USE_MATH_DEFINES on MSVC
const int kBlock = 480;                   // 10 ms
const std::size_t kRate = 48000;

// Feeds `count` samples (a multiple of kBlock) of base + i * 1e-4 into the tap, block by block.
void writeRamp(qs::InputTap& tap, std::size_t count, float base) {
    std::vector<float> blk((std::size_t)kBlock);
    for (std::size_t i = 0; i < count; ++i) {
        blk[i % (std::size_t)kBlock] = base + (float)i * 1e-4f;
        if (i % (std::size_t)kBlock == (std::size_t)kBlock - 1) tap.write(blk.data(), blk.size());
    }
}

bool equalsRamp(const std::vector<float>& got, std::size_t firstIndex, float base) {
    for (std::size_t i = 0; i < got.size(); ++i)
        if (got[i] != base + (float)(firstIndex + i) * 1e-4f) return false;
    return true;
}

// Largest step between two neighbouring samples. `gain` scales the signal first, so a reference
// measured on a source can be compared with the mixer output, which already carries the gain.
float maxJump(const std::vector<float>& v, std::size_t from, std::size_t to, float gain = 1.0f) {
    float m = 0.0f;
    for (std::size_t i = from + 1; i < to; ++i) m = std::max(m, std::fabs(v[i] * gain - v[i - 1] * gain));
    return m;
}

// out[i] (source index pos + i) must stay between the two sources: a cross-fade is a convex mix.
// Float rounding can push a sample a couple of ULPs outside, hence the epsilon.
bool between(const std::vector<float>& out, const std::vector<float>& a, const std::vector<float>& b, std::size_t pos, std::size_t from,
             std::size_t to, float gain) {
    const float eps = 1e-6f;
    for (std::size_t i = from; i < to; ++i) {
        const float lo = std::min(a[pos + i], b[pos + i]) * gain, hi = std::max(a[pos + i], b[pos + i]) * gain;
        if (out[i] < lo - eps || out[i] > hi + eps) return false;
    }
    return true;
}

bool allZero(const std::vector<float>& v) {
    for (float s : v)
        if (s != 0.0f) return false;
    return true;
}

void testTap() {
    qs::InputTap tap;
    tap.init(5.0);
    QS_CHECK(tap.capacity() == 262144, "capacity %zu, expected 262144 (5 s at 48 kHz rounded up)", tap.capacity());

    writeRamp(tap, 3 * kRate, 0.0f);
    std::vector<float> got = tap.take(5 * kRate);
    QS_CHECK(got.size() == 3 * kRate, "3 s in: took %zu samples, expected %zu", got.size(), 3 * kRate);
    QS_CHECK(equalsRamp(got, 0, 0.0f), "3 s in: the tap content is not the ramp");

    writeRamp(tap, 6 * kRate, 1000.0f);  // more than the tap holds: only the last 5 s survive
    got = tap.take(5 * kRate);
    QS_CHECK(got.size() == 5 * kRate, "6 s in: took %zu samples, expected %zu", got.size(), 5 * kRate);
    if (!got.empty())
        QS_CHECK(got[0] == 1000.0f + 48000.0f * 1e-4f, "6 s in: first sample %.6f, expected %.6f", (double)got[0],
                 (double)(1000.0f + 48000.0f * 1e-4f));
    QS_CHECK(equalsRamp(got, kRate, 1000.0f), "6 s in: the kept 5 s are not the tail of the ramp");

    writeRamp(tap, kRate, 2000.0f);  // 1 s more, then ask for less than the tap holds
    got = tap.take(1000);
    QS_CHECK(got.size() == 1000, "take(1000): took %zu samples, expected 1000", got.size());
    QS_CHECK(equalsRamp(got, kRate - 1000, 2000.0f), "take(1000): not the last 1000 samples");

    got = tap.take(1000);
    QS_CHECK(got.empty(), "take() did not empty the tap: %zu samples left", got.size());
}

void testRender() {
    const Signal voice = makeVoice(120.0f, 5.0, 11);
    qs::VoiceParams p = neutralParams();
    p.pitch = 7.0f;
    p.formant = 1.17f;
    p.expressiveness = 1.25f;
    p.breath = 0.1f;
    for (int k = 0; k < 2; ++k) {
        const bool lowLat = (k == 1), denoise = (k == 0);
        const RenderResult ref = render(voice.x, p, 120.0f, 480, lowLat, denoise);
        const qs::PreviewRender r = qs::renderPreview(voice.x, p, 120.0f, lowLat, denoise);
        QS_CHECK(r.y.size() == ref.y.size(), "lowLatency=%d denoise=%d: %zu samples, reference has %zu", (int)lowLat, (int)denoise,
                 r.y.size(), ref.y.size());
        double maxDiff = 0.0;
        std::size_t nonFinite = 0;
        for (std::size_t i = 0; i < r.y.size(); ++i) {
            if (!std::isfinite(r.y[i])) ++nonFinite;
            else if (i < ref.y.size()) maxDiff = std::max(maxDiff, (double)std::fabs(r.y[i] - ref.y[i]));
        }
        QS_CHECK(maxDiff == 0.0, "lowLatency=%d denoise=%d: max |diff| %.9g, expected bit-identical", (int)lowLat, (int)denoise, maxDiff);
        QS_CHECK(nonFinite == 0, "lowLatency=%d denoise=%d: %zu non-finite samples", (int)lowLat, (int)denoise, nonFinite);
        // No assertion on the time: CI runs under ASan, where the DSP is several times slower.
        QS_INFO("renderPreview lowLatency=%d denoise=%d: %zu samples, latency %d, %.3f s wall time", (int)lowLat, (int)denoise,
                r.y.size(), ref.latency, r.seconds);
    }
}

void testMixer() {
    const std::size_t n = kRate, blk = 4800, fade = (std::size_t)qs::PreviewMixer::kFadeSamples;
    const float gain = 0.5f;
    std::vector<float> A(n), B(n), B2(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = (double)i / (double)kRate;
        A[i] = (float)std::sin(kTwoPi * 440.0 * t);
        B[i] = (float)std::sin(kTwoPi * 880.0 * t);
        B2[i] = (float)std::sin(kTwoPi * 220.0 * t);
    }
    const float jumpA = maxJump(A, 0, n, gain), jumpB = maxJump(B, 0, n, gain), jumpB2 = maxJump(B2, 0, n, gain);
    QS_INFO("max sample jump at gain %.2f: A %.5f, B %.5f, B2 %.5f", (double)gain, (double)jumpA, (double)jumpB, (double)jumpB2);

    qs::PreviewMixer mx;
    std::vector<float> out(blk);
    mx.setSources(A.data(), n, B.data());
    mx.start(0);
    QS_CHECK(mx.playing(), "not playing after start()");
    QS_CHECK(mx.position() == 0, "position %zu after start(0)", mx.position());

    // A only: no fade has been armed, so the output is the source times the gain, bit for bit.
    QS_CHECK(mx.read(out.data(), (int)blk, gain), "A: read() returned false");
    bool same = true;
    for (std::size_t i = 0; i < blk; ++i) same = same && out[i] == A[i] * gain;
    QS_CHECK(same, "A: output is not bit-identical to A * gain");
    QS_CHECK(mx.position() == blk, "A: position %zu, expected %zu", mx.position(), blk);

    // A -> B: the first kFadeSamples samples are a mix, everything after is B.
    mx.select(1);
    QS_CHECK(mx.position() == blk, "select() moved the position to %zu", mx.position());
    QS_CHECK(mx.read(out.data(), (int)blk, gain), "A->B: read() returned false");
    QS_CHECK(between(out, A, B, blk, 0, fade, gain), "A->B: a faded sample left the [A, B] range");
    same = true;
    for (std::size_t i = fade; i < blk; ++i) same = same && out[i] == B[blk + i] * gain;
    QS_CHECK(same, "A->B: output is not bit-identical to B * gain after the fade");
    const float jumpAB = maxJump(out, 0, blk);
    QS_INFO("A->B block: max jump %.5f (fade region %.5f), sources max %.5f", (double)jumpAB, (double)maxJump(out, 0, fade),
            (double)std::max(jumpA, jumpB));
    QS_CHECK(jumpAB <= std::max(jumpA, jumpB) + 1e-6f, "A->B: max jump %.5f > %.5f (click)", (double)jumpAB, (double)std::max(jumpA, jumpB));

    // B -> B2: the target did not change, only the buffer behind it.
    mx.setProcessed(B2.data());
    QS_CHECK(mx.read(out.data(), (int)blk, gain), "B->B2: read() returned false");
    QS_CHECK(between(out, B, B2, 2 * blk, 0, fade, gain), "B->B2: a faded sample left the [B, B2] range");
    same = true;
    for (std::size_t i = fade; i < blk; ++i) same = same && out[i] == B2[2 * blk + i] * gain;
    QS_CHECK(same, "B->B2: output is not bit-identical to B2 * gain after the fade");
    const float jumpBB2 = maxJump(out, 0, blk);
    QS_INFO("B->B2 block: max jump %.5f (fade region %.5f), sources max %.5f", (double)jumpBB2, (double)maxJump(out, 0, fade),
            (double)std::max(jumpB, jumpB2));
    QS_CHECK(jumpBB2 <= std::max(jumpB, jumpB2) + 1e-6f, "B->B2: max jump %.5f > %.5f (click)", (double)jumpBB2,
             (double)std::max(jumpB, jumpB2));
    QS_CHECK(mx.position() == 3 * blk, "position %zu after three blocks, expected %zu", mx.position(), 3 * blk);

    // Play to the end: the read that hits the end is silent and stops playback.
    std::size_t total = 3 * blk;
    bool ended = false;
    while (!ended) {
        ended = !mx.read(out.data(), (int)blk, gain);
        if (!ended) total += blk;
    }
    QS_CHECK(total == n, "read %zu samples in total, expected %zu", total, n);
    QS_CHECK(!mx.playing(), "still playing after the end of the recording");
    QS_CHECK(allZero(out), "the read that reached the end was not silent");

    // stop() while playing silences the mixer without touching the position.
    mx.start(0);
    QS_CHECK(mx.read(out.data(), (int)blk, gain), "restart: read() returned false");
    mx.stop();
    QS_CHECK(!mx.playing(), "playing after stop()");
    QS_CHECK(!mx.read(out.data(), (int)blk, gain), "read() after stop() returned true");
    QS_CHECK(allZero(out), "read() after stop() was not silent");

    // select() only arms a source, it never starts playback.
    mx.select(1);
    QS_CHECK(!mx.playing(), "select() started playback");
    QS_CHECK(!mx.read(out.data(), (int)blk, gain), "read() after select() while stopped returned true");
    QS_CHECK(allZero(out), "read() after select() while stopped was not silent");

    // start(position) rewinds to an arbitrary sample and clears any pending fade.
    mx.select(0);
    mx.start(1000);
    QS_CHECK(mx.position() == 1000, "position %zu after start(1000)", mx.position());
    QS_CHECK(mx.read(out.data(), (int)blk, gain), "start(1000): read() returned false");
    same = true;
    for (std::size_t i = 0; i < blk; ++i) same = same && out[i] == A[1000 + i] * gain;
    QS_CHECK(same, "start(1000): output is not bit-identical to A * gain");
    mx.stop();

    // Empty and missing sources are silence, not a crash.
    qs::PreviewMixer empty;
    empty.setSources(nullptr, 0, nullptr);
    empty.start(0);
    QS_CHECK(!empty.read(out.data(), (int)blk, gain), "an empty recording should end immediately");
    QS_CHECK(allZero(out), "an empty recording was not silent");

    qs::PreviewMixer noB;
    noB.setSources(A.data(), n, nullptr);
    noB.select(1);  // before start(): no fade, straight into the missing buffer
    noB.start(0);
    QS_CHECK(noB.read(out.data(), (int)blk, gain), "missing B: read() returned false");
    QS_CHECK(allZero(out), "missing B was not silent");

    qs::PreviewMixer noA;
    noA.setSources(nullptr, n, B.data());
    noA.start(0);
    QS_CHECK(noA.read(out.data(), (int)blk, gain), "missing A: read() returned false");
    QS_CHECK(allZero(out), "missing A was not silent");
}

}  // namespace

int main() {
    testTap();
    testRender();
    testMixer();
    return qsTestResult();
}
