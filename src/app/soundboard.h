// Soundboard: decoded clips mixed into the outgoing voice (others hear them too).
#pragma once
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace qs {

class Soundboard {
public:
    static constexpr int kSlots = 12;
    static constexpr float kMaxSeconds = 120.0f;

    // Decodes a wav/mp3/flac file (UTF-8 path) to 48 kHz mono. UI thread.
    bool load(int slot, const std::string& utf8Path, std::string& error);
    void clear(int slot);
    bool hasClip(int slot) const;
    float clipSeconds(int slot) const;

    // Thread-safe triggers (UI / hotkey threads).
    void play(int slot);
    void stop(int slot);
    void stopAll();
    void setVolume(int slot, float v) { if (slot >= 0 && slot < kSlots) vol_[(size_t)slot].store(v); }
    void setMasterVolume(float v) { master_.store(v); }
    bool playing(int slot) const { return slot >= 0 && slot < kSlots && playingFlag_[(size_t)slot].load(); }
    float progress(int slot) const { return slot >= 0 && slot < kSlots ? prog_[(size_t)slot].load() : 0.0f; }

    // Audio thread: writes n mono samples (zeros when idle). Returns true if anything played.
    bool render(float* out, int n);

private:
    struct Clip { std::vector<float> data; };
    mutable std::mutex mtx_;
    std::array<std::unique_ptr<Clip>, kSlots> clips_;
    std::array<size_t, kSlots> pos_{};
    std::array<bool, kSlots> active_{};
    std::array<std::atomic<int>, kSlots> cmd_{};  // 0 none, 1 play, 2 stop
    std::array<std::atomic<float>, kSlots> vol_{};
    std::array<std::atomic<float>, kSlots> prog_{};
    std::array<std::atomic<bool>, kSlots> playingFlag_{};
    std::array<std::atomic<float>, kSlots> clipDur_{};  // lock-free duration cache for UI (0 = empty)
    std::atomic<bool> stopAll_{false};
    std::atomic<float> master_{0.8f};

public:
    Soundboard() {
        for (auto& v : vol_) v.store(0.8f);
        for (auto& c : cmd_) c.store(0);
        for (auto& p : prog_) p.store(0.0f);
        for (auto& p : playingFlag_) p.store(false);
        for (auto& d : clipDur_) d.store(0.0f);
    }
};

}  // namespace qs
