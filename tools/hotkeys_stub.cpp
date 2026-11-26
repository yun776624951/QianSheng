// Non-Windows stand-in for the global hotkey poller (UI preview / tests only).
#include "../src/app/hotkeys.h"
namespace qs {
void HotkeyManager::start(void* hwnd, AudioEngine* audio) { hwnd_ = hwnd; audio_ = audio; }
void HotkeyManager::stop() {}
void HotkeyManager::setBindings(const AppSettings& s) { actions_ = s.hotkeys; favs_ = s.favoriteKeys; pttEnabled_ = s.pttEnabled; }
void HotkeyManager::beginCapture() { capturing_.store(true); }
void HotkeyManager::cancelCapture() { capturing_.store(false); }
int HotkeyManager::pollCapture(Hotkey&) { return 0; }
void HotkeyManager::run() {}
std::string HotkeyManager::keyName(const Hotkey& h) {
    if (!h.valid()) return "";
    std::string s;
    if (h.mods & kModCtrl) s += "Ctrl+";
    if (h.mods & kModAlt) s += "Alt+";
    if (h.mods & kModShift) s += "Shift+";
    if (h.vk == 0x25) return s + "Left";
    if (h.vk == 0x27) return s + "Right";
    if ((h.vk >= '0' && h.vk <= '9') || (h.vk >= 'A' && h.vk <= 'Z')) return s + (char)h.vk;
    return s + "VK" + std::to_string(h.vk);
}
}  // namespace qs
