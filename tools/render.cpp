// Offline renderer: run the full voice engine on a WAV file with a preset.
// usage: render in.wav out.wav <preset-id> [--userf0 HZ] [--calibrate] [--block N]
//                                          [--lowlat] [--nodenoise] [--raw]
//   --calibrate  measure the speaker's pitch on the first pass (like the app's 5 s calibration)
//   --raw        keep the engine latency in the output (default: compensated)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "../src/dsp/presets.h"
#include "../src/dsp/voice_engine.h"
#include "wav_io.h"

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s in.wav out.wav preset [--userf0 HZ] [--calibrate] [--block N] [--lowlat] [--nodenoise] [--raw]\n", argv[0]);
        std::fprintf(stderr, "presets:");
        for (const auto& p : qs::builtinPresets()) std::fprintf(stderr, " %s", p.id.c_str());
        std::fprintf(stderr, "\n");
        return 1;
    }
    float userF0 = 0.0f;
    int block = 480;
    bool lowlat = false, denoise = true, raw = false, calibrate = false;
    for (int i = 4; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--userf0") && i + 1 < argc) userF0 = (float)std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--block") && i + 1 < argc) block = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--lowlat")) lowlat = true;
        else if (!std::strcmp(argv[i], "--nodenoise")) denoise = false;
        else if (!std::strcmp(argv[i], "--raw")) raw = true;
        else if (!std::strcmp(argv[i], "--calibrate")) calibrate = true;
    }
    const qs::Preset* pr = qs::findBuiltinPreset(argv[3]);
    if (!pr) { std::fprintf(stderr, "unknown preset %s\n", argv[3]); return 1; }
    wav::Audio a;
    if (!wav::read(argv[1], a) || a.sampleRate != 48000) { std::fprintf(stderr, "need a 48 kHz wav\n"); return 1; }
    std::vector<float> x(a.frames());
    for (size_t i = 0; i < x.size(); ++i) x[i] = a.data[i * (size_t)a.channels];

    qs::VoiceEngine eng;
    qs::VoiceParams p = pr->params;
    p.denoise = denoise;
    eng.setParams(p);
    eng.prepare(block, lowlat, denoise);

    if (calibrate) {
        qs::VoiceEngine cal;
        qs::VoiceParams cp;
        cal.setParams(cp);
        cal.prepare(block, false, denoise);
        cal.startCalibration(5.0f);
        std::vector<float> tmp((size_t)block);
        for (size_t i = 0; i + (size_t)block <= x.size() && cal.calibrating(); i += (size_t)block) cal.process(&x[i], tmp.data(), block);
        const auto r = cal.calibrationResult();
        if (r.valid) {
            userF0 = r.medianF0;
            std::printf("calibration: median %.1f Hz (p10 %.1f, p90 %.1f), speech level %.1f dB conf %.2f\n", r.medianF0, r.p10, r.p90, r.speechLevelDb, r.confidence);
        } else {
            std::printf("calibration: not enough voiced speech\n");
        }
    }
    eng.setUserF0(userF0);

    const int L = eng.latencySamples();
    std::vector<float> in(x);
    in.resize(x.size() + (size_t)L + (size_t)block * 2, 0.0f);
    std::vector<float> y(in.size(), 0.0f);
    const auto t0 = std::chrono::steady_clock::now();
    size_t i = 0;
    for (; i + (size_t)block <= in.size(); i += (size_t)block) eng.process(&in[i], &y[i], block);
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();

    wav::Audio o;
    o.sampleRate = 48000;
    o.channels = 1;
    const size_t start = raw ? 0 : (size_t)L;
    o.data.assign(y.begin() + (long)start, y.begin() + (long)(start + x.size()));
    wav::write(argv[2], o);
    std::printf("preset=%s latency=%d (%.1f ms) rtf=%.4f medianF0=%.1f autoLevel=%.1f dB\n", argv[3], L, L / 48.0,
                secs / ((double)x.size() / 48000.0), eng.meters().medianF0, eng.meters().autoLevelDb);
    return 0;
}
