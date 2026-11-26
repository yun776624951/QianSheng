// Global hotkeys by polling GetAsyncKeyState on a small thread.
// Polling (instead of RegisterHotKey) works with mouse side buttons, supports
// hold-to-talk, and never swallows the key from the game.
#pragma once
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include "config.h"

namespace qs {

class AudioEngine;

// Codes posted to the main window as WM_APP+1 (wParam):
//   0..kHkActions-1   action (HkAction)
//   100 + i           favourite preset slot i
//   200 + i           soundboard slot i
constexpr unsigned kWmHotkey = 0x8001;  // WM_APP + 1

class HotkeyManager {
public:
    ~HotkeyManager() { stop(); }
    void start(void* hwnd, AudioEngine* audio);
    void stop();
    void setBindings(const AppSettings& s);

    // Hotkey capture for the settings UI.
    void beginCapture();
    void cancelCapture();
    // 0 = still waiting, 1 = captured (out set), 2 = cancelled (Esc), 3 = cleared (Backspace/Delete)
    int pollCapture(Hotkey& out);
    bool capturing() const { return capturing_.load(); }

    static std::string keyName(const Hotkey& h);

private:
    void run();
    std::thread th_;
    std::atomic<bool> quit_{false};
    void* hwnd_ = nullptr;
    AudioEngine* audio_ = nullptr;
    std::mutex mtx_;
    std::array<Hotkey, kHkActions> actions_{};
    std::array<Hotkey, kFavorites> favs_{};
    std::array<Hotkey, Soundboard::kSlots> sounds_{};
    bool pttEnabled_ = false;
    std::atomic<bool> capturing_{false};
    std::atomic<int> capState_{0};
    Hotkey captured_;
};

}  // namespace qs
