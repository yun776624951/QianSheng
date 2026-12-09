// A voice source outside the DSP core - the AI voice worker. When one is attached, VoiceEngine
// sends it the cleaned input (after gain, low cut, RNNoise and the gate) and uses its output
// instead of the PSOLA voice; level control and the limiter still apply.
#pragma once

namespace qs {

class ExternalVoice {
public:
    virtual ~ExternalVoice() = default;
    // Audio thread. Must not block, allocate or throw. Writes exactly n samples; when the source
    // has nothing to give (still loading, failed, late) it writes zeros - never the input, so the
    // user's own voice can not leak to the other side.
    virtual void process(const float* in, float* out, int n) noexcept = 0;
    // Delay of `out` relative to `in`, in samples (aligns the dry/bypass path). Any thread.
    virtual int latencySamples() const noexcept = 0;
};

}  // namespace qs
