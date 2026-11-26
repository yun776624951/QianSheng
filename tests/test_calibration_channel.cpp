// QS-103: the voice-measurement hand-off must never deliver a stale or foreign result, never
// hang, and the audio thread's "measuring" state (which mutes the monitor) must match its engine.
// A UI thread fires start/cancel at random moments while an audio thread runs fake callbacks.
#include <atomic>
#include <chrono>
#include <random>
#include <thread>
#include "app/calibration_channel.h"
#include "support/check.h"

namespace {

struct FakeEngine {
    std::atomic<uint32_t>* startCounter = nullptr;
    bool active = false;
    int blocksLeft = 0;
    qs::CalibrationResult res;
    uint32_t startedAt = 0;
    void startCalibration(float) {
        active = true;
        blocksLeft = 1 + (int)(startCounter->load() % 7);
        startedAt = startCounter->fetch_add(1) + 1;  // every start gets a unique, increasing stamp
        res = qs::CalibrationResult{};
    }
    void cancelCalibration() { active = false; }
    bool calibrating() const { return active; }
    qs::CalibrationResult calibrationResult() const { return res; }
    float calibrationProgress() const { return 0.5f; }
    void processBlock() {
        if (active && --blocksLeft <= 0) {
            active = false;
            res.valid = true;
            res.medianF0 = (float)startedAt;  // identifies the start that produced it
        }
    }
};

}  // namespace

int main() {
    qs::CalibrationChannel ch;
    std::atomic<uint32_t> starts{0};
    std::atomic<bool> stop{false}, audioPaused{false}, audioIdle{false};
    std::atomic<int> stateMismatch{0};
    // Owned by the audio thread; the UI thread touches it only while the audio thread is paused
    // (exactly like AudioEngine::stop() + abandon()).
    FakeEngine eng;
    eng.startCounter = &starts;

    std::thread audio([&] {
        while (!stop.load()) {
            if (audioPaused.load()) {  // "devices stopped": no callbacks
                audioIdle.store(true);
                std::this_thread::yield();
                continue;
            }
            audioIdle.store(false);
            ch.beginBlock(eng);
            const bool measuring = ch.audioMeasuring(eng);
            if (measuring != eng.calibrating()) stateMismatch.fetch_add(1);
            eng.processBlock();
            ch.endBlock(eng);
        }
    });

    std::mt19937 rng(42);
    int completed = 0, cancelled = 0, superseded = 0, abandoned = 0;
    for (int iter = 0; iter < 20000; ++iter) {
        const uint32_t before = starts.load();
        const uint32_t gen = ch.start(6.0f);
        const int action = (int)(rng() % 10);
        if (action == 0) {
            ch.cancel();
        } else if (action == 1) {
            const uint32_t gen2 = ch.start(6.0f);  // the user pressed "measure again" immediately
            QS_CHECK(!ch.pending(gen), "superseded generation %u still pending", gen);
            ++superseded;
            (void)gen2;
            continue;  // gen2 is simply superseded by the next iteration's start
        } else if (action == 2) {
            // simulate AudioEngine::stop(): wait until no callback runs, then abandon. audioIdle is
            // cleared first, so seeing it set again proves the audio thread observed the pause.
            audioIdle.store(false);
            audioPaused.store(true);
            while (!audioIdle.load()) std::this_thread::yield();
            ch.abandon(eng);
            audioPaused.store(false);
        }
        const auto t0 = std::chrono::steady_clock::now();
        while (ch.pending(gen)) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) break;
            std::this_thread::yield();
        }
        QS_CHECK(!ch.pending(gen), "generation %u never completed", gen);
        qs::CalibrationResult r;
        const bool got = ch.result(gen, r);
        QS_CHECK(got, "no result for generation %u", gen);
        if (got && r.valid) {
            // a valid result must come from an engine start that happened after this request
            QS_CHECK(r.medianF0 > (float)before, "generation %u got a stale result (start #%g, request after #%u)", gen, r.medianF0, before);
            ++completed;
        } else if (action == 0) {
            ++cancelled;
        } else if (action == 2) {
            ++abandoned;
        }
        qs::CalibrationResult other;
        QS_CHECK(!ch.result(gen + 1, other), "result reported for a generation that was never requested");
    }
    stop.store(true);
    audio.join();
    QS_CHECK(stateMismatch.load() == 0, "audioMeasuring() disagreed with the engine %d times", stateMismatch.load());
    QS_INFO("completed %d, cancelled %d, superseded %d, abandoned %d", completed, cancelled, superseded, abandoned);
    QS_CHECK(completed > 1000, "too few completed measurements (%d)", completed);
    return qsTestResult();
}
