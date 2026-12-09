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
    // Copies and consumes up to n samples; returns how many were read.
    size_t read(float* dst, size_t n) {
        const uint64_t r = r_.load(std::memory_order_relaxed);
        const size_t avail = (size_t)(w_.load(std::memory_order_acquire) - r);
        const size_t m = n < avail ? n : avail;
        for (size_t i = 0; i < m; ++i) dst[i] = buf_[(size_t)((r + i) & mask_)];
        r_.store(r + m, std::memory_order_release);
        return m;
    }
    // producer side: samples currently stored (the consumer may be removing some meanwhile)
    size_t used() const { return (size_t)(w_.load(std::memory_order_relaxed) - r_.load(std::memory_order_acquire)); }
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

// The target fill grows by 1 ms on every underrun (adaptive jitter buffer) and - since 1.1.0 -
// shrinks back by 1 ms at most every 10 s once the system has been calm: no underrun for 5
// minutes and, over the last 5-10 minutes, the tightest moment still had more headroom than one
// step plus 2 ms. Periodic stalls therefore keep the buffer as large as they need; when they
// stop, the latency returns to the minimum instead of staying high for the whole session.
class DriftReader {
public:
    void init(SpscRing* ring, int targetFill, int maxTarget, int sampleRate = 48000) {
        ring_ = ring;
        baseTarget_ = target_ = targetFill;
        maxTarget_ = maxTarget;
        sr_ = sampleRate > 0 ? sampleRate : 48000;
        reset();
    }
    void reset() {
        primed_ = false;
        frac_ = 1.0;
        ratio_ = 1.0;
        fillAvg_ = -1.0;
        target_ = baseTarget_;
        targetPub_.store(target_);
        sinceUnderrun_ = sinceShrink_ = bucketAge_ = 0;
        marginCur_ = marginPrev_ = kNoMargin;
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
            target_ = std::min(maxTarget_, target_ + kStep);  // adaptive jitter buffer
            targetPub_.store(target_, std::memory_order_relaxed);
            sinceUnderrun_ = sinceShrink_ = 0;
            marginCur_ = marginPrev_ = 0.0;  // no shrinking until calm periods are measured again
            return;
        }
        // headroom at this read: how much more the ring could have been short without an underrun
        marginCur_ = std::min(marginCur_, (double)avail - (end + 3.0));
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
        maybeShrink(n);
    }
    // Safe to call from other threads.
    int target() const { return targetPub_.load(std::memory_order_relaxed); }
    uint32_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
    uint32_t skips() const { return skips_.load(std::memory_order_relaxed); }
    double ratio() const { return ratio_; }  // audio thread only
    int baseTarget() const { return baseTarget_; }

private:
    static constexpr int kStep = 48;                 // 1 ms at 48 kHz
    static constexpr double kSafety = 96.0;          // headroom that must remain after a step (2 ms)
    static constexpr int kQuietSeconds = 300;        // no underrun for this long before shrinking
    static constexpr int kStepSeconds = 10;          // at most one step per this many seconds
    static constexpr int kBucketSeconds = 300;       // headroom is remembered over 1-2 buckets
    static constexpr double kNoMargin = 1e18;

    void maybeShrink(int n) {
        sinceUnderrun_ += (uint64_t)n;
        sinceShrink_ += (uint64_t)n;
        bucketAge_ += (uint64_t)n;
        if (bucketAge_ >= (uint64_t)kBucketSeconds * (uint64_t)sr_) {
            marginPrev_ = marginCur_;
            marginCur_ = kNoMargin;
            bucketAge_ = 0;
        }
        if (target_ <= baseTarget_) return;
        if (sinceUnderrun_ < (uint64_t)kQuietSeconds * (uint64_t)sr_ || sinceShrink_ < (uint64_t)kStepSeconds * (uint64_t)sr_) return;
        if (std::min(marginCur_, marginPrev_) < kStep + kSafety) return;
        target_ = std::max(baseTarget_, target_ - kStep);
        targetPub_.store(target_, std::memory_order_relaxed);
        sinceShrink_ = 0;
        // the fill settles one step lower, and so does the worst-case headroom seen so far
        marginCur_ -= kStep;
        marginPrev_ -= kStep;
    }

    SpscRing* ring_ = nullptr;
    int baseTarget_ = 960, target_ = 960, maxTarget_ = 4800, sr_ = 48000;
    bool primed_ = false;
    double frac_ = 1.0, ratio_ = 1.0, fillAvg_ = -1.0;
    uint64_t sinceUnderrun_ = 0, sinceShrink_ = 0, bucketAge_ = 0;
    double marginCur_ = kNoMargin, marginPrev_ = kNoMargin;
    std::atomic<uint32_t> underruns_{0}, skips_{0};
    std::atomic<int> targetPub_{960};
};

}  // namespace qs
