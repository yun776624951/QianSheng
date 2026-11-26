// Race-free hand-off of "measure my voice" requests between the UI thread and the audio thread.
//
// Every request gets a generation number and every result carries the generation it belongs to,
// so the UI can never pick up a stale or foreign result (1.0.1 used two independent flags; a
// request landing in the middle of an audio callback could be "completed" with the previous
// result). The audio side never blocks: results are published with try_lock and retried on the
// next block. Engine is VoiceEngine in the app and a fake in the tests; it needs
// startCalibration(float), cancelCalibration(), calibrating(), calibrationResult() and
// calibrationProgress().
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include "../dsp/voice_engine.h"

namespace qs {

class CalibrationChannel {
public:
    // ---------------------------------------------------------------- UI thread
    // Starts a new measurement (superseding any earlier one) and returns its generation.
    uint32_t start(float voicedSeconds) {
        seconds_.store(voicedSeconds, std::memory_order_relaxed);
        const uint32_t g = reqGen_.load(std::memory_order_relaxed) + 1;  // the UI is the only writer
        reqGen_.store(g, std::memory_order_release);
        return g;
    }
    void cancel() { cancelGen_.store(reqGen_.load(std::memory_order_relaxed), std::memory_order_release); }
    // True while `gen` is the current request and no result for it has been published.
    bool pending(uint32_t gen) const {
        return gen != 0 && reqGen_.load(std::memory_order_acquire) == gen && doneGen_.load(std::memory_order_acquire) != gen;
    }
    // Copies the result of exactly `gen` (invalid if it was cancelled or abandoned).
    bool result(uint32_t gen, CalibrationResult& out) const {
        std::lock_guard<std::mutex> lk(mtx_);
        if (gen == 0 || resGen_ != gen) return false;
        out = res_;
        return true;
    }
    float progress() const { return progress_.load(std::memory_order_relaxed); }
    bool measuring() const { return measuring_.load(std::memory_order_relaxed); }

    // Call only while no audio callback can run (devices stopped): a measurement that was in
    // flight is stopped in the engine and published as failed, so the UI never waits forever.
    template <class Engine>
    void abandon(Engine& engine) {
        if (engine.calibrating()) engine.cancelCalibration();
        if (activeGen_ != 0 && !published_) {
            std::lock_guard<std::mutex> lk(mtx_);
            res_ = CalibrationResult{};
            resGen_ = activeGen_;
            doneGen_.store(activeGen_, std::memory_order_release);
            published_ = true;
        }
        measuring_.store(false, std::memory_order_relaxed);
    }

    // ---------------------------------------------------------------- audio thread
    template <class Engine>
    void beginBlock(Engine& engine) {
        const uint32_t req = reqGen_.load(std::memory_order_acquire);
        if (req != seenGen_) {
            seenGen_ = req;
            engine.startCalibration(seconds_.load(std::memory_order_relaxed));
            activeGen_ = req;
            published_ = false;
        }
        const uint32_t c = cancelGen_.load(std::memory_order_acquire);
        if (c != 0 && c == activeGen_ && !published_) {
            engine.cancelCalibration();
            publish(activeGen_, CalibrationResult{});  // retried next block if the UI holds the lock
        }
    }
    // True while this audio thread is measuring (drives the monitor mute for this block).
    template <class Engine>
    bool audioMeasuring(const Engine& engine) const {
        return activeGen_ != 0 && !published_ && engine.calibrating();
    }
    template <class Engine>
    void endBlock(const Engine& engine) {
        if (activeGen_ != 0 && !published_ && !engine.calibrating()) publish(activeGen_, engine.calibrationResult());
        const bool m = activeGen_ != 0 && !published_ && engine.calibrating();
        measuring_.store(m, std::memory_order_relaxed);
        progress_.store(m ? engine.calibrationProgress() : (published_ ? 1.0f : 0.0f), std::memory_order_relaxed);
    }

private:
    bool publish(uint32_t gen, const CalibrationResult& r) {
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock()) return false;
        res_ = r;
        resGen_ = gen;
        lk.unlock();
        doneGen_.store(gen, std::memory_order_release);
        published_ = true;
        return true;
    }

    // shared
    std::atomic<uint32_t> reqGen_{0}, cancelGen_{0}, doneGen_{0};
    std::atomic<float> seconds_{6.0f}, progress_{0.0f};
    std::atomic<bool> measuring_{false};
    mutable std::mutex mtx_;
    CalibrationResult res_;
    uint32_t resGen_ = 0;  // guarded by mtx_
    // audio thread only (or the UI thread while the devices are stopped)
    uint32_t seenGen_ = 0, activeGen_ = 0;
    bool published_ = true;
};

}  // namespace qs
