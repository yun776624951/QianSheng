// End-to-end check of the A/B preview on a real device: with the engine stopped and monitoring off,
// startPreview must open the monitor device itself, play half a second of silence, and hand the
// device back once the take and its fade-out are over. Needs a playback device: skipped (77) without one.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "app/audio_engine.h"
#include "support/check.h"

int main() {
    qs::AudioEngine e;
    std::string err;
    if (!e.initContext(err)) {
        std::printf("SKIPPED: no audio context (%s)\n", err.c_str());
        return 77;
    }

    // The engine is never started: this test must not open the microphone. The preview has to
    // work on its own and may open the monitor device only.
    QS_CHECK(e.formatReport().find("capture :") == std::string::npos, "no capture device may be open");

    const std::vector<float> silence(24000, 0.0f);  // half a second, and silent throughout
    if (!e.startPreview(silence, silence)) {
        std::puts("SKIPPED: no playback device");
        return 77;
    }
    QS_CHECK(e.previewActive(), "the preview is not active right after startPreview");
    QS_CHECK(!e.activeMonitor().empty(), "startPreview opened no monitor device");
    QS_CHECK(e.formatReport().find("monitor :") != std::string::npos, "the format report lists no monitor device");
    QS_INFO("preview monitor : %s", e.activeMonitor().c_str());

    e.selectPreviewSource(1);  // the processed take, from the same position
    const ULONGLONG t0 = GetTickCount64();
    bool ended = false;
    for (int i = 0; i < 150 && !ended; ++i) {  // 20 ms steps, 3 s at most
        Sleep(20);
        e.pollPreview();
        ended = !e.previewPlaying();
    }
    QS_CHECK(ended, "the take was still playing 3 s after startPreview");
    const ULONGLONG tEnd = GetTickCount64() - t0;

    bool faded = false;
    for (int i = 0; i < 50 && !faded; ++i) {  // 20 ms steps, 1 s at most
        Sleep(20);
        e.pollPreview();
        faded = !e.previewActive();
    }
    QS_CHECK(faded, "the preview was still active 1 s after the take ended");
    const ULONGLONG tFade = GetTickCount64() - t0;

    e.pollPreview();  // hands the preview-only monitor device back
    QS_CHECK(e.activeMonitor().empty(), "the preview monitor device is still open: '%s'", e.activeMonitor().c_str());
    QS_CHECK(e.formatReport().find("monitor :") == std::string::npos, "the format report still lists a monitor device");
    QS_CHECK(!e.consumeDeviceLost(), "closing the preview monitor was reported as a lost device");
    QS_INFO("take ended after %llu ms, fade-out finished after %llu ms", tEnd, tFade);
    return qsTestResult();
}

#else

#include <cstdio>

int main() { std::puts("SKIPPED: Windows-only"); return 77; }

#endif
