#include "denoise.h"
#include <algorithm>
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
    outFifo_.assign((size_t)(prefill_ + kFrame * 4 + std::max(blockSize, kFrame)), 0.0f);
    dry_.init(latency_ + 8);
    reset();
}

void Denoiser::reset() {
    if (st_) {
        rnnoise_destroy(st_);
        st_ = rnnoise_create(nullptr);
    }
    inCount_ = 0;
    std::fill(outFifo_.begin(), outFifo_.end(), 0.0f);
    outCount_ = prefill_;
    dry_.clear();
    vad_ = 0.0f;
}

void Denoiser::process(float* x, int n) {
    int done = 0;
    while (done < n) {
        const int take = std::min(n - done, kFrame - inCount_);
        for (int i = 0; i < take; ++i) inFifo_[(size_t)(inCount_ + i)] = x[done + i] * 32768.0f;
        inCount_ += take;
        if (inCount_ == kFrame) {
            float frame[kFrame];
            vad_ = rnnoise_process_frame(st_, frame, inFifo_.data());
            for (int i = 0; i < kFrame; ++i) outFifo_[(size_t)(outCount_ + i)] = frame[i] * (1.0f / 32768.0f);
            outCount_ += kFrame;
            inCount_ = 0;
        }
        const int avail = std::min(take, outCount_);
        for (int i = 0; i < take; ++i) {
            const float in = x[done + i];
            const float dry = dry_.process(in, latency_);  // time-aligned with the RNNoise output
            const float wet = i < avail ? outFifo_[(size_t)i] : 0.0f;
            x[done + i] = mix_ >= 0.999f ? wet : dry + mix_ * (wet - dry);
        }
        std::memmove(outFifo_.data(), outFifo_.data() + avail, sizeof(float) * (size_t)(outCount_ - avail));
        outCount_ -= avail;
        done += take;
    }
}

}  // namespace qs
