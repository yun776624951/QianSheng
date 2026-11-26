#include "hotkeys.h"
#include "audio_engine.h"
#include "platform.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

namespace qs {

namespace {

bool isDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

int currentMods() {
    int m = 0;
    if (isDown(VK_CONTROL)) m |= kModCtrl;
    if (isDown(VK_MENU)) m |= kModAlt;
    if (isDown(VK_SHIFT)) m |= kModShift;
    if (isDown(VK_LWIN) || isDown(VK_RWIN)) m |= kModWin;
    return m;
}

bool isModifierVk(int vk) {
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_LWIN || vk == VK_RWIN;
}

}  // namespace

void HotkeyManager::start(void* hwnd, AudioEngine* audio) {
    stop();
    hwnd_ = hwnd;
    audio_ = audio;
    quit_.store(false);
    th_ = std::thread([this] { run(); });
}

void HotkeyManager::stop() {
    quit_.store(true);
    if (th_.joinable()) th_.join();
}

void HotkeyManager::setBindings(const AppSettings& s) {
    std::lock_guard<std::mutex> lk(mtx_);
    actions_ = s.hotkeys;
    favs_ = s.favoriteKeys;
    for (int i = 0; i < Soundboard::kSlots; ++i) sounds_[(size_t)i] = s.sounds[(size_t)i].hotkey;
    pttEnabled_ = s.pttEnabled;
}

void HotkeyManager::beginCapture() {
    capState_.store(0);
    capturing_.store(true);
}
void HotkeyManager::cancelCapture() { capturing_.store(false); }

int HotkeyManager::pollCapture(Hotkey& out) {
    const int st = capState_.load();
    if (st == 0) return 0;
    if (st == 1) {
        std::lock_guard<std::mutex> lk(mtx_);
        out = captured_;
    }
    capState_.store(0);
    return st;
}

void HotkeyManager::run() {
    timeBeginPeriod(1);
    std::array<bool, 256> prev{};
    for (int vk = 1; vk < 256; ++vk) prev[(size_t)vk] = isDown(vk);
    bool pttPrev = false;
    while (!quit_.load()) {
        Sleep(8);
        const int mods = currentMods();
        std::array<bool, 256> now{};
        for (int vk = 1; vk < 256; ++vk) now[(size_t)vk] = isDown(vk);
        auto pressed = [&](int vk) { return vk > 0 && vk < 256 && now[(size_t)vk] && !prev[(size_t)vk]; };

        if (capturing_.load()) {
            for (int vk = 3; vk < 256; ++vk) {  // skip left/right mouse (used to click the UI)
                if (!pressed(vk) || isModifierVk(vk)) continue;
                if (vk == VK_ESCAPE) { capturing_.store(false); capState_.store(2); break; }
                if (vk == VK_BACK || vk == VK_DELETE) { capturing_.store(false); capState_.store(3); break; }
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    captured_ = Hotkey{vk, mods};
                }
                capturing_.store(false);
                capState_.store(1);
                break;
            }
            prev = now;
            continue;
        }

        std::array<Hotkey, kHkActions> acts;
        std::array<Hotkey, kFavorites> favs;
        std::array<Hotkey, Soundboard::kSlots> snd;
        bool ptt;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            acts = actions_;
            favs = favs_;
            snd = sounds_;
            ptt = pttEnabled_;
        }
        HWND hwnd = (HWND)hwnd_;
        auto fire = [&](const Hotkey& h) { return h.valid() && pressed(h.vk) && mods == h.mods; };
        for (int a = 0; a < kHkActions; ++a) {
            if (a == (int)HkAction::PushToTalk) continue;
            if (fire(acts[(size_t)a])) PostMessageW(hwnd, kWmHotkey, (WPARAM)a, 0);
        }
        for (int i = 0; i < kFavorites; ++i)
            if (fire(favs[(size_t)i])) PostMessageW(hwnd, kWmHotkey, (WPARAM)(100 + i), 0);
        for (int i = 0; i < Soundboard::kSlots; ++i)
            if (fire(snd[(size_t)i])) {
                if (audio_) audio_->soundboard().play(i);  // play immediately, no UI round trip
                PostMessageW(hwnd, kWmHotkey, (WPARAM)(200 + i), 0);
            }
        // Push-to-talk: held state; modifiers only need to be held if the binding has them.
        const Hotkey& p = acts[(size_t)HkAction::PushToTalk];
        const bool held = ptt && p.valid() && now[(size_t)p.vk] && ((mods & p.mods) == p.mods);
        if (held != pttPrev) {
            if (audio_) audio_->setPttHeld(held);
            pttPrev = held;
        }
        prev = now;
    }
    timeEndPeriod(1);
}

std::string HotkeyManager::keyName(const Hotkey& h) {
    if (!h.valid()) return "";
    std::string s;
    if (h.mods & kModCtrl) s += "Ctrl+";
    if (h.mods & kModAlt) s += "Alt+";
    if (h.mods & kModShift) s += "Shift+";
    if (h.mods & kModWin) s += "Win+";
    switch (h.vk) {
        case VK_MBUTTON: return s + "Mouse3";
        case VK_XBUTTON1: return s + "Mouse4";
        case VK_XBUTTON2: return s + "Mouse5";
        case VK_LEFT: return s + "Left";
        case VK_RIGHT: return s + "Right";
        case VK_UP: return s + "Up";
        case VK_DOWN: return s + "Down";
        case VK_PRIOR: return s + "PgUp";
        case VK_NEXT: return s + "PgDn";
        case VK_HOME: return s + "Home";
        case VK_END: return s + "End";
        case VK_INSERT: return s + "Ins";
        case VK_SPACE: return s + "Space";
        case VK_CAPITAL: return s + "CapsLock";
        case VK_TAB: return s + "Tab";
        case VK_RETURN: return s + "Enter";
        default: break;
    }
    if (h.vk >= VK_F1 && h.vk <= VK_F24) return s + "F" + std::to_string(h.vk - VK_F1 + 1);
    if ((h.vk >= '0' && h.vk <= '9') || (h.vk >= 'A' && h.vk <= 'Z')) return s + (char)h.vk;
    if (h.vk >= VK_NUMPAD0 && h.vk <= VK_NUMPAD9) return s + "Num" + std::to_string(h.vk - VK_NUMPAD0);
    wchar_t buf[64] = {0};
    const UINT sc = MapVirtualKeyW((UINT)h.vk, MAPVK_VK_TO_VSC);
    if (sc && GetKeyNameTextW((LONG)(sc << 16), buf, 64) > 0) return s + wideToUtf8(buf);
    return s + "VK" + std::to_string(h.vk);
}

}  // namespace qs
