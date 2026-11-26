#include "config.h"
#include <cmath>
#include <cstring>
#include "../../third_party/json.hpp"
#include "platform.h"

using nlohmann::json;

namespace qs {

namespace {

const char* kEnvFields[] = {"inputGainDb", "highpassHz", "denoise", "denoiseMix", "gate", "gateThresholdDb",
                            "gateReleaseMs", "gateUseVad", "outputGainDb", "autoLevel"};

bool isEnvField(const char* name) {
    for (const char* f : kEnvFields)
        if (!std::strcmp(f, name)) return true;
    return false;
}

json paramsToJson(const VoiceParams& p) {
    json j = json::object();
    forEachParam(p, [&](const char* name, const auto& v) { j[name] = v; });
    return j;
}

void paramsFromJson(const json& j, VoiceParams& p) {
    if (!j.is_object()) return;
    forEachParam(p, [&](const char* name, auto& v) {
        auto it = j.find(name);
        if (it == j.end()) return;
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
            if (it->is_boolean()) v = it->get<bool>();
        } else {
            if (it->is_number()) {
                const double d = it->get<double>();
                if (std::isfinite(d)) v = (T)d;
            }
        }
    });
}

json hotkeyToJson(const Hotkey& h) { return json{{"vk", h.vk}, {"mods", h.mods}}; }
Hotkey hotkeyFromJson(const json& j) {
    Hotkey h;
    if (j.is_object()) {
        h.vk = j.value("vk", 0);
        h.mods = j.value("mods", 0);
    }
    return h;
}

json presetJson(const Preset& p) {
    return json{{"id", p.id}, {"name", p.nameZh}, {"nameEn", p.nameEn}, {"desc", p.descZh}, {"params", paramsToJson(p.params)}};
}

bool presetFromJsonObj(const json& j, Preset& p) {
    if (!j.is_object() || !j.contains("params")) return false;
    p.nameZh = j.value("name", std::string("preset"));
    p.nameEn = j.value("nameEn", p.nameZh);
    p.descZh = j.value("desc", std::string());
    p.descEn = p.descZh;
    p.id = j.value("id", std::string("user:") + p.nameZh);
    if (p.id.rfind("user:", 0) != 0) p.id = "user:" + p.id;
    p.category = PresetCategory::User;
    p.params = VoiceParams{};
    paramsFromJson(j["params"], p.params);
    p.needsCalibration = p.params.pitchAdaptive;
    return true;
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

std::string settingsPath() { return joinPath(configDirectory(), "QianSheng.json"); }

bool loadSettings(AppSettings& s) {
    s.setDefaults();
    std::string text;
    if (!readFile(settingsPath(), text)) return false;
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    s.configVersion = j.value("version", 1);
    s.language = j.value("language", s.language);
    if (j.contains("audio")) {
        const json& a = j["audio"];
        s.inputDevice = a.value("input", s.inputDevice);
        s.outputDevice = a.value("output", s.outputDevice);
        s.monitorDevice = a.value("monitor", s.monitorDevice);
        s.monitorOn = a.value("monitorOn", s.monitorOn);
        s.monitorVolume = a.value("monitorVolume", s.monitorVolume);
        s.lowLatency = a.value("lowLatency", s.lowLatency);
    }
    if (j.contains("calibration")) {
        const json& c = j["calibration"];
        s.userF0 = c.value("f0", 0.0f);
        s.userF0Low = c.value("f0Low", 0.0f);
        s.userF0High = c.value("f0High", 0.0f);
    }
    s.presetId = j.value("preset", s.presetId);
    s.lastVoicePreset = j.value("lastVoicePreset", s.lastVoicePreset);
    if (j.contains("params")) paramsFromJson(j["params"], s.params);
    s.userPresets.clear();
    if (j.contains("userPresets") && j["userPresets"].is_array())
        for (const json& u : j["userPresets"]) {
            Preset p;
            if (presetFromJsonObj(u, p)) s.userPresets.push_back(p);
        }
    if (j.contains("favorites") && j["favorites"].is_array())
        for (size_t i = 0; i < s.favorites.size() && i < j["favorites"].size(); ++i)
            if (j["favorites"][i].is_string()) s.favorites[i] = j["favorites"][i].get<std::string>();
    if (j.contains("hotkeys") && j["hotkeys"].is_array())
        for (size_t i = 0; i < s.hotkeys.size() && i < j["hotkeys"].size(); ++i) s.hotkeys[i] = hotkeyFromJson(j["hotkeys"][i]);
    if (j.contains("favoriteKeys") && j["favoriteKeys"].is_array())
        for (size_t i = 0; i < s.favoriteKeys.size() && i < j["favoriteKeys"].size(); ++i) s.favoriteKeys[i] = hotkeyFromJson(j["favoriteKeys"][i]);
    s.pttEnabled = j.value("pttEnabled", false);
    if (j.contains("sounds") && j["sounds"].is_array())
        for (size_t i = 0; i < s.sounds.size() && i < j["sounds"].size(); ++i) {
            const json& o = j["sounds"][i];
            if (!o.is_object()) continue;
            s.sounds[i].path = o.value("path", std::string());
            s.sounds[i].name = o.value("name", std::string());
            s.sounds[i].volume = o.value("volume", 0.8f);
            if (o.contains("hotkey")) s.sounds[i].hotkey = hotkeyFromJson(o["hotkey"]);
        }
    s.soundsVolume = j.value("soundsVolume", s.soundsVolume);
    s.firstRunDone = j.value("firstRunDone", false);
    s.closeToTray = j.value("closeToTray", true);
    s.trayHintShown = j.value("trayHintShown", false);
    s.windowW = j.value("windowW", 0);
    s.windowH = j.value("windowH", 0);
    return true;
}

bool saveSettings(const AppSettings& s) {
    json j;
    j["version"] = kConfigVersion;
    j["language"] = s.language;
    j["audio"] = {{"input", s.inputDevice}, {"output", s.outputDevice}, {"monitor", s.monitorDevice},
                  {"monitorOn", s.monitorOn}, {"monitorVolume", s.monitorVolume}, {"lowLatency", s.lowLatency}};
    j["calibration"] = {{"f0", s.userF0}, {"f0Low", s.userF0Low}, {"f0High", s.userF0High}};
    j["preset"] = s.presetId;
    j["lastVoicePreset"] = s.lastVoicePreset;
    j["params"] = paramsToJson(s.params);
    json up = json::array();
    for (const auto& p : s.userPresets) up.push_back(presetJson(p));
    j["userPresets"] = up;
    j["favorites"] = s.favorites;
    json hk = json::array();
    for (const auto& h : s.hotkeys) hk.push_back(hotkeyToJson(h));
    j["hotkeys"] = hk;
    json fk = json::array();
    for (const auto& h : s.favoriteKeys) fk.push_back(hotkeyToJson(h));
    j["favoriteKeys"] = fk;
    j["pttEnabled"] = s.pttEnabled;
    json snd = json::array();
    for (const auto& x : s.sounds) snd.push_back({{"path", x.path}, {"name", x.name}, {"volume", x.volume}, {"hotkey", hotkeyToJson(x.hotkey)}});
    j["sounds"] = snd;
    j["soundsVolume"] = s.soundsVolume;
    j["firstRunDone"] = s.firstRunDone;
    j["closeToTray"] = s.closeToTray;
    j["trayHintShown"] = s.trayHintShown;
    j["windowW"] = s.windowW;
    j["windowH"] = s.windowH;
    return writeFileAtomic(settingsPath(), j.dump(2, ' ', false, json::error_handler_t::replace));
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

bool voiceFieldsEqual(const VoiceParams& a, const VoiceParams& b) {
    const json ja = paramsToJson(a), jb = paramsToJson(b);
    for (auto it = ja.begin(); it != ja.end(); ++it) {
        // the big on/off switch is not a preset tweak
        if (isEnvField(it.key().c_str()) || it.key() == "voiceOn") continue;
        const json& vb = jb[it.key()];
        if (it->is_number() && vb.is_number()) {
            if (std::fabs(it->get<double>() - vb.get<double>()) > 1e-4) return false;
        } else if (*it != vb) {
            return false;
        }
    }
    return true;
}

std::string presetToJson(const Preset& p) {
    json j = presetJson(p);
    j["app"] = "QianSheng";
    return j.dump(2, ' ', false, json::error_handler_t::replace);
}

bool presetFromJson(const std::string& text, Preset& p) {
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded()) return false;
    return presetFromJsonObj(j, p);
}

}  // namespace qs
