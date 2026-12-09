// One-click A/B preview: a rolling copy of the microphone input, an offline render of that
// recording through the built-in DSP voice, and a mixer that plays the original (A) and the
// processed (B) buffer from the same position. No device, UI or file access in here, so the
// audio thread stays lock-free and the whole file can be unit-tested off Windows.
#pragma once
#include <atomic>
#include <cstddef>
#include <vector>
#include "../dsp/voice_engine.h"   // VoiceParams, VoiceEngine
#include "ring_buffer.h"           // SpscRing

namespace qs {

// Rolling copy of the last `seconds` of microphone input. The audio thread only calls write();
// the UI thread takes the content when a preview starts. Memory only: nothing is written to disk.
class InputTap {
public:
    void init(double seconds, int sampleRate = 48000);
    void write(const float* x, std::size_t n);                // audio thread, lock-free
    std::vector<float> take(std::size_t maxSamples);          // UI thread: the most recent samples, oldest first; empties the tap
    std::size_t capacity() const;
private:
    SpscRing ring_;
};

struct PreviewRender {
    std::vector<float> y;      // same length as the input, latency-compensated
    double seconds = 0.0;      // wall time spent rendering
};

// Renders a recording with the built-in DSP voice on a private VoiceEngine (never the live one).
PreviewRender renderPreview(const std::vector<float>& x, const VoiceParams& p, float userF0, bool lowLatency, bool denoise,
                            int block = 480);

// Plays one of two aligned sources (A = original, B = processed) from the same position, with a
// 10 ms cross-fade whenever the source or the B buffer changes.
class PreviewMixer {
public:
    static constexpr int kFadeSamples = 480;  // 10 ms at 48 kHz

    // UI thread. The buffers must outlive playback: the mixer keeps raw pointers.
    void setSources(const float* a, std::size_t n, const float* b);  // both of length n
    // UI thread: hands over a new B buffer (length n). The previous one is still faded out by the
    // audio thread for up to kFadeSamples, so the caller must keep it alive at least that long.
    void setProcessed(const float* b);
    void start(std::size_t position = 0);  // UI thread
    void stop();                           // UI thread
    void select(int which);                // 0 = A, 1 = B; UI thread
    bool playing() const;                  // any thread
    std::size_t position() const;          // any thread
    // Audio thread: n mono samples into out, scaled by gain. Returns false once the end was reached
    // (out is filled with silence) and playback has stopped.
    bool read(float* out, int n, float gain);
private:
    // Written by the UI thread, read by the audio thread.
    std::atomic<const float*> a_{nullptr}, b_{nullptr};
    std::atomic<std::size_t> n_{0};
    std::atomic<int> target_{0};
    std::atomic<bool> playing_{false};
    // Owned by the audio thread; start() resets them while read() is not running.
    std::atomic<std::size_t> pos_{0};  // written by read(), read by position()
    int activeWhich_ = 0, prevWhich_ = 0;
    const float* activeB_ = nullptr;
    const float* prevB_ = nullptr;
    int fadeLeft_ = 0;
};

}  // namespace qs
