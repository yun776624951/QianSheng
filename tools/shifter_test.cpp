// Offline test driver for the PSOLA shifter alone.
// usage: shifter_test in.wav out.wav semitones formant [block] [expr] [lowlat]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "../src/dsp/voice_shifter.h"
#include "../src/dsp/biquad.h"
#include "wav_io.h"

int main(int argc, char** argv) {
    if (argc < 5) { std::fprintf(stderr, "usage: %s in.wav out.wav semitones formant [block] [expr] [lowlat]\n", argv[0]); return 1; }
    wav::Audio a;
    if (!wav::read(argv[1], a)) { std::fprintf(stderr, "read fail\n"); return 1; }
    if (a.sampleRate != 48000) { std::fprintf(stderr, "need 48k input\n"); return 1; }
    std::vector<float> x(a.frames());
    for (size_t i = 0; i < x.size(); ++i) x[i] = a.data[i * a.channels];
    const int block = argc > 5 ? std::atoi(argv[5]) : 480;
    qs::VoiceShifter vs;
    const bool lowlat = argc > 7 && std::atoi(argv[7]);
    vs.prepare(48000.0f, lowlat, lowlat ? 70.0f : 55.0f, 900.0f);
    qs::ShifterParams p;
    p.semitones = (float)std::atof(argv[3]);
    p.formant = (float)std::atof(argv[4]);
    p.expressiveness = argc > 6 ? (float)std::atof(argv[6]) : 1.0f;
    vs.setParams(p);
    vs.reset();
    const int L = vs.latency();
    std::vector<float> y(x.size() + (size_t)L + (size_t)block, 0.0f);
    if (std::getenv("QS_HPF")) { qs::Biquad h1, h2; h1.highpass(48000, 80, 0.5412); h2.highpass(48000, 80, 1.3066); for (auto& v : x) v = h2.process(h1.process(v)); }
    std::vector<float> xin(x);
    xin.resize(y.size(), 0.0f);
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i + (size_t)block <= xin.size(); i += (size_t)block) vs.process(&xin[i], &y[i], block);
    auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    wav::Audio o;
    o.sampleRate = 48000;
    o.channels = 1;
    o.data.assign(y.begin() + L, y.begin() + L + (long)x.size());
    wav::write(argv[2], o);
    std::printf("latency=%d samples (%.1f ms) stalls=%lld voicedGrains=%lld unvoicedGrains=%lld rtf=%.4f median=%.1f\n", L,
                L / 48.0, (long long)vs.stalls(), (long long)vs.voicedGrains(), (long long)vs.unvoicedGrains(),
                secs / (x.size() / 48000.0), vs.medianF0());
    return 0;
}
