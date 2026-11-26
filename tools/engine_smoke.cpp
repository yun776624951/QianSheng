// Linux smoke test for the device layer (miniaudio null backend).
#include <chrono>
#include <cstdio>
#include <thread>
#include "../src/app/audio_engine.h"
#include "../src/dsp/presets.h"
int main() {
    qs::AudioEngine eng;
    std::string err;
    if (!eng.initContext(err)) { std::printf("ctx fail %s\n", err.c_str()); return 1; }
    std::printf("backend=%s caps=%zu plays=%zu\n", eng.backendName().c_str(), eng.captureDevices().size(), eng.playbackDevices().size());
    for (auto& d : eng.captureDevices()) std::printf("  cap: %s%s\n", d.name.c_str(), d.isDefault ? " (default)" : "");
    for (auto& d : eng.playbackDevices()) std::printf("  play: %s%s\n", d.name.c_str(), d.isDefault ? " (default)" : "");
    eng.setParams(qs::findBuiltinPreset("m2f_natural")->params);
    qs::AudioConfig cfg; cfg.monitorOn = true;
    if (!eng.start(cfg, err)) { std::printf("start fail %s\n", err.c_str()); return 1; }
    for (int i = 0; i < 6; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        auto m = eng.meters();
        std::printf("t=%.1fs running=%d cpu=%.3f latency=%.1fms engine=%.1fms underruns=%u silent=%.1fs\n", (i+1)*0.5, m.running, m.cpu, m.latencyMs, m.engineLatencyMs, m.underruns, m.silentSeconds);
        if (i == 2) { eng.setParams(qs::findBuiltinPreset("robot")->params); eng.soundboard().play(0); }
    }
    eng.startCalibration(0.5f);
    if (!eng.startDiagnostics(1.0f)) std::printf("diag start failed\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    qs::DiagCapture dc;
    const bool got = eng.takeDiagnostics(dc);
    std::printf("diag got=%d mic=%zu out=%zu frames=%zu\n%s", got, dc.mic.size(), dc.out.size(), dc.frames.size(), eng.formatReport().c_str());
    eng.stop();
    std::printf("stopped ok, deviceLost=%d rerouted=%d\n", eng.consumeDeviceLost(), eng.consumeRerouted());
    // restart with low latency, no denoise
    cfg.lowLatency = true; cfg.denoise = false;
    if (!eng.start(cfg, err)) { std::printf("restart fail\n"); return 1; }
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    auto m = eng.meters();
    std::printf("lowlat: latency=%.1fms engine=%.1fms underruns=%u cpu=%.3f\n", m.latencyMs, m.engineLatencyMs, m.underruns, m.cpu);
    eng.stop();
    return 0;
}
