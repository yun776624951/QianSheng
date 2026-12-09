// Optional real RVC worker smoke test. Set QS_TEST_REAL_MODEL, QS_TEST_PYTHON and
// QS_TEST_AI_DIR; without them the test is skipped (77).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>
#include "app/ai_bridge.h"
#include "app/ai_runtime.h"
#include "app/platform.h"
#include "support/check.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>

int main() {
    const std::string model = qs::environmentVariable("QS_TEST_REAL_MODEL");
    const std::string python = qs::environmentVariable("QS_TEST_PYTHON");
    if (model.empty() || python.empty()) {
        std::puts("SKIPPED: QS_TEST_REAL_MODEL and QS_TEST_PYTHON are required");
        return 77;
    }
    const qs::AiPaths paths = qs::resolveAiPaths(qs::environmentVariable("QIANSHENG_AI_ROOT"));
    const std::string aiDir = qs::environmentVariable("QS_TEST_AI_DIR");
    if (aiDir.empty() || !paths.envInstalled) {
        std::puts("SKIPPED: QS_TEST_AI_DIR and an installed AI environment are required");
        return 77;
    }
    timeBeginPeriod(1);
    qs::AiVoiceClient client;
    qs::AiWorkerConfig cfg;
    cfg.python = qs::utf8ToWide(paths.python);
    cfg.aiDir = qs::utf8ToWide(aiDir);
    cfg.assetsDir = qs::utf8ToWide(paths.assetsDir());
    cfg.modelPath = qs::utf8ToWide(qs::joinPath(model, "model.pth"));
    if (qs::fileExists(qs::joinPath(model, "model.index"))) cfg.indexPath = qs::utf8ToWide(qs::joinPath(model, "model.index"));
    cfg.logDir = qs::utf8ToWide(paths.logsDir());
    cfg.blockMs = 300;
    std::string error;
    const auto loadStart = std::chrono::steady_clock::now();
    QS_CHECK(client.start(cfg, &error), "start: %s", error.c_str());
    std::vector<float> input(480, 0.0f), output(480, 0.0f);
    qs::AiStatus status;
    for (int i = 0; i < 1800; ++i) {
        client.process(input.data(), output.data(), 480);
        status = client.status();
        if (status.state == qs::AiState::Ready || status.state == qs::AiState::Error) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    QS_CHECK(status.state == qs::AiState::Ready, "real worker ready: %s", status.text.c_str());
    const double loadSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - loadStart).count();
    QS_INFO("real model loaded in %.2f s: %s", loadSeconds, status.text.c_str());

    const int blockFrames = (int)std::lround(cfg.blockMs * 48.0);
    input.assign((size_t)blockFrames, 0.0f);
    output.assign((size_t)blockFrames, 0.0f);
    double peak = 0.0, sumSquares = 0.0, maxCallMs = 0.0;
    size_t samples = 0;
    for (int block = 0; block < 100; ++block) {
        for (int i = 0; i < blockFrames; ++i) {
            const double phase = 6.283185307179586 * 180.0 * (double)(block * blockFrames + i) / 48000.0;
            input[i] = 0.2f * (float)std::sin(phase) + 0.05f * (float)std::sin(phase * 2.0);
        }
        const auto before = std::chrono::steady_clock::now();
        client.process(input.data(), output.data(), blockFrames);
        maxCallMs = std::max(maxCallMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count());
        for (float value : output) {
            QS_CHECK(std::isfinite(value), "finite output at block %d", block);
            peak = std::max(peak, (double)std::fabs(value));
            sumSquares += (double)value * value;
            ++samples;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds((int)cfg.blockMs));
    }
    status = client.status();
    QS_CHECK(status.blocks >= 50, "converted blocks: %llu", (unsigned long long)status.blocks);
    QS_CHECK(peak > 0.001f, "non-silent model output, peak %.5f", peak);
    QS_CHECK(status.inferP95Ms > 0 && status.inferP95Ms < cfg.blockMs * 0.8, "inference p95 %.1f ms < %.1f ms", status.inferP95Ms, cfg.blockMs * 0.8);
    QS_CHECK(maxCallMs < 5.0, "audio callback never blocks: %.3f ms", maxCallMs);
    QS_INFO("real worker: %llu blocks, p95 %.1f ms, latency %.1f ms, rms %.5f, max process %.3f ms",
            (unsigned long long)status.blocks, status.inferP95Ms, status.latencyMs, std::sqrt(sumSquares / samples), maxCallMs);
    client.stop();
    timeEndPeriod(1);
    return qsTestResult();
}
#else
int main() { std::puts("SKIPPED: Windows-only"); return 77; }
#endif
