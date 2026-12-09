#include "config.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <cstdint>
#include <limits>
#include <mutex>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "../../third_party/json.hpp"
#include "platform.h"

using nlohmann::json;

namespace qs {

namespace {

// Programs we already warned about (AppSettings::linkTipsShown): a fixed-size, clean list, so a
// hand-edited or shared settings file cannot grow it without bound.
constexpr size_t kMaxLinkTips = 32;
constexpr size_t kMaxLinkTipLen = 64;

const char* kEnvFields[] = {"inputGainDb", "highpassHz", "denoise", "denoiseMix", "gate", "gateThresholdDb",
                            "gateReleaseMs", "gateUseVad", "outputGainDb", "autoLevel"};

bool isEnvField(const char* name) {
    for (const char* f : kEnvFields)
        if (!std::strcmp(f, name)) return true;
    return false;
}

// ---------------------------------------------------------------- non-throwing JSON access
// Settings and preset files are untrusted input (hand edits, sync conflicts, other versions,
// shared presets). Every read below checks the type first, so a wrong type can only ever
// fall back to the default - nlohmann's value()/get<>() would throw instead.

const json* member(const json& o, const char* key) {
    if (!o.is_object()) return nullptr;
    const auto it = o.find(key);
    return it == o.end() ? nullptr : &*it;
}

const json* getObj(const json& o, const char* key) {
    const json* v = member(o, key);
    return v && v->is_object() ? v : nullptr;
}

const json* getArr(const json& o, const char* key) {
    const json* v = member(o, key);
    return v && v->is_array() ? v : nullptr;
}

std::string getStr(const json& o, const char* key, const std::string& def, size_t maxLen = 4096) {
    const json* v = member(o, key);
    if (!v || !v->is_string()) return def;
    std::string s = v->get<std::string>();
    if (s.size() > maxLen) s.resize(maxLen);
    return s;
}

bool getBool(const json& o, const char* key, bool def) {
    const json* v = member(o, key);
    return v && v->is_boolean() ? v->get<bool>() : def;
}

double getNum(const json& o, const char* key, double def) {
    const json* v = member(o, key);
    if (!v || !v->is_number()) return def;
    const double d = v->get<double>();
    return std::isfinite(d) ? d : def;
}

float getFloat(const json& o, const char* key, float def, float lo, float hi) {
    const double d = getNum(o, key, def);
    return (float)std::max((double)lo, std::min((double)hi, d));
}

int getInt(const json& o, const char* key, int def, int lo, int hi) {
    const double d = getNum(o, key, def);
    if (d < (double)lo || d > (double)hi) return def;
    return (int)d;
}

int configVersion(const json& o) {
    const json* v = member(o, "version");
    if (!v || !v->is_number()) return 1;
    const double d = v->get<double>();
    if (!std::isfinite(d)) return 1;
    if (d > (double)std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
    if (d < 0.0) return 0;
    return (int)d;
}

// ---------------------------------------------------------------- converters

json paramsToJson(const VoiceParams& p) {
    json j = json::object();
    forEachParam(p, [&](const char* name, const auto& v) { j[name] = v; });
    return j;
}

void paramsFromJson(const json& j, VoiceParams& p) {
    if (!j.is_object()) return;
    forEachParam(p, [&](const char* name, auto& v) {
        const json* m = member(j, name);
        if (!m) return;
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
            if (m->is_boolean()) v = m->get<bool>();
        } else {
            if (!m->is_number()) return;
            const double d = m->get<double>();
            if (!std::isfinite(d)) return;
            // clamp in double first: converting an out-of-range double is undefined behaviour
            if constexpr (std::is_same_v<T, int>) v = (int)std::max(-1e9, std::min(1e9, d));
            else v = (T)std::max(-3.0e38, std::min(3.0e38, d));
        }
    });
    sanitize(p);
}

json hotkeyToJson(const Hotkey& h) { return json{{"vk", h.vk}, {"mods", h.mods}}; }

Hotkey hotkeyFromJson(const json& j) {
    Hotkey h;
    h.vk = getInt(j, "vk", 0, 0, 255);
    h.mods = getInt(j, "mods", 0, 0, 15);
    if (h.vk == 0) h.mods = 0;
    return h;
}

json presetJson(const Preset& p) {
    return json{{"id", p.id}, {"name", p.nameZh}, {"nameEn", p.nameEn}, {"desc", p.descZh}, {"params", paramsToJson(p.params)}};
}

bool presetFromJsonObj(const json& j, Preset& p) {
    const json* params = getObj(j, "params");
    if (!params) return false;
    p.nameZh = getStr(j, "name", "preset", 200);
    if (p.nameZh.empty()) p.nameZh = "preset";
    p.nameEn = getStr(j, "nameEn", p.nameZh, 200);
    p.descZh = getStr(j, "desc", std::string(), 2000);
    p.descEn = p.descZh;
    p.id = getStr(j, "id", std::string("user:") + p.nameZh, 256);
    if (p.id.rfind("user:", 0) != 0) p.id = "user:" + p.id;
    p.category = PresetCategory::User;
    p.params = VoiceParams{};
    paramsFromJson(*params, p.params);
    p.needsCalibration = p.params.pitchAdaptive;
    return true;
}

bool readJsonObject(const std::string& path, json& out) {
    std::string text;
    if (!readFile(path, text)) return false;
    try {
        json j = json::parse(text, nullptr, false);
        if (j.is_discarded() || !j.is_object()) return false;
        out = std::move(j);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

void mergeKnown(json& dst, json values) {
    if (dst.is_object() && values.is_object()) {
        for (auto& item : values.items()) {
            auto old = dst.find(item.key());
            if (old == dst.end()) dst[item.key()] = std::move(item.value());
            else mergeKnown(old.value(), std::move(item.value()));
        }
        return;
    }
    if (dst.is_array() && values.is_array()) {
        json source = std::move(values);
        json merged = std::move(dst);
        for (size_t i = 0; i < source.size(); ++i) {
            if (i < merged.size()) mergeKnown(merged[i], std::move(source[i]));
            else merged.push_back(std::move(source[i]));
        }
        if (merged.size() > source.size()) merged.erase(merged.begin() + source.size(), merged.end());
        dst = std::move(merged);
        return;
    }
    dst = std::move(values);
}

void setKnown(json& dst, const char* key, json value) {
    auto old = dst.find(key);
    if (old == dst.end()) dst[key] = std::move(value);
    else mergeKnown(old.value(), std::move(value));
}

// At most kMaxLinkTips entries, each non-empty and at most kMaxLinkTipLen characters, no duplicates.
void sanitizeLinkTips(std::vector<std::string>& tips) {
    std::vector<std::string> out;
    for (const std::string& s : tips) {
        if (s.empty() || s.size() > kMaxLinkTipLen) continue;
        if (std::find(out.begin(), out.end(), s) != out.end()) continue;
        out.push_back(s);
        if (out.size() >= kMaxLinkTips) break;
    }
    tips.swap(out);
}

// Fills `s` (already holding defaults) from a parsed settings object. Never throws.
void applySettings(const json& j, AppSettings& s) {
    s.configVersion = configVersion(j);
    const std::string lang = getStr(j, "language", s.language, 16);
    if (lang == "zh" || lang == "en") s.language = lang;
    if (const json* a = getObj(j, "audio")) {
        s.inputDevice = getStr(*a, "input", s.inputDevice);
        s.outputDevice = getStr(*a, "output", s.outputDevice);
        s.monitorDevice = getStr(*a, "monitor", s.monitorDevice);
        s.monitorOn = getBool(*a, "monitorOn", s.monitorOn);
        s.monitorVolume = getFloat(*a, "monitorVolume", s.monitorVolume, 0.0f, 1.5f);
        s.lowLatency = getBool(*a, "lowLatency", s.lowLatency);
    }
    if (const json* c = getObj(j, "calibration")) {
        s.userF0 = getFloat(*c, "f0", 0.0f, 0.0f, 2000.0f);
        s.userF0Low = getFloat(*c, "f0Low", 0.0f, 0.0f, 2000.0f);
        s.userF0High = getFloat(*c, "f0High", 0.0f, 0.0f, 2000.0f);
    }
    s.presetId = getStr(j, "preset", s.presetId, 256);
    s.lastVoicePreset = getStr(j, "lastVoicePreset", s.lastVoicePreset, 256);
    if (const json* p = getObj(j, "params")) paramsFromJson(*p, s.params);
    s.userPresets.clear();
    if (const json* ups = getArr(j, "userPresets")) {
        for (const json& u : *ups) {
            Preset p;
            if (!presetFromJsonObj(u, p)) continue;
            p.id = makeUniquePresetId(s.userPresets, p.id);  // older versions could save duplicates
            s.userPresets.push_back(p);
            if (s.userPresets.size() >= 1000) break;
        }
    }
    if (const json* f = getArr(j, "favorites"))
        for (size_t i = 0; i < s.favorites.size() && i < f->size(); ++i)
            if ((*f)[i].is_string()) s.favorites[i] = (*f)[i].get<std::string>();
    s.linkTipsShown.clear();
    if (const json* t = getArr(j, "linkTipsShown"))
        for (size_t i = 0; i < t->size() && i < kMaxLinkTips; ++i)
            if ((*t)[i].is_string()) s.linkTipsShown.push_back((*t)[i].get<std::string>());
    sanitizeLinkTips(s.linkTipsShown);
    if (const json* hk = getArr(j, "hotkeys"))
        for (size_t i = 0; i < s.hotkeys.size() && i < hk->size(); ++i) s.hotkeys[i] = hotkeyFromJson((*hk)[i]);
    if (const json* fk = getArr(j, "favoriteKeys"))
        for (size_t i = 0; i < s.favoriteKeys.size() && i < fk->size(); ++i) s.favoriteKeys[i] = hotkeyFromJson((*fk)[i]);
    s.pttEnabled = getBool(j, "pttEnabled", false);
    if (const json* snd = getArr(j, "sounds"))
        for (size_t i = 0; i < s.sounds.size() && i < snd->size(); ++i) {
            const json& o = (*snd)[i];
            if (!o.is_object()) continue;
            s.sounds[i].path = getStr(o, "path", std::string());
            s.sounds[i].name = getStr(o, "name", std::string(), 256);
            s.sounds[i].volume = getFloat(o, "volume", 0.8f, 0.0f, 1.5f);
            if (const json* h = member(o, "hotkey")) s.sounds[i].hotkey = hotkeyFromJson(*h);
        }
    s.soundsVolume = getFloat(j, "soundsVolume", s.soundsVolume, 0.0f, 1.5f);
    s.firstRunDone = getBool(j, "firstRunDone", false);
    s.closeToTray = getBool(j, "closeToTray", true);
    s.trayHintShown = getBool(j, "trayHintShown", false);
    s.diagAutoClean = getBool(j, "diagAutoClean", true);
    s.lastCrashAck = getStr(j, "lastCrashAck", s.lastCrashAck, 256);
    s.windowW = getInt(j, "windowW", 0, 0, 20000);
    s.windowH = getInt(j, "windowH", 0, 0, 20000);
    if (const json* a = getObj(j, "ai")) {
        AiSettings& ai = s.ai;
        ai.enabled = getBool(*a, "enabled", ai.enabled);
        ai.root = getStr(*a, "root", ai.root, 1024);
        ai.model = getStr(*a, "model", ai.model, 256);
        ai.pitchAuto = getBool(*a, "pitchAuto", ai.pitchAuto);
        ai.pitch = getFloat(*a, "pitch", ai.pitch, -24.0f, 24.0f);
        ai.formant = getFloat(*a, "formant", ai.formant, -12.0f, 12.0f);
        ai.indexRate = getFloat(*a, "indexRate", ai.indexRate, 0.0f, 1.0f);
        ai.rmsMix = getFloat(*a, "rmsMix", ai.rmsMix, 0.0f, 1.0f);
        ai.blockMs = getInt(*a, "blockMs", ai.blockMs, 40, 500);
        ai.blockAuto = getBool(*a, "blockAuto", ai.blockAuto);
        ai.crossfadeMs = getInt(*a, "crossfadeMs", ai.crossfadeMs, 10, 200);
        ai.extraMs = getInt(*a, "extraMs", ai.extraMs, 0, 3000);
        ai.f0Method = getInt(*a, "f0Method", ai.f0Method, 0, 2);
        ai.sanitize();
    }
}

std::string timestamp() {
    char b[32] = "unknown";
    const std::time_t now = std::time(nullptr);
    if (const std::tm* lt = std::localtime(&now)) std::strftime(b, sizeof b, "%Y%m%d-%H%M%S", lt);
    return b;
}

}  // namespace

void AppSettings::setDefaults() {
    *this = AppSettings{};
    const Preset* p = findBuiltinPreset(presetId);
    if (p) params = p->params;
    // Windows virtual-key codes
    const int VK_LEFT_ = 0x25, VK_RIGHT_ = 0x27;
    hotkeys[(int)HkAction::ToggleVoice] = {'V', kModCtrl | kModAlt};
    hotkeys[(int)HkAction::ToggleMute] = {'M', kModCtrl | kModAlt};
    hotkeys[(int)HkAction::PushToTalk] = {0, 0};
    hotkeys[(int)HkAction::NextPreset] = {VK_RIGHT_, kModCtrl | kModAlt};
    hotkeys[(int)HkAction::PrevPreset] = {VK_LEFT_, kModCtrl | kModAlt};
    hotkeys[(int)HkAction::StopSounds] = {'S', kModCtrl | kModAlt};
    hotkeys[(int)HkAction::ToggleMonitor] = {'H', kModCtrl | kModAlt};
    const char* favs[kFavorites] = {"original", "m2f_natural", "m2f_sweet", "f2m_natural", "robot", "monster", "chipmunk", "telephone", "autotune_hard"};
    for (int i = 0; i < kFavorites; ++i) {
        favorites[(size_t)i] = favs[i];
        favoriteKeys[(size_t)i] = {'1' + i, kModCtrl | kModAlt};
    }
}

void AiSettings::sanitize() {
    auto clampF = [](float v, float lo, float hi, float def) { return std::isfinite(v) ? std::max(lo, std::min(hi, v)) : def; };
    pitch = clampF(pitch, -24.0f, 24.0f, 0.0f);
    formant = clampF(formant, -12.0f, 12.0f, 0.0f);
    indexRate = clampF(indexRate, 0.0f, 1.0f, 0.3f);
    rmsMix = clampF(rmsMix, 0.0f, 1.0f, 0.5f);
    blockMs = std::max(40, std::min(500, blockMs / 10 * 10));
    crossfadeMs = std::max(10, std::min(200, crossfadeMs));
    extraMs = std::max(0, std::min(3000, extraMs));
    if (f0Method < 0 || f0Method > 2) f0Method = 0;
}

std::string settingsPath() { return joinPath(configDirectory(), "QianSheng.json"); }

std::string makeUniquePresetId(const std::vector<Preset>& userPresets, const std::string& base) {
    auto taken = [&](const std::string& id) {
        if (findBuiltinPreset(id)) return true;
        for (const auto& q : userPresets)
            if (q.id == id) return true;
        return false;
    };
    if (!taken(base)) return base;
    for (int n = 2; n < 100000; ++n) {
        std::string id = base + "_" + std::to_string(n);
        if (!taken(id)) return id;
    }
    return base + "_" + timestamp();
}

bool loadSettings(AppSettings& s) { return loadSettings(s, settingsPath()); }

bool loadSettings(AppSettings& s, const std::string& path) {
    s.setDefaults();
    try {
        if (!fileExists(path)) {
            s.loadStatus = ConfigLoadStatus::Missing;
            return false;
        }
        json j;
        if (readJsonObject(path, j)) {
            applySettings(j, s);
            s.loadStatus = ConfigLoadStatus::Ok;
            return true;
        }
        // Unreadable / not a JSON object. Keep it for inspection (and so the next save cannot
        // overwrite the evidence), then fall back to the last good copy if there is one.
        std::string quarantined;
        const std::string q = path + ".corrupt-" + timestamp();
        if (renameFile(path, q)) quarantined = q;
        json b;
        if (readJsonObject(path + ".bak", b)) {
            s.setDefaults();
            applySettings(b, s);
            s.loadStatus = ConfigLoadStatus::RestoredFromBackup;
            s.quarantinedPath = quarantined;
            return true;
        }
        s.setDefaults();
        s.loadStatus = ConfigLoadStatus::ResetCorrupt;
        s.quarantinedPath = quarantined;
        return false;
    } catch (const std::exception&) {
        s.setDefaults();
        s.loadStatus = ConfigLoadStatus::ResetCorrupt;
        return false;
    }
}

namespace {

class SettingsSaveLock {
public:
    explicit SettingsSaveLock(const std::string& path) {
#ifdef _WIN32
        std::uint64_t hash = 1469598103934665603ull;
        for (unsigned char c : path) {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        mutex_ = CreateMutexW(nullptr, FALSE, (L"Local\\QianShengConfig_" + std::to_wstring(hash)).c_str());
        if (!mutex_) return;
        const DWORD wait = WaitForSingleObject(mutex_, 5000);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            CloseHandle(mutex_);
            mutex_ = nullptr;
            return;
        }
        acquired_ = true;
#else
        static std::mutex mutex;
        lock_ = std::unique_lock<std::mutex>(mutex);
        acquired_ = true;
#endif
    }

    ~SettingsSaveLock() {
#ifdef _WIN32
        if (mutex_) {
            if (acquired_) ReleaseMutex(mutex_);
            CloseHandle(mutex_);
        }
#endif
    }

    bool acquired() const { return acquired_; }

private:
    bool acquired_ = false;
#ifdef _WIN32
    HANDLE mutex_ = nullptr;
#else
    std::unique_lock<std::mutex> lock_;
#endif
};

}  // namespace

bool saveSettings(const AppSettings& s) { return saveSettings(s, settingsPath()); }

bool saveSettings(const AppSettings& s, const std::string& path) {
    try {
        SettingsSaveLock saveLock(path);
        if (!saveLock.acquired()) return false;
        // Start from the current file so unknown fields written by other versions survive, and
        // keep the last good file as a backup that loadSettings() can fall back to.
        json j = json::object();
        if (fileExists(path)) {
            json existing;
            if (!readJsonObject(path, existing)) return false;
            const int existingVersion = configVersion(existing);
            if (existingVersion > kConfigVersion) return false;
            j = std::move(existing);
            copyFile(path, path + ".bak");
        }
        setKnown(j, "version", kConfigVersion);
        setKnown(j, "language", s.language);
        setKnown(j, "audio", json{{"input", s.inputDevice}, {"output", s.outputDevice}, {"monitor", s.monitorDevice},
                                  {"monitorOn", s.monitorOn}, {"monitorVolume", s.monitorVolume}, {"lowLatency", s.lowLatency}});
        setKnown(j, "calibration", json{{"f0", s.userF0}, {"f0Low", s.userF0Low}, {"f0High", s.userF0High}});
        setKnown(j, "preset", s.presetId);
        setKnown(j, "lastVoicePreset", s.lastVoicePreset);
        setKnown(j, "params", paramsToJson(s.params));
        json up = json::array();
        for (const auto& p : s.userPresets) up.push_back(presetJson(p));
        setKnown(j, "userPresets", std::move(up));
        setKnown(j, "favorites", s.favorites);
        json hk = json::array();
        for (const auto& h : s.hotkeys) hk.push_back(hotkeyToJson(h));
        setKnown(j, "hotkeys", std::move(hk));
        json fk = json::array();
        for (const auto& h : s.favoriteKeys) fk.push_back(hotkeyToJson(h));
        setKnown(j, "favoriteKeys", std::move(fk));
        setKnown(j, "pttEnabled", s.pttEnabled);
        json snd = json::array();
        for (const auto& x : s.sounds) snd.push_back({{"path", x.path}, {"name", x.name}, {"volume", x.volume}, {"hotkey", hotkeyToJson(x.hotkey)}});
        setKnown(j, "sounds", std::move(snd));
        setKnown(j, "soundsVolume", s.soundsVolume);
        setKnown(j, "firstRunDone", s.firstRunDone);
        setKnown(j, "closeToTray", s.closeToTray);
        setKnown(j, "trayHintShown", s.trayHintShown);
        std::vector<std::string> linkTips = s.linkTipsShown;
        sanitizeLinkTips(linkTips);
        setKnown(j, "linkTipsShown", linkTips);
        setKnown(j, "diagAutoClean", s.diagAutoClean);
        setKnown(j, "lastCrashAck", s.lastCrashAck);
        setKnown(j, "windowW", s.windowW);
        setKnown(j, "windowH", s.windowH);
        AiSettings ai = s.ai;
        ai.sanitize();
        setKnown(j, "ai", json{{"enabled", ai.enabled},     {"root", ai.root},         {"model", ai.model},         {"pitchAuto", ai.pitchAuto},
                               {"pitch", ai.pitch},         {"formant", ai.formant},   {"indexRate", ai.indexRate}, {"rmsMix", ai.rmsMix},
                               {"blockMs", ai.blockMs},     {"blockAuto", ai.blockAuto}, {"crossfadeMs", ai.crossfadeMs}, {"extraMs", ai.extraMs},
                               {"f0Method", ai.f0Method}});
        return writeFileAtomic(path, j.dump(2, ' ', false, json::error_handler_t::replace));
    } catch (const std::exception&) {
        return false;
    }
}

void applyPresetKeepingEnvironment(VoiceParams& dst, const VoiceParams& preset) {
    const VoiceParams env = dst;
    dst = preset;
    // copy environment fields back from the old settings
    VoiceParams& d = dst;
    const VoiceParams& e = env;
    d.inputGainDb = e.inputGainDb;
    d.highpassHz = e.highpassHz;
    d.denoise = e.denoise;
    d.denoiseMix = e.denoiseMix;
    d.gate = e.gate;
    d.gateThresholdDb = e.gateThresholdDb;
    d.gateReleaseMs = e.gateReleaseMs;
    d.gateUseVad = e.gateUseVad;
    d.outputGainDb = e.outputGainDb;
    d.autoLevel = e.autoLevel;
}

namespace {
inline bool fieldEqual(float x, float y) { return std::fabs(x - y) <= 1e-4f; }
inline bool fieldEqual(int x, int y) { return x == y; }
inline bool fieldEqual(bool x, bool y) { return x == y; }
}  // namespace

bool voiceFieldsEqual(const VoiceParams& a, const VoiceParams& b) {
    // Field-by-field (this runs every frame while the Voice tab is open; no JSON round trip).
    // The big on/off switch and the environment fields are not preset tweaks.
    bool equal = true;
#define QS_CMP_PARAM(type, name, def, lo, hi) \
    if (equal && !isEnvField(#name) && std::strcmp(#name, "voiceOn") != 0) equal = fieldEqual(a.name, b.name);
    QS_VOICE_PARAMS(QS_CMP_PARAM)
#undef QS_CMP_PARAM
    return equal;
}

std::string presetToJson(const Preset& p) {
    json j = presetJson(p);
    j["app"] = "QianSheng";
    return j.dump(2, ' ', false, json::error_handler_t::replace);
}

bool presetFromJson(const std::string& text, Preset& p) {
    try {
        const json j = json::parse(text, nullptr, false);
        if (j.is_discarded()) return false;
        return presetFromJsonObj(j, p);
    } catch (const std::exception&) {
        return false;
    }
}

}  // namespace qs
