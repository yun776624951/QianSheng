// Preview kernel. The three pieces own no device, UI or file state: the tap only copies, the
// render borrows a private VoiceEngine, and the mixer reads two buffers the caller keeps alive.
// That is what keeps the audio thread lock-free and the file testable off Windows.
#include "preview.h"

#include <algorithm>
#include <chrono>

namespace qs {

namespace {

// SpscRing::init() grows its capacity by shifting, which never terminates once the requested size
// wraps around; 2^26 samples (about 23 min at 48 kHz, 256 MB) is far beyond any preview tap.
constexpr std::size_t kMaxTapSamples = (std::size_t)1 << 26;

// A missing source is silence, so a preview can be armed before either buffer exists.
inline float sampleAt(int which, const float* b, const float* a, std::size_t i) {
    const float* src = which == 1 ? b : a;
    return src ? src[i] : 0.0f;
}

}  // namespace

// ------------------------------------------------------------------------------------ InputTap

void InputTap::init(double seconds, int sampleRate) {
    if (!(seconds > 0.0) || sampleRate <= 0) return;  // stays empty: write() and take() become no-ops
    double want = seconds * (double)sampleRate;
    if (want > (double)kMaxTapSamples) want = (double)kMaxTapSamples;
    std::size_t minCap = (std::size_t)want;
    if (minCap == 0) minCap = 1;
    ring_.init(minCap);  // rounds up to the next power of two
}

void InputTap::write(const float* x, std::size_t n) {
    if (!x || n == 0) return;
    const std::size_t cap = ring_.capacity();
    if (cap == 0) return;
    // The tap is a rolling window, so a full ring drops its oldest samples - SpscRing::write()
    // would drop the new ones instead and the preview would replay the start of the session.
    // take() may run at the same time; every index is masked, so a racing take can only come back
    // a little short, never out of bounds.
    if (n >= cap) {  // the block alone is longer than the tap: keep its tail
        ring_.consume(ring_.used());
        x += n - cap;
        n = cap;
    }
    const std::size_t used = ring_.used();
    if (used + n > cap) ring_.consume(used + n - cap);
    ring_.write(x, n);
}

std::vector<float> InputTap::take(std::size_t maxSamples) {
    const std::size_t avail = ring_.available();  // at most capacity(): write() drops before it overflows
    std::vector<float> all(avail);
    const std::size_t got = ring_.read(all.data(), avail);  // consumes everything, so the tap ends up empty
    all.resize(got);
    const std::size_t keep = got < maxSamples ? got : maxSamples;
    return std::vector<float>(all.end() - (std::ptrdiff_t)keep, all.end());  // oldest first
}

std::size_t InputTap::capacity() const { return ring_.capacity(); }

// ------------------------------------------------------------------------------- renderPreview

PreviewRender renderPreview(const std::vector<float>& x, const VoiceParams& p, float userF0, bool lowLatency, bool denoise, int block) {
    PreviewRender r;
    if (block <= 0) return r;  // a zero block would loop forever
    VoiceEngine eng;           // private engine: the live one keeps running untouched
    VoiceParams pp = p;
    pp.denoise = denoise;
    eng.setParams(pp);  // before prepare(): prepare() sizes the chain from the parameters
    eng.prepare(block, lowLatency, denoise);
    eng.setUserF0(userF0);
    const int latency = eng.latencySamples();
    std::vector<float> in(x);
    in.resize(x.size() + (std::size_t)latency + (std::size_t)block * 2, 0.0f);  // tail: let the chain flush
    std::vector<float> y(in.size(), 0.0f);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i + (std::size_t)block <= in.size(); i += (std::size_t)block) eng.process(&in[i], &y[i], block);
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    r.y.assign(y.begin() + (std::ptrdiff_t)latency, y.begin() + (std::ptrdiff_t)latency + (std::ptrdiff_t)x.size());
    return r;
}

// -------------------------------------------------------------------------------- PreviewMixer

void PreviewMixer::setSources(const float* a, std::size_t n, const float* b) {
    // Pointers first, length last: a reader that sees the new length has the new pointers too.
    // Call this while playback is stopped - the three values cannot be swapped atomically.
    a_.store(a, std::memory_order_release);
    b_.store(b, std::memory_order_release);
    n_.store(n, std::memory_order_release);
}

void PreviewMixer::setProcessed(const float* b) {
    // read() notices the change by comparing pointers, so a new render must not reuse the address
    // of the buffer it replaces - that would look like "no change" and play without a fade.
    b_.store(b, std::memory_order_release);
}

void PreviewMixer::start(std::size_t position) {
    // Resets what read() owns, so call it while the audio thread is not inside read().
    const int target = target_.load(std::memory_order_relaxed);
    pos_.store(position, std::memory_order_relaxed);
    activeWhich_ = prevWhich_ = target;
    // prev follows active: a stale fade source must not be touched again, the caller may free it.
    activeB_ = prevB_ = b_.load(std::memory_order_relaxed);
    fadeLeft_ = 0;
    playing_.store(true, std::memory_order_release);
}

void PreviewMixer::stop() { playing_.store(false, std::memory_order_release); }

void PreviewMixer::select(int which) { target_.store(which == 1 ? 1 : 0, std::memory_order_release); }

bool PreviewMixer::playing() const { return playing_.load(std::memory_order_acquire); }

std::size_t PreviewMixer::position() const { return pos_.load(std::memory_order_relaxed); }

bool PreviewMixer::read(float* out, int n, float gain) {
    if (!out || n <= 0) return playing_.load(std::memory_order_acquire);
    if (!playing_.load(std::memory_order_acquire)) {
        std::fill(out, out + n, 0.0f);
        return false;
    }
    const std::size_t len = n_.load(std::memory_order_acquire);
    const float* a = a_.load(std::memory_order_acquire);
    const float* b = b_.load(std::memory_order_acquire);
    const int target = target_.load(std::memory_order_acquire);
    if (target != activeWhich_ || (target == 1 && b != activeB_)) {
        prevWhich_ = activeWhich_;
        prevB_ = activeB_;
        activeWhich_ = target;
        activeB_ = b;
        fadeLeft_ = kFadeSamples;
    }
    std::size_t pos = pos_.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i) {
        if (pos >= len) {  // end of the recording: stop and hand out silence from here on
            pos_.store(pos, std::memory_order_relaxed);
            std::fill(out + i, out + n, 0.0f);
            playing_.store(false, std::memory_order_release);
            return false;
        }
        float s = sampleAt(activeWhich_, activeB_, a, pos);
        if (fadeLeft_ > 0) {
            const float w = 1.0f - (float)fadeLeft_ / (float)kFadeSamples;  // 0 at the first faded sample
            const float prev = sampleAt(prevWhich_, prevB_, a, pos);
            s = prev * (1.0f - w) + s * w;
            --fadeLeft_;
        }
        out[i] = s * gain;
        ++pos;
    }
    pos_.store(pos, std::memory_order_relaxed);
    return true;
}

}  // namespace qs
