#include "denoise.h"
#include <algorithm>
#include <cmath>
#include <cstring>
extern "C" {
#include "rnnoise.h"
}

namespace qs {

Denoiser::~Denoiser() {
    if (st_) rnnoise_destroy(st_);
}

void Denoiser::prepare(int blockSize) {
    if (!st_) {
        st_ = rnnoise_create(nullptr);
        // Run one frame so RNNoise's lazily-initialised global tables are built here,
        // not on the audio thread.
        float a[kFrame] = {0}, b[kFrame];
        rnnoise_process_frame(st_, b, a);
    }
    prefill_ = (blockSize > 0 && blockSize % kFrame == 0) ? 0 : kFrame;
    latency_ = kFrame + prefill_;  // RNNoise itself delays by one frame
    inFifo_.assign(kFrame, 0.0f);
    size_t cap = 1;
    const size_t need = (size_t)(prefill_ + kFrame * 4 + std::max(blockSize, kFrame));
    while (cap < need) cap <<= 1;
    outFifo_.assign(cap, 0.0f);
    outMask_ = cap - 1;
    dry_.init(latency_ + 8);
    reset();
}

void Denoiser::reset() {
    if (st_) {
        rnnoise_destroy(st_);
        st_ = rnnoise_create(nullptr);
    }
    inCount_ = 0;
    outHead_ = 0;
    std::fill(outFifo_.begin(), outFifo_.end(), 0.0f);
    outCount_ = prefill_;
    dry_.clear();
    vad_ = 0.0f;
}

void Denoiser::process(float* x, int n) {
    int done = 0;
    while (done < n) {
        const int take = std::min(n - done, kFrame - inCount_);
        for (int i = 0; i < take; ++i) {
            const float s = std::isfinite(x[done + i]) ? clampv(x[done + i], -8.0f, 8.0f) : 0.0f;
            inFifo_[(size_t)(inCount_ + i)] = s * 32768.0f;
        }
        inCount_ += take;
        if (inCount_ == kFrame) {
            float frame[kFrame];
            const float v = rnnoise_process_frame(st_, frame, inFifo_.data());
            vad_ = std::isfinite(v) ? clampv(v, 0.0f, 1.0f) : 0.0f;
            const size_t cap = outFifo_.size();
            const size_t w0 = (outHead_ + (size_t)outCount_) & outMask_;
            for (int i = 0; i < kFrame; ++i) {
                const float y = frame[i] * (1.0f / 32768.0f);
                outFifo_[(w0 + (size_t)i) & outMask_] = std::isfinite(y) ? y : 0.0f;
            }
            outCount_ = std::min(outCount_ + kFrame, (int)cap);
            inCount_ = 0;
        }
        const int avail = std::min(take, outCount_);
        for (int i = 0; i < take; ++i) {
            const float in = std::isfinite(x[done + i]) ? x[done + i] : 0.0f;
            const float dry = dry_.process(in, latency_);  // time-aligned with the RNNoise output
            const float wet = i < avail ? outFifo_[(outHead_ + (size_t)i) & outMask_] : 0.0f;
            x[done + i] = mix_ >= 0.999f ? wet : dry + mix_ * (wet - dry);
        }
        outHead_ = (outHead_ + (size_t)avail) & outMask_;
        outCount_ -= avail;
        done += take;
    }
}

}  // namespace qs
