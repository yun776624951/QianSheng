// Lock-free single-producer/single-consumer ring plus a drift-compensating reader.
// The capture device and each playback device run on their own clocks; the reader
// resamples by a tiny ratio (<= 0.3 %) to keep the buffer fill near its target, so
// the stream never slowly fills up (latency creep) or runs dry (clicks).
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>
#include "../dsp/common.h"

namespace qs {

class SpscRing {
public:
    void init(size_t minCap) {
        size_t c = 1;
        while (c < minCap) c <<= 1;
        buf_.assign(c, 0.0f);
        mask_ = c - 1;
        w_.store(0);
        r_.store(0);
    }
    size_t capacity() const { return buf_.size(); }
    // consumer side
    size_t available() const { return (size_t)(w_.load(std::memory_order_acquire) - r_.load(std::memory_order_relaxed)); }
    float peek(size_t i) const { return buf_[(size_t)((r_.load(std::memory_order_relaxed) + i) & mask_)]; }
    void consume(size_t n) { r_.store(r_.load(std::memory_order_relaxed) + n, std::memory_order_release); }
    // producer side; returns the number of samples dropped because the ring was full
    size_t write(const float* x, size_t n) {
        const uint64_t w = w_.load(std::memory_order_relaxed);
        const size_t used = (size_t)(w - r_.load(std::memory_order_acquire));
        const size_t space = buf_.size() - used;
        const size_t m = n < space ? n : space;
        for (size_t i = 0; i < m; ++i) buf_[(size_t)((w + i) & mask_)] = x[i];
        w_.store(w + m, std::memory_order_release);
        return n - m;
    }
    // Only call while neither side is running.
    void clear() { w_.store(0); r_.store(0); }

private:
    std::vector<float> buf_;
    uint64_t mask_ = 0;
    std::atomic<uint64_t> w_{0}, r_{0};
};

class DriftReader {
public:
    void init(SpscRing* ring, int targetFill, int maxTarget) {
        ring_ = ring;
        baseTarget_ = target_ = targetFill;
        maxTarget_ = maxTarget;
        reset();
    }
    void reset() {
        primed_ = false;
        frac_ = 1.0;
        ratio_ = 1.0;
        fillAvg_ = -1.0;
        target_ = baseTarget_;
        targetPub_.store(target_);
    }
    // Reads n frames, writing `channels` copies of each sample (interleaved) scaled by gain.
    void read(float* out, int n, int channels, float gain) {
        size_t avail = ring_->available();
        if (!primed_) {
            if (avail < (size_t)(target_ + n)) { std::memset(out, 0, sizeof(float) * (size_t)n * (size_t)channels); return; }
            primed_ = true;
            frac_ = 1.0;
            fillAvg_ = (double)avail;
        }
        if (avail > (size_t)(target_ * 3 + n * 2 + 960)) {
            // Far too much buffered (e.g. after a hiccup): jump back to the target.
            ring_->consume(avail - (size_t)target_);
            avail = (size_t)target_;
            fillAvg_ = (double)avail;
            skips_.fetch_add(1, std::memory_order_relaxed);
        }
        fillAvg_ += 0.02 * ((double)avail - fillAvg_);
        const double err = (fillAvg_ - (double)(target_ + n / 2)) / (double)(target_ + 1);
        ratio_ = 1.0 + clampv(err * 0.003, -0.003, 0.003);
        const double end = frac_ + (double)n * ratio_;
        if (avail < (size_t)end + 3) {
            std::memset(out, 0, sizeof(float) * (size_t)n * (size_t)channels);
            primed_ = false;
            underruns_.fetch_add(1, std::memory_order_relaxed);
            target_ = std::min(maxTarget_, target_ + 48);  // adaptive jitter buffer
            targetPub_.store(target_, std::memory_order_relaxed);
            return;
        }
        double p = frac_;
        for (int k = 0; k < n; ++k) {
            const size_t i = (size_t)p;
            const float t = (float)(p - (double)i);
            const float v = hermite4(ring_->peek(i - 1), ring_->peek(i), ring_->peek(i + 1), ring_->peek(i + 2), t) * gain;
            for (int c = 0; c < channels; ++c) out[(size_t)k * (size_t)channels + (size_t)c] = v;
            p += ratio_;
        }
        const size_t consumeN = (size_t)p - 1;
        ring_->consume(consumeN);
        frac_ = p - (double)consumeN;
    }
    // Safe to call from other threads.
    int target() const { return targetPub_.load(std::memory_order_relaxed); }
    uint32_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
    uint32_t skips() const { return skips_.load(std::memory_order_relaxed); }
    double ratio() const { return ratio_; }  // audio thread only

private:
    SpscRing* ring_ = nullptr;
    int baseTarget_ = 960, target_ = 960, maxTarget_ = 4800;
    bool primed_ = false;
    double frac_ = 1.0, ratio_ = 1.0, fillAvg_ = -1.0;
    std::atomic<uint32_t> underruns_{0}, skips_{0};
    std::atomic<int> targetPub_{960};
};

}  // namespace qs
