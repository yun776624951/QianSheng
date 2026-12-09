// RNNoise (Xiph, BSD-3) wrapper: 48 kHz, 480-sample frames, any host block size.
#pragma once
#include <vector>
#include "common.h"

struct DenoiseState;

namespace qs {

class Denoiser {
public:
    Denoiser() = default;
    ~Denoiser();
    Denoiser(const Denoiser&) = delete;
    Denoiser& operator=(const Denoiser&) = delete;

    // blockSize: the host block size; when it is a multiple of 480 no extra buffering is needed.
    void prepare(int blockSize);
    void reset();
    void setMix(float m) { mix_ = m; }
    // in-place
    void process(float* x, int n);
    // RNNoise voice-activity probability of the last frame (0..1)
    float vad() const { return vad_; }
    int latency() const { return latency_; }
    static constexpr int kFrame = 480;

private:
    DenoiseState* st_ = nullptr;
    std::vector<float> inFifo_, outFifo_;
    size_t outHead_ = 0, outMask_ = 0;
    int inCount_ = 0, outCount_ = 0;
    int prefill_ = 0, latency_ = 0;
    float mix_ = 1.0f, vad_ = 0.0f;
    DelayLine dry_;
};

}  // namespace qs
