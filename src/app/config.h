// Persistent settings (JSON, portable next to the exe when possible).
#pragma once
#include <array>
#include <string>
#include <vector>
#include "../dsp/params.h"
#include "../dsp/presets.h"
#include "soundboard.h"

namespace qs {

enum HotkeyMod : int { kModCtrl = 1, kModAlt = 2, kModShift = 4, kModWin = 8 };

struct Hotkey {
    int vk = 0;    // Windows virtual-key code (mouse buttons allowed), 0 = unbound
    int mods = 0;  // HotkeyMod bits
    bool valid() const { return vk != 0; }
    bool operator==(const Hotkey& o) const { return vk == o.vk && mods == o.mods; }
};

enum class HkAction : int { ToggleVoice = 0, ToggleMute, PushToTalk, NextPreset, PrevPreset, StopSounds, ToggleMonitor, Count };
constexpr int kHkActions = (int)HkAction::Count;
constexpr int kFavorites = 9;

struct SoundSlotCfg {
    std::string path;
    std::string name;
    float volume = 0.8f;
    Hotkey hotkey;
};

constexpr int kConfigVersion = 2;

// "AI 声线" (docs/ai-voice-design.md section 7). Stored under the "ai" key.
struct AiSettings {
    bool enabled = false;     // the AI voice replaces the PSOLA voice
    std::string root;         // AI root folder, "" = automatic
    std::string model;        // folder name under <root>\models
    bool pitchAuto = true;    // shift = 12*log2(model median F0 / measured speaking pitch)
    float pitch = 0.0f;       // manual shift, semitones (-24..24)
    float formant = 0.0f;     // semitones (-12..12)
    float indexRate = 0.3f;   // retrieval index strength (0..1)
    float rmsMix = 0.5f;      // loudness envelope: 0 = follow the input, 1 = the model's own
    int blockMs = 300;        // 40..500, multiple of 10 (latency vs. GPU load)
    bool blockAuto = true;    // let the worker benchmark and pick a smaller block while it loads
    int crossfadeMs = 50;     // 10..200
    int extraMs = 1000;       // 0..3000: context the model sees before each block
    int f0Method = 0;         // 0 rmvpe
    void sanitize();
};

// What loadSettings() found. Not persisted.
enum class ConfigLoadStatus : int { Ok = 0, Missing, RestoredFromBackup, ResetCorrupt };

struct AppSettings {
    int configVersion = kConfigVersion;  // version of the file that was loaded
    std::string language = "zh";
    // audio
    std::string inputDevice, outputDevice, monitorDevice;  // "" = follow the Windows default
    bool monitorOn = false;
    float monitorVolume = 0.8f;
    bool lowLatency = false;
    // calibration (speaking pitch)
    float userF0 = 0.0f, userF0Low = 0.0f, userF0High = 0.0f;
    // voice
    std::string presetId = "m2f_natural";
    std::string lastVoicePreset = "m2f_natural";  // last preset that actually changes the voice
    VoiceParams params;
    std::vector<Preset> userPresets;
    std::array<std::string, kFavorites> favorites;
    // hotkeys
    std::array<Hotkey, kHkActions> hotkeys;
    std::array<Hotkey, kFavorites> favoriteKeys;
    bool pttEnabled = false;
    // soundboard
    std::array<SoundSlotCfg, Soundboard::kSlots> sounds;
    float soundsVolume = 0.8f;
    // ui / app
    bool firstRunDone = false;
    bool closeToTray = true;
    bool trayHintShown = false;
    std::vector<std::string> linkTipsShown;  // programs we already showed the "receiving your changed voice" tip for
    bool diagAutoClean = true;  // delete diagnostics recordings older than 30 days
    std::string lastCrashAck;     // crash dump (file name) the user already acknowledged, "" = none
    int windowW = 0, windowH = 0;
    // AI voice
    AiSettings ai;

    // ---- load outcome (not persisted)
    ConfigLoadStatus loadStatus = ConfigLoadStatus::Missing;
    std::string quarantinedPath;  // where an unreadable settings file was moved to

    void setDefaults();
};

std::string settingsPath();
// Never throws. A file that cannot be parsed is moved aside (QianSheng.json.corrupt-<time>) and
// QianSheng.json.bak is tried; s.loadStatus tells the caller what happened.
bool loadSettings(AppSettings& s);   // false = defaults are in use
bool loadSettings(AppSettings& s, const std::string& path);
// Keeps the previous file as QianSheng.json.bak, preserves unknown object fields, and refuses to
// overwrite a file written by a newer settings version.
bool saveSettings(const AppSettings& s);
bool saveSettings(const AppSettings& s, const std::string& path);

// `base` if no built-in or user preset uses it, else base_2, base_3, ...
std::string makeUniquePresetId(const std::vector<Preset>& userPresets, const std::string& base);

// Voice/effect fields come from a preset; environment fields (input gain, noise
// handling, output gain) stay as the user set them.
void applyPresetKeepingEnvironment(VoiceParams& dst, const VoiceParams& preset);
bool voiceFieldsEqual(const VoiceParams& a, const VoiceParams& b);

std::string presetToJson(const Preset& p);
bool presetFromJson(const std::string& text, Preset& p);

}  // namespace qs
