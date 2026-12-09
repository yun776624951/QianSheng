#include "app.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include "../../third_party/imgui/imgui.h"
#include "applog.h"
#include "crashdump.h"
#include "device_health.h"
#include "diagbundle.h"
#include "platform.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace qs {

bool gZh = true;

namespace {

const ImVec4 kAccent(0.545f, 0.361f, 0.965f, 1.0f);   // violet
const ImVec4 kAccent2(0.133f, 0.827f, 0.933f, 1.0f);  // cyan (output pitch)
const ImVec4 kWarn(0.961f, 0.620f, 0.043f, 1.0f);
const ImVec4 kErr(0.937f, 0.267f, 0.267f, 1.0f);
const ImVec4 kOk(0.133f, 0.773f, 0.369f, 1.0f);
const ImVec4 kDim(0.56f, 0.57f, 0.63f, 1.0f);

ImU32 col(const ImVec4& c, float a = 1.0f) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * a)); }

const char* kNoteNames[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

std::string noteName(float hz) {
    if (hz <= 0.0f) return "-";
    const int n = (int)std::lround(12.0f * std::log2(hz / 440.0f) + 69.0f);
    char b[16];
    std::snprintf(b, sizeof b, "%s%d", kNoteNames[((n % 12) + 12) % 12], n / 12 - 1);
    return b;
}

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

// One log line, printf-style. Never called from the audio callback (it does file IO).
void logf(LogLevel level, const char* tag, const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    logLine(level, tag, b);
}

// A multi-line text as one log line per non-empty line (the log format is one line = one entry).
void logLines(LogLevel level, const char* tag, const char* prefix, const std::string& text) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        if (end > pos) logLine(level, tag, (std::string(prefix) + text.substr(pos, end - pos)).c_str());
        pos = end + 1;
    }
}

// The logs folder, created if it does not exist yet ("" when it cannot be).
std::string logsFolder() {
    const std::string dir = logDirectory(configDirectory().c_str());
    if (!dir.empty()) makeDirectory(dir);
    return dir;
}

#ifdef _WIN32
// One value of HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion as text ("" if it is missing):
// DisplayVersion and CurrentBuild are REG_SZ, UBR (update build revision) is REG_DWORD.
std::string windowsVersionValue(const wchar_t* name) {
    const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    wchar_t text[128] = {0};
    DWORD cb = sizeof text;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, nullptr, text, &cb) == ERROR_SUCCESS) return wideToUtf8(text);
    DWORD value = 0;
    cb = sizeof value;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_DWORD, nullptr, &value, &cb) == ERROR_SUCCESS) return std::to_string(value);
    return std::string();
}
#endif

}  // namespace

// ============================================================================ setup

App::~App() {
    logLine(LogLevel::Info, "app", "shutdown");
    chain_.stop();  // idempotent: shutdown() may already have stopped it
    aiShutdown();
    previewShutdown();  // idempotent: joins the render thread before the buffers go away
}

void App::loadSettingsOnce() {
    if (settingsLoaded_) return;
    loadSettings(s);  // never throws; s.loadStatus reports a recovered or reset file
    settingsLoaded_ = true;
}

bool App::init(void* hwnd, float dpiScale, bool fontHasCjk) {
    hwnd_ = hwnd;
    dpi_ = dpiScale;
    cjk_ = fontHasCjk;
    loadSettingsOnce();
    {
        static const char* kLoadStatus[] = {"ok", "missing", "restored_from_backup", "reset_corrupt"};
        const int st = (int)s.loadStatus;
        logf(LogLevel::Info, "settings", "load status=%s quarantined=%d configVersion=%d", (st >= 0 && st < 4) ? kLoadStatus[st] : "?",
             s.quarantinedPath.empty() ? 0 : 1, s.configVersion);
    }
    // Diagnostics recordings contain the user's raw voice: do not keep them forever.
    if (s.diagAutoClean) cleanDiagnostics(configDirectory(), 30.0 * 86400.0);
    if (!cjk_) s.language = "en";
    gZh = s.language == "zh";
    autostart_ = autostartEnabled();
    setupStyle();

    std::string err;
    if (!audio.initContext(err)) audioError_ = err;
    migrateSettings();
    chooseDefaultDevices(false);
    audio.setPttEnabled(s.pttEnabled);
    audio.soundboard().setMasterVolume(s.soundsVolume);
    loadSounds();
    restartAudio();
    logf(LogLevel::Info, "audio", "devices capture=%zu playback=%zu selected_in='%s' selected_out='%s' active_in='%s' active_out='%s'",
         audio.captureDevices().size(), audio.playbackDevices().size(), s.inputDevice.c_str(), s.outputDevice.c_str(), audio.activeInput().c_str(),
         audio.activeOutput().c_str());
    // A dump from the last run that the user has not acknowledged: say so once; keep the newest three.
    const std::string crashDir = joinPath(configDirectory(), "crashes");
    const std::string newest = newestCrashDump(crashDir.c_str());
    if (!newest.empty()) {
        const size_t k = newest.find_last_of("\\/");
        const std::string name = k == std::string::npos ? newest : newest.substr(k + 1);
        if (name != s.lastCrashAck) {
            crashNotice_ = name;
            logf(LogLevel::Warn, "app", "unacknowledged crash dump: %s", name.c_str());
        }
    }
    cleanCrashDumps(crashDir.c_str(), 3);
    aiInit();
    hk.setBindings(s);
    hk.start(hwnd_, &audio);
    chain_.start();  // who is listening to the changed voice
    wizard_ = !s.firstRunDone;
    return true;
}

bool App::shutdown(bool save) {
    // (the exit line is written once, by the destructor)
    if (save && !saveNow()) return false;  // the app stays open: main_win asks to retry
    chain_.stop();
    hk.stop();
    aiShutdown();
    previewShutdown();  // the render thread must be gone before the engine is stopped
    audio.stop();
    return true;
}

#ifdef QS_UI_PREVIEW
void App::initPreview(float dpiScale, bool fontHasCjk) {
    dpi_ = dpiScale;
    cjk_ = fontHasCjk;
    loadSettingsOnce();
    if (!cjk_) s.language = "en";
    gZh = s.language == "zh";
    setupStyle();
    aiInit();
    wizard_ = false;
}
#endif

void App::setupStyle() {
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsDark(&st);
    st.WindowRounding = 0.0f;
    st.ChildRounding = 8.0f;
    st.FrameRounding = 6.0f;
    st.PopupRounding = 8.0f;
    st.GrabRounding = 6.0f;
    st.TabRounding = 6.0f;
    st.ScrollbarRounding = 8.0f;
    st.FramePadding = ImVec2(10, 6);
    st.ItemSpacing = ImVec2(10, 8);
    st.WindowPadding = ImVec2(14, 12);
    st.GrabMinSize = 12.0f;
    st.WindowBorderSize = 0.0f;
    st.ChildBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = ImVec4(0.92f, 0.92f, 0.95f, 1.0f);
    c[ImGuiCol_TextDisabled] = kDim;
    c[ImGuiCol_WindowBg] = ImVec4(0.078f, 0.082f, 0.098f, 1.0f);
    c[ImGuiCol_ChildBg] = ImVec4(0.106f, 0.110f, 0.133f, 1.0f);
    c[ImGuiCol_PopupBg] = ImVec4(0.110f, 0.114f, 0.140f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(0.20f, 0.21f, 0.26f, 1.0f);
    c[ImGuiCol_FrameBg] = ImVec4(0.150f, 0.157f, 0.196f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.190f, 0.196f, 0.243f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.220f, 0.200f, 0.300f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.170f, 0.176f, 0.220f, 1.0f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.240f, 0.220f, 0.330f, 1.0f);
    c[ImGuiCol_ButtonActive] = ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.85f);
    c[ImGuiCol_Header] = ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.30f);
    c[ImGuiCol_HeaderHovered] = ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.22f);
    c[ImGuiCol_HeaderActive] = ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.45f);
    c[ImGuiCol_SliderGrab] = kAccent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.66f, 0.52f, 1.0f, 1.0f);
    c[ImGuiCol_CheckMark] = ImVec4(0.70f, 0.58f, 1.0f, 1.0f);
    c[ImGuiCol_Tab] = ImVec4(0.130f, 0.135f, 0.165f, 1.0f);
    c[ImGuiCol_TabHovered] = ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.40f);
    c[ImGuiCol_TabSelected] = ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.55f);
    c[ImGuiCol_Separator] = ImVec4(0.22f, 0.23f, 0.28f, 1.0f);
    c[ImGuiCol_PlotHistogram] = kAccent;
    c[ImGuiCol_TitleBgActive] = ImVec4(0.12f, 0.12f, 0.15f, 1.0f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.55f);
    st.ScaleAllSizes(dpi_);
    st.FontSizeBase = 17.0f;
    st.FontScaleDpi = dpi_;
}

// ============================================================================ logic

std::vector<const Preset*> App::presetList() const {
    std::vector<const Preset*> v;
    for (const auto& p : builtinPresets()) v.push_back(&p);
    for (const auto& p : s.userPresets) v.push_back(&p);
    return v;
}

const Preset* App::findPreset(const std::string& id) const {
    if (const Preset* p = findBuiltinPreset(id)) return p;
    for (const auto& p : s.userPresets)
        if (p.id == id) return &p;
    return nullptr;
}

void App::selectPreset(const std::string& id, bool withToast) {
    const Preset* p = findPreset(id);
    if (!p) return;
    s.presetId = id;
    if (id != "original") s.lastVoicePreset = id;
    const bool denoiseBefore = s.params.denoise;
    applyPresetKeepingEnvironment(s.params, p->params);
    s.params.denoise = denoiseBefore;
    pushParams();
    previewParamsChanged();  // re-render the preview recording with the new voice
    if (withToast) toast(presetName(*p));
}

void App::stepPreset(int dir) {
    const auto list = presetList();
    if (list.empty()) return;
    int idx = 0;
    for (size_t i = 0; i < list.size(); ++i)
        if (list[i]->id == s.presetId) idx = (int)i;
    idx = (idx + dir + (int)list.size()) % (int)list.size();
    selectPreset(list[(size_t)idx]->id, true);
}

void App::setVoiceOn(bool on) {
    // "On" with the 原声 preset would change nothing and look broken: go back to the last real voice.
    if (on && s.presetId == "original") {
        const std::string id = findPreset(s.lastVoicePreset) && s.lastVoicePreset != "original" ? s.lastVoicePreset : std::string("m2f_natural");
        selectPreset(id);
        s.params.voiceOn = true;
        pushParams();
        if (const Preset* p = findPreset(id)) toast(fmt(TR("变声：开（%s）", "Voice changer: ON (%s)"), presetName(*p).c_str()));
        return;
    }
    s.params.voiceOn = on;
    pushParams();
    toast(on ? TR("变声：开", "Voice changer: ON") : TR("变声：关（原声）", "Voice changer: OFF"));
}

void App::pushParams() {
    audio.setParams(s.params);
    previewParamsChanged();  // the preview must sound like what the live engine now does
    markDirty();
}

void App::markDirty() { dirtyAt_ = now_ + 1.0; }

bool App::saveNow() {
    if (saveSettings(s)) {
        saveError_.clear();
        dirtyAt_ = -1.0;
        return true;
    }
    dirtyAt_ = -1.0;
    saveError_ = fmt(TR("⚠ 设置保存失败：%s。本次修改仍在内存中，重启前请检查配置文件夹权限和磁盘空间，然后重试。",
                         "⚠ Could not save settings: %s. Changes remain in memory; check folder permissions and disk space, then retry before restarting."),
                     settingsPath().c_str());
    return false;
}

void App::chooseDefaultDevices(bool force) {
    audio.refreshDevices();
    auto existsIn = [](const std::vector<AudioDeviceInfo>& v, const std::string& n) {
        for (const auto& d : v) if (d.name == n) return true;
        return false;
    };
    // "" means "follow the Windows default device", so plugging in headphones just works.
    if (force) {
        s.inputDevice.clear();
        s.monitorDevice.clear();
    }
    if (!s.inputDevice.empty() && !existsIn(audio.captureDevices(), s.inputDevice)) {
        deviceNotice_ = fmt(TR("找不到之前的麦克风「%s」，已改为跟随系统默认。", "Saved microphone \"%s\" not found; following the system default."), s.inputDevice.c_str());
        s.inputDevice.clear();
    }
    const std::string cable = audio.firstVirtualCable();
    if (force || s.outputDevice.empty() || !existsIn(audio.playbackDevices(), s.outputDevice)) s.outputDevice = cable;
    if (!s.monitorDevice.empty() && !existsIn(audio.playbackDevices(), s.monitorDevice)) s.monitorDevice.clear();
}

void App::migrateSettings() {
    if (s.configVersion >= kConfigVersion) return;
    // v1.0.0 froze the default devices by name on first start, so the monitor kept playing on
    // the loudspeakers after Windows switched to headphones. Follow the default instead.
    s.monitorDevice.clear();
    if (!s.inputDevice.empty() && s.inputDevice == audio.defaultCaptureName()) s.inputDevice.clear();
    // v1.0.0 measured the speaking pitch with a plain median; octave errors (laptop mics) and the
    // monitor leaking from speakers could push it up. A top of range ~2x the median gives it away.
    if (s.userF0 > 0.0f && (s.userF0High > 1.6f * s.userF0 || (s.userF0Low > 0.0f && s.userF0Low < 0.6f * s.userF0))) {
        s.userF0 = s.userF0Low = s.userF0High = 0.0f;
        calibNotice_ = true;
    }
    s.configVersion = kConfigVersion;
    markDirty();
}

const AudioDeviceInfo* App::playbackInfo(const std::string& name) const {
    for (const auto& d : audio.playbackDevices()) if (d.name == name) return &d;
    return nullptr;
}

std::string App::monitorDeviceShown() const {
    if (audio.running() && s.monitorOn && !audio.activeMonitor().empty()) return audio.activeMonitor();
    return s.monitorDevice.empty() ? audio.defaultPlaybackName() : s.monitorDevice;
}

void App::restartAudio() {
    AudioConfig c;
    c.input = s.inputDevice;
    c.output = s.outputDevice;
    c.monitor = s.monitorDevice;
    // An empty output means no virtual cable was found (the output list has no "follow default"
    // entry): then nothing may go to the loudspeakers, only the monitor can preview the voice.
    c.mainOutputEnabled = !s.outputDevice.empty();
    c.monitorOn = s.monitorOn;
    c.monitorVolume = s.monitorVolume;
    c.lowLatency = s.lowLatency;
    c.denoise = s.params.denoise;
    audio.setParams(s.params);
    previewParamsChanged();  // low latency / denoise may have changed with the restart
    audio.setUserF0(s.userF0);
    audio.setPttEnabled(s.pttEnabled);
    std::string err;
    if (!audio.start(c, err)) {
        if (err == "input") audioError_ = TR("无法打开麦克风（可能被其他程序独占，或被 Windows 隐私设置禁止）。", "Cannot open the microphone (in exclusive use by another app, or blocked by Windows privacy settings).");
        else if (err.rfind("output", 0) == 0) audioError_ = TR("无法打开输出设备。", "Cannot open the output device.");
        else audioError_ = TR("音频启动失败：", "Audio failed to start: ") + err;
        logf(LogLevel::Error, "audio", "start failed: %s", err.c_str());
    } else {
        audioError_.clear();
        logf(LogLevel::Info, "audio", "start ok backend=%s in='%s' out='%s' monitor='%s'", audio.backendName().c_str(), audio.activeInput().c_str(),
             audio.activeOutput().c_str(), audio.activeMonitor().c_str());
        logLines(LogLevel::Info, "audio", "format: ", audio.formatReport());  // negotiated formats, one line each
    }
}

void App::loadSounds() {
    for (int i = 0; i < Soundboard::kSlots; ++i) {
        auto& sl = s.sounds[(size_t)i];
        audio.soundboard().setVolume(i, sl.volume);
        if (!sl.path.empty()) {
            std::string e;
            audio.soundboard().load(i, sl.path, e);
        }
    }
}

void App::toast(const std::string& msg) {
    toast_ = msg;
    toastUntil_ = now_ + 1.8;
}

bool App::outputIsVirtualCable() const {
    for (const auto& d : audio.playbackDevices())
        if (d.name == s.outputDevice) return d.virtualCable;
    return false;
}

float App::effectiveSemitones() const {
    const VoiceParams& p = s.params;
    if (p.pitchAdaptive && p.targetF0 > 0 && s.userF0 > 0) return std::max(-24.0f, std::min(24.0f, 12.0f * std::log2(p.targetF0 / s.userF0)));
    return p.pitch;
}

void App::startCalibration() {
    if (!audio.running()) {
        toast(TR("音频未运行，先在「设备」页检查麦克风", "Audio is not running - check the microphone on the Devices page"));
        return;
    }
    calibGen_ = audio.startCalibration(6.0f);
    calibPopup_ = true;
    calibDone_ = false;
}

void App::applyCalibration(const CalibrationResult& r) {
    calibNotice_ = false;
    s.userF0 = r.medianF0;
    s.userF0Low = r.p10;
    s.userF0High = r.p90;
    audio.setUserF0(s.userF0);
    previewParamsChanged();  // the adaptive pitch follows the measured voice
    markDirty();
}

void App::onHotkey(int code) {
    if (code >= 200) return;  // soundboard: already played by the hotkey thread
    if (code >= 100) {
        const int i = code - 100;
        if (i < kFavorites && !s.favorites[(size_t)i].empty()) selectPreset(s.favorites[(size_t)i], true);
        return;
    }
    switch ((HkAction)code) {
        case HkAction::ToggleVoice:
            setVoiceOn(!s.params.voiceOn);
            break;
        case HkAction::ToggleMute:
            audio.setMuted(!audio.muted());
            toast(audio.muted() ? TR("已静音", "Muted") : TR("取消静音", "Unmuted"));
            break;
        case HkAction::NextPreset: stepPreset(+1); break;
        case HkAction::PrevPreset: stepPreset(-1); break;
        case HkAction::StopSounds: audio.soundboard().stopAll(); break;
        case HkAction::ToggleMonitor:
            s.monitorOn = !s.monitorOn;
            restartAudio();
            markDirty();
            toast(s.monitorOn ? TR("监听：开", "Monitor: ON") : TR("监听：关", "Monitor: OFF"));
            break;
        default: break;
    }
}

void App::onTrayCommand(int cmd) {
    if (cmd == kTrayToggleVoice) onHotkey((int)HkAction::ToggleVoice);
    else if (cmd == kTrayToggleMute) onHotkey((int)HkAction::ToggleMute);
}

void App::onResize(int w, int h) {
    if (w > 200 && h > 200) {
        s.windowW = (int)(w / dpi_);
        s.windowH = (int)(h / dpi_);
        markDirty();
    }
}

void App::onDpiChanged(float newDpi) {
    if (newDpi <= 0.25f || std::fabs(newDpi - dpi_) < 0.01f) return;
    dpi_ = newDpi;
    ImGui::GetStyle() = ImGuiStyle();
    setupStyle();
}

void App::tick(double now) {
    now_ = now;
    if (dirtyAt_ > 0 && now_ > dirtyAt_ && !saveNow()) logf(LogLevel::Error, "settings", "save failed: %s", settingsPath().c_str());
    aiTick();
    chainTick(now);
    if (audio.consumeDeviceLost()) {
        deviceNotice_ = TR("音频设备断开或被占用，正在重新连接…", "An audio device disappeared; reconnecting...");
        restartAt_ = now_ + 1.0;
    }
    if (audio.consumeRerouted()) {
        // Windows switched the default device (e.g. headphones plugged in). Never let the
        // monitor follow it into the virtual cable.
        audio.refreshDevices();
        if (s.monitorOn && audio.monitorFollowsDefault() && audio.defaultPlaybackIsVirtual()) restartAt_ = now_ + 0.3;
    }
    // Device self-healing (v1.5.0): consumeDeviceLost() only fires when a stream stops by itself.
    // A device that is gone from the list while its stream keeps "running" would stay silent
    // forever, so the devices we actually opened are compared with the list every 2 seconds.
    if (audio.running() && restartAt_ < 0 && now_ - deviceCheckedAt_ >= 2.0) {
        deviceCheckedAt_ = now_;
        audio.refreshDevices();
        bool missing = !devicePresent(audio.activeInput(), audio.captureDevices());
        if (audio.mainOutputOpen()) missing = missing || !devicePresent(audio.activeOutput(), audio.playbackDevices());
        if (!audio.activeMonitor().empty()) missing = missing || !devicePresent(audio.activeMonitor(), audio.playbackDevices());
        if (!missing) {
            deviceMissing_ = 0;
        } else if (++deviceMissing_ >= 2) {
            // Two checks in a row: one miss can be a device that is still starting up.
            deviceMissing_ = 0;
            deviceNotice_ = TR("音频设备断开或被占用，正在重新连接…", "An audio device disappeared; reconnecting...");
            restartAt_ = now_ + 1.0;
            logf(LogLevel::Warn, "audio", "device health: an open device left the list (in='%s' out='%s' monitor='%s')",
                 audio.activeInput().c_str(), audio.activeOutput().c_str(), audio.activeMonitor().c_str());
        }
    }
    {
        DiagCapture cap;
        if (audio.takeDiagnostics(cap)) {
            std::string hdr = fmt("QianSheng %s diagnostics\nbackend: %s\n", kAppVersion, audio.backendName().c_str());
            hdr += audio.formatReport();
            hdr += fmt("settings: input='%s' output='%s' monitor='%s' monitorOn=%d lowLatency=%d preset=%s voiceOn=%d userF0=%.1f (%.1f-%.1f)\n",
                       s.inputDevice.c_str(), s.outputDevice.c_str(), s.monitorDevice.c_str(), (int)s.monitorOn, (int)s.lowLatency,
                       s.presetId.c_str(), (int)s.params.voiceOn, s.userF0, s.userF0Low, s.userF0High);
            hdr += fmt("params: pitch=%.2f adaptive=%d target=%.0f formant=%.3f expr=%.2f gate=%d thr=%.0f denoise=%d inGain=%.1f effective=%.2f st\n",
                       s.params.pitch, (int)s.params.pitchAdaptive, s.params.targetF0, s.params.formant, s.params.expressiveness, (int)s.params.gate,
                       s.params.gateThresholdDb, (int)s.params.denoise, s.params.inputGainDb, effectiveSemitones());
            hdr += "devices:\n";
            for (const auto& d : audio.captureDevices()) hdr += fmt("  in : %s%s\n", d.name.c_str(), d.isDefault ? "  [default]" : "");
            for (const auto& d : audio.playbackDevices()) hdr += fmt("  out: %s%s\n", d.name.c_str(), d.isDefault ? "  [default]" : "");
            diag_ = saveDiagnostics(cap, configDirectory(), hdr, gZh);
            diagShown_ = true;
        }
    }
    if (restartAt_ > 0 && now_ > restartAt_) {
        restartAt_ = -1.0;
        chooseDefaultDevices(false);
        restartAudio();
    }
    // The restart above can fail (the device is still gone): try again after 1 s, 3 s and 8 s,
    // then give up instead of hammering the device layer. A run of 30 s proves it is over.
    if (audio.running()) {
        if (runningSince_ < 0) runningSince_ = now_;
        else if (now_ - runningSince_ >= 30.0) restartAttempts_ = 0;
    } else {
        runningSince_ = -1.0;
        // A restart that is already scheduled (device lost) keeps its slot; only a failed one retries.
        if (restartAt_ < 0 && restartAttempts_ < kMaxRestartAttempts) {
            const double delay = restartBackoff(restartAttempts_++);
            restartAt_ = now_ + delay;
            logf(LogLevel::Warn, "audio", "not running: restart attempt %d of %d in %.0f s", restartAttempts_, kMaxRestartAttempts, delay);
        }
    }
    previewTick(now_);
    if (calibPopup_ && !calibDone_ && !audio.calibrationPending(calibGen_)) {
        // only ever the result of the request this popup made (failed/cancelled = invalid)
        lastCal_ = CalibrationResult{};
        audio.calibrationResult(calibGen_, lastCal_);
        calibDone_ = true;
        if (lastCal_.valid) applyCalibration(lastCal_);
    }
    // The audio callback only bumps atomics (no IO, no locks): write the increments here, ten
    // seconds apart, so a choppy voice leaves a trace in the log.
    if (now_ - statsCheckedAt_ >= 10.0) {
        statsCheckedAt_ = now_;
        const MeterSnapshot m = audio.meters();
        if (m.underruns > statsUnderruns_)
            logf(LogLevel::Info, "audio", "stats underruns +%u total=%u cpu=%.1f%% latency=%.0fms jitter=%.0fms", m.underruns - statsUnderruns_,
                 m.underruns, m.cpu * 100.0f, m.latencyMs, m.jitterMs);
        statsUnderruns_ = m.underruns;
    }
    if (deviceNotice_ != deviceNoticeLogged_) {
        deviceNoticeLogged_ = deviceNotice_;
        if (!deviceNotice_.empty()) logf(LogLevel::Warn, "audio", "device notice: %s", deviceNotice_.c_str());
    }
    // hotkey capture results
    if (capTarget_) {
        Hotkey h;
        const int st = hk.pollCapture(h);
        if (st == 1) *capTarget_ = h;
        if (st == 3) *capTarget_ = Hotkey{};
        if (st != 0) {
            capTarget_ = nullptr;
            hk.setBindings(s);
            markDirty();
        }
    }
}

bool App::wantsFastRedraw() const {
    return capTarget_ != nullptr || calibPopup_ || now_ < toastUntil_ || audio.diagnosticsRunning() || pvState_ != PvState::Idle;
}

// ============================================================================ widgets

void App::helpMarker(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

bool App::sliderRow(const char* id, const char* label, float* v, float lo, float hi, const char* format, float def, const char* tip, bool logScale) {
    const float labelW = 128.0f * dpi_;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (tip && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("%s", tip);
    ImGui::SameLine(labelW);
    ImGui::SetNextItemWidth(-FLT_MIN);
    bool changed = ImGui::SliderFloat(id, v, lo, hi, format, logScale ? ImGuiSliderFlags_Logarithmic : 0);
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) { *v = def; changed = true; }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("%s%s", tip ? tip : "", tip ? TR("\n\n右键：恢复默认；Ctrl+单击：输入数值", "\n\nRight-click: reset. Ctrl+click: type a value") : TR("右键：恢复默认；Ctrl+单击：输入数值", "Right-click: reset. Ctrl+click: type a value"));
    return changed;
}

bool App::checkRow(const char* id, const char* label, bool* v, const char* tip) {
    ImGui::PushID(id);
    const bool c = ImGui::Checkbox(label, v);
    if (tip) helpMarker(tip);
    ImGui::PopID();
    return c;
}

bool App::effectHeader(const char* id, const char* label, bool* on, bool* changedOut) {
    ImGui::PushID(id);
    const bool changed = ImGui::Checkbox("##on", on);
    if (changedOut && changed) *changedOut = true;
    ImGui::SameLine();
    if (!*on) ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    const bool open = ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_NoTreePushOnOpen);
    if (!*on) ImGui::PopStyleColor();
    ImGui::PopID();
    if (open) ImGui::Indent(28.0f * dpi_);
    return open;
}

void App::card(const char* id, float height, bool warn) {
    if (warn) ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(kWarn.x, kWarn.y, kWarn.z, 0.7f));
    ImGui::BeginChild(id, ImVec2(0, height), ImGuiChildFlags_Borders | (height <= 0 ? ImGuiChildFlags_AutoResizeY : 0));
    if (warn) ImGui::PopStyleColor();
}
void App::endCard() { ImGui::EndChild(); }

void App::meterBar(const char* id, float db, float width, float height, float markerDb) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(width, height));
    const ImVec2 p1(p0.x + width, p0.y + height);
    dl->AddRectFilled(p0, p1, col(ImVec4(0.14f, 0.15f, 0.19f, 1)), 3.0f);
    const float t = std::max(0.0f, std::min(1.0f, (db + 60.0f) / 60.0f));
    const ImVec4 c = db > -3.0f ? kErr : (db > -12.0f ? kWarn : kOk);
    if (t > 0.0f) dl->AddRectFilled(p0, ImVec2(p0.x + width * t, p1.y), col(c, 0.9f), 3.0f);
    if (markerDb > -100.0f) {
        const float m = std::max(0.0f, std::min(1.0f, (markerDb + 60.0f) / 60.0f));
        dl->AddLine(ImVec2(p0.x + width * m, p0.y - 2), ImVec2(p0.x + width * m, p1.y + 2), col(ImVec4(1, 1, 1, 1)), 2.0f);
    }
}

void App::pitchGraph(float height) {
    static float in[512], out[512];
    const int n = audio.pitchHistory(in, out, 400);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::InvisibleButton("##pitchgraph", ImVec2(w, height));
    const ImVec2 p1(p0.x + w, p0.y + height);
    dl->AddRectFilled(p0, p1, col(ImVec4(0.09f, 0.095f, 0.115f, 1)), 6.0f);
    dl->PushClipRect(p0, p1, true);
    const float lmin = std::log2(55.0f), lmax = std::log2(700.0f);
    auto yOf = [&](float hz) { return p1.y - (std::log2(hz) - lmin) / (lmax - lmin) * height; };
    // typical speaking ranges (adult)
    dl->AddRectFilled(ImVec2(p0.x, yOf(155)), ImVec2(p1.x, yOf(85)), col(ImVec4(0.30f, 0.55f, 1.0f, 1.0f), 0.10f));
    dl->AddRectFilled(ImVec2(p0.x, yOf(255)), ImVec2(p1.x, yOf(165)), col(ImVec4(1.0f, 0.40f, 0.70f, 1.0f), 0.10f));
    dl->AddText(ImVec2(p0.x + 6, yOf(155) + 1), col(ImVec4(0.45f, 0.65f, 1.0f, 1.0f), 0.8f), TR("常见男声", "typical male"));
    dl->AddText(ImVec2(p0.x + 6, yOf(255) + 1), col(ImVec4(1.0f, 0.55f, 0.78f, 1.0f), 0.8f), TR("常见女声", "typical female"));
    for (float g : {100.0f, 200.0f, 400.0f}) {
        dl->AddLine(ImVec2(p0.x, yOf(g)), ImVec2(p1.x, yOf(g)), col(ImVec4(1, 1, 1, 1), 0.06f));
        char b[16];
        std::snprintf(b, sizeof b, "%d Hz", (int)g);
        dl->AddText(ImVec2(p1.x - 52 * dpi_, yOf(g) - ImGui::GetFontSize()), col(kDim, 0.7f), b);
    }
    if (n > 1) {
        const float dx = w / 400.0f;
        const float x0 = p1.x - dx * (float)n;
        for (int i = 1; i < n; ++i) {
            if (in[i] > 0 && in[i - 1] > 0)
                dl->AddLine(ImVec2(x0 + dx * (i - 1), yOf(in[i - 1])), ImVec2(x0 + dx * i, yOf(in[i])), col(ImVec4(0.75f, 0.75f, 0.80f, 1)), 1.5f * dpi_);
            if (out[i] > 0 && out[i - 1] > 0)
                dl->AddLine(ImVec2(x0 + dx * (i - 1), yOf(out[i - 1])), ImVec2(x0 + dx * i, yOf(out[i])), col(kAccent2), 2.5f * dpi_);
        }
    }
    // legend
    const float lx = p0.x + w * 0.5f;
    dl->AddLine(ImVec2(lx, p0.y + 12 * dpi_), ImVec2(lx + 18 * dpi_, p0.y + 12 * dpi_), col(ImVec4(0.75f, 0.75f, 0.8f, 1)), 2.0f);
    dl->AddText(ImVec2(lx + 22 * dpi_, p0.y + 4 * dpi_), col(kDim), TR("你的原声", "your voice"));
    dl->AddLine(ImVec2(lx + 110 * dpi_, p0.y + 12 * dpi_), ImVec2(lx + 128 * dpi_, p0.y + 12 * dpi_), col(kAccent2), 3.0f);
    dl->AddText(ImVec2(lx + 132 * dpi_, p0.y + 4 * dpi_), col(kDim), TR("变声后", "changed"));
    dl->PopClipRect();
}

bool App::hotkeyButton(const char* id, Hotkey* h) {
    ImGui::PushID(id);
    const bool waiting = capTarget_ == h;
    std::string label = waiting ? TR("请按下按键…（Esc 取消，退格清除）", "Press a key... (Esc cancel, Backspace clear)")
                                : (h->valid() ? HotkeyManager::keyName(*h) : TR("未设置", "Not set"));
    if (waiting) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.6f));
    bool clicked = ImGui::Button((label + "##b").c_str(), ImVec2(260 * dpi_, 0));
    if (waiting) ImGui::PopStyleColor();
    if (clicked && !waiting) {
        capTarget_ = h;
        hk.beginCapture();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("x")) {
        *h = Hotkey{};
        if (waiting) { hk.cancelCapture(); capTarget_ = nullptr; }
        hk.setBindings(s);
        markDirty();
    }
    ImGui::SetItemTooltip("%s", TR("清除", "Clear"));
    ImGui::PopID();
    return clicked;
}

bool App::deviceCombo(const char* id, std::string* value, bool capture, bool allowDefault) {
    const auto& list = capture ? audio.captureDevices() : audio.playbackDevices();
    bool changed = false;
    const std::string cur = capture ? audio.defaultCaptureName() : audio.defaultPlaybackName();
    const std::string follow = fmt(TR("跟随系统默认（当前：%s）", "Follow the system default (now: %s)"), cur.empty() ? "?" : cur.c_str());
    std::string preview = value->empty() ? follow : *value;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo(id, preview.c_str())) {
        if (allowDefault && ImGui::Selectable(follow.c_str(), value->empty())) { value->clear(); changed = true; }
        for (const auto& d : list) {
            std::string label = d.name;
            if (d.isDefault) label += TR("  [默认]", "  [default]");
            if (d.virtualCable) label += TR("  [虚拟声卡 ✓]", "  [virtual cable ✓]");
            if (d.loopbackRisk) label += TR("  [⚠ 会形成回路]", "  [⚠ feedback loop]");
            if (d.handsFree) label += TR("  [⚠ 蓝牙免提，音质差]", "  [⚠ Bluetooth hands-free]");
            if (ImGui::Selectable(label.c_str(), *value == d.name)) { *value = d.name; changed = true; }
        }
        ImGui::EndCombo();
    }
    return changed;
}

// ============================================================================ frame

void App::frame() {
    const ImGuiIO& io = ImGui::GetIO();
    const MeterSnapshot m = audio.meters();
    const float fall = 30.0f * io.DeltaTime;
    meterIn_ = std::max(m.inDb, meterIn_ - fall);
    meterOut_ = std::max(m.outDb, meterOut_ - fall);

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings);

    drawTopBar();
    drawConfigNotice();
    drawBanners();
    drawChainBar();

    const float statusH = ImGui::GetFrameHeightWithSpacing() + 8 * dpi_;
    const float leftW = 270.0f * dpi_;
    ImGui::BeginChild("##left", ImVec2(leftW, -statusH), ImGuiChildFlags_Borders);
    drawPresetPanel();
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##right", ImVec2(0, -statusH), ImGuiChildFlags_None);
    if (ImGui::BeginTabBar("##tabs")) {
        static const char* const kTabNames[kTabCount][2] = {{"声音", "Voice"},    {"AI 声线", "AI voice"}, {"效果", "Effects"}, {"降噪", "Noise"},
                                                            {"音效板", "Soundboard"}, {"设备", "Devices"},  {"热键", "Hotkeys"}, {"设置", "Settings"}};
        for (int i = 0; i < kTabCount; ++i) {
            char label[64];
            std::snprintf(label, sizeof label, "%s###tab%d", TR(kTabNames[i][0], kTabNames[i][1]), i);
            const ImGuiTabItemFlags tf = requestTab_ == i ? ImGuiTabItemFlags_SetSelected : 0;
            if (!ImGui::BeginTabItem(label, nullptr, tf)) continue;
            tab_ = i;
            ImGui::BeginChild("##tabcontent", ImVec2(0, 0), ImGuiChildFlags_None);
            switch (i) {
                case kTabVoice: drawVoiceTab(); break;
                case kTabAi: drawAiTab(); break;
                case kTabEffects: drawEffectsTab(); break;
                case kTabNoise: drawNoiseTab(); break;
                case kTabSound: drawSoundTab(); break;
                case kTabDevices: drawDeviceTab(); break;
                case kTabHotkeys: drawHotkeyTab(); break;
                default: drawSettingsTab(); break;
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
        requestTab_ = -1;
    }
    ImGui::EndChild();
    drawStatusBar();

    drawWizard();
    drawCalibrationPopup();
    drawToast();
    ImGui::End();
}

void App::drawTopBar() {
    const MeterSnapshot m = audio.meters();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.45f);
    ImGui::TextColored(kAccent, "%s", TR("千声", "QianSheng"));
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", TR("实时变声器", "real-time voice changer"));

    // big voice on/off switch
    ImGui::SameLine(330 * dpi_);
    const bool on = s.params.voiceOn;
    ImGui::PushStyleColor(ImGuiCol_Button, on ? ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.85f) : ImVec4(0.25f, 0.26f, 0.30f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on ? ImVec4(0.62f, 0.45f, 1.0f, 1) : ImVec4(0.32f, 0.33f, 0.38f, 1));
    if (ImGui::Button(on ? TR("● 变声已开启", "● Voice changer ON") : TR("○ 变声已关闭（原声）", "○ OFF (original voice)"), ImVec2(200 * dpi_, 0))) setVoiceOn(!on);
    ImGui::PopStyleColor(2);
    ImGui::SetItemTooltip("%s %s", TR("快捷键：", "Hotkey:"), HotkeyManager::keyName(s.hotkeys[(int)HkAction::ToggleVoice]).c_str());

    ImGui::SameLine();
    const bool mu = audio.muted();
    if (mu) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kErr.x, kErr.y, kErr.z, 0.8f));
    if (ImGui::Button(mu ? TR("已静音", "Muted") : TR("静音", "Mute"), ImVec2(90 * dpi_, 0))) audio.setMuted(!mu);
    if (mu) ImGui::PopStyleColor();
    ImGui::SetItemTooltip("%s %s", TR("快捷键：", "Hotkey:"), HotkeyManager::keyName(s.hotkeys[(int)HkAction::ToggleMute]).c_str());

    ImGui::SameLine();
    bool mon = s.monitorOn;
    if (ImGui::Checkbox(TR("监听", "Monitor"), &mon)) {
        s.monitorOn = mon;
        restartAudio();
        markDirty();
    }
    ImGui::SetItemTooltip("%s\n%s %s", TR("在耳机里听到变声后的自己（请戴耳机，外放会啸叫）", "Hear yourself in headphones (use headphones to avoid feedback)"),
                          TR("监听设备：", "Monitor device:"), monitorDeviceShown().c_str());

    drawPreviewButton();  // Preview / Stop, next to the monitor switch

    if (s.pttEnabled) {
        ImGui::SameLine();
        ImGui::TextColored(m.outputOpen ? kOk : kDim, "%s", m.outputOpen ? TR("● 说话中", "● talking") : TR("按键说话", "push-to-talk"));
    }

    // input / output meters on the right
    const float mw = 150 * dpi_, mh = 8 * dpi_;
    ImGui::SameLine(ImGui::GetWindowWidth() - mw - 70 * dpi_);
    ImGui::BeginGroup();
    ImGui::TextDisabled("%s", TR("输入", "In"));
    ImGui::SameLine(34 * dpi_);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 5 * dpi_);
    meterBar("##mtin", meterIn_, mw, mh, s.params.gate ? s.params.gateThresholdDb : -999.0f);
    ImGui::TextDisabled("%s", TR("输出", "Out"));
    ImGui::SameLine(34 * dpi_);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 5 * dpi_);
    meterBar("##mtout", meterOut_, mw, mh);
    ImGui::EndGroup();
    drawPreviewStatus();  // only while a preview is recording / rendering / playing
    ImGui::Separator();
}

void App::drawConfigNotice() {
    if (configNoticeDismissed_) return;
    const bool restored = s.loadStatus == ConfigLoadStatus::RestoredFromBackup;
    if (!restored && s.loadStatus != ConfigLoadStatus::ResetCorrupt) return;
    std::string text = restored ? TR("⚠ 设置文件 QianSheng.json 已损坏，已从上一次的备份恢复。", "⚠ QianSheng.json was damaged; your settings were restored from the last backup.")
                                : TR("⚠ 设置文件 QianSheng.json 已损坏且没有可用的备份，已恢复为默认设置（我的预设可能丢失）。", "⚠ QianSheng.json was damaged and no backup was usable; defaults are in use (your presets may be gone).");
    if (!s.quarantinedPath.empty()) text += fmt(TR(" 原文件已改名保留为：%s", " The damaged file was kept as: %s"), s.quarantinedPath.c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::SmallButton(TR("知道了##cfg", "OK##cfg"))) configNoticeDismissed_ = true;
}

void App::drawBanners() {
    const MeterSnapshot m = audio.meters();
    auto banner = [&](const ImVec4& c, const std::string& text) {
        ImGui::PushStyleColor(ImGuiCol_Text, c);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    };
    if (!saveError_.empty()) {
        banner(kErr, saveError_);
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("重试保存##save", "Retry save##save"))) saveNow();
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("打开配置文件夹##save", "Open settings folder##save"))) openFolder(configDirectory());
    }
    if (!audioError_.empty()) {
        banner(kErr, std::string("⚠ ") + audioError_);
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("重试", "Retry"))) { chooseDefaultDevices(false); restartAudio(); }
    }
    if (!crashNotice_.empty()) {
        banner(kWarn, TR("上次运行异常退出，已在本机保存崩溃转储（不会上传）。", "The last run ended unexpectedly. A crash dump was saved on this PC (never uploaded)."));
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("打开日志文件夹##crash", "Open logs folder##crash"))) {
            const std::string dir = logsFolder();
            if (!dir.empty()) openFolder(dir);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("知道了##crash", "OK##crash"))) {
            s.lastCrashAck = crashNotice_;
            crashNotice_.clear();
            markDirty();
        }
    }
    if (!deviceNotice_.empty()) {
        banner(kWarn, deviceNotice_);
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("知道了", "OK"))) deviceNotice_.clear();
    }
    if (calibNotice_) {
        banner(kWarn, TR("⚠ 新版改进了嗓音测量：上次的测量结果不可靠（范围异常，可能是外放回声或八度误判），已清除。请戴上耳机重新测一次（约 10 秒）。",
                         "⚠ The voice measurement was improved: your previous result looked unreliable and was cleared. Please measure again with headphones (~10 s)."));
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("现在测量", "Measure now"))) { calibNotice_ = false; startCalibration(); }
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("稍后##cal", "Later##cal"))) calibNotice_ = false;
    }
    if (m.running && audio.defaultPlaybackIsVirtual()) {
        banner(kWarn, TR("⚠ Windows 的默认播放设备被设成了虚拟声卡（CABLE Input）：电脑里所有声音都会进到虚拟麦克风里，你自己也听不到。请在 Windows 声音设置里把默认输出改回耳机或扬声器。",
                         "⚠ Windows' default playback device is the virtual cable (CABLE Input): all PC sound goes into the virtual microphone and you hear nothing. Set your headphones/speakers as the default output in Windows sound settings."));
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("打开声音设置", "Sound settings"))) openUrl("ms-settings:sound");
    }
    if (m.running && s.monitorOn && !monWarnDismissed_) {
        const std::string mon = monitorDeviceShown();
        const AudioDeviceInfo* mi = playbackInfo(mon);
        if (mi && mi->speakers) {
            banner(kWarn, fmt(TR("⚠ 监听正在从「%s」播放。如果声音是从电脑外放出来的，麦克风会把它录回去：既有回声，你也主要听到自己的原声，变声会显得很弱。请戴耳机，并把监听设备换成耳机。",
                                 "⚠ The monitor plays on \"%s\". If that is the PC's loudspeakers, the microphone picks it up again: echo, and mostly your own voice, so the effect sounds weak. Wear headphones and monitor on them."),
                              mon.c_str()));
            const std::string hp = audio.bestRealPlayback();
            const AudioDeviceInfo* hi = playbackInfo(hp);
            if (hi && hi->headphones && hp != mon) {
                ImGui::SameLine();
                if (ImGui::SmallButton(fmt(TR("改用「%s」", "Use \"%s\""), hp.c_str()).c_str())) {
                    s.monitorDevice = hp;
                    restartAudio();
                    markDirty();
                }
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("知道了##mon", "OK##mon"))) monWarnDismissed_ = true;
        }
    }
    if (m.running && m.silentSeconds > 3.0f) {
        if (now_ - micPrivacyCheckedAt_ >= 5.0) {
            micPrivacyCheckedAt_ = now_;
            micPrivacyBlocked_ = microphonePrivacyBlocked();
        }
        if (micPrivacyBlocked_)
            banner(kWarn, TR("⚠ 麦克风被 Windows 隐私设置禁止：设置 → 隐私和安全性 → 麦克风 → 打开“允许桌面应用访问你的麦克风”。",
                             "⚠ Microphone blocked by Windows privacy settings: Settings > Privacy & security > Microphone > allow desktop apps."));
        else
            banner(kWarn, TR("⚠ 麦克风一直是完全无声：请检查所选麦克风、静音开关，或 Windows 隐私设置中的麦克风权限。",
                             "⚠ The microphone delivers pure silence: check the selected device, its mute switch, or Windows microphone privacy settings."));
    }
    if (m.running && s.monitorOn && audio.monitorFailed()) {
        banner(kWarn, fmt(TR("⚠ 监听设备「%s」无法打开，现在听不到监听。请在「设备」页换一个监听设备，或点重试。",
                             "⚠ The monitor device \"%s\" could not be opened, so monitoring is silent. Pick another monitor device on the Devices page or retry."),
                          monitorDeviceShown().c_str()));
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("重试##mon", "Retry##mon"))) { chooseDefaultDevices(false); restartAudio(); }
    }
    if (m.running && s.outputDevice.empty()) {
        // no virtual cable: nothing goes to the loudspeakers (no echo/feedback), others hear nothing
        banner(kWarn, TR("⚠ 没有检测到虚拟声卡：变声后的声音现在不会送给任何软件，别人听不到。装好 VB-CABLE 之前，可以打开监听戴耳机试听。",
                         "⚠ No virtual cable found: the changed voice is not sent anywhere, so nobody else hears it. Until VB-CABLE is installed you can preview it in headphones."));
        if (!s.monitorOn) {
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("打开监听试听（请戴耳机）", "Preview in headphones"))) {
                s.monitorOn = true;
                restartAudio();
                markDirty();
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("怎么安装？", "How to install?"))) requestTab_ = kTabDevices;
    } else if (m.running && !outputIsVirtualCable()) {
        banner(kWarn, TR("⚠ 当前输出不是虚拟声卡：别人听不到变声。请安装 VB-CABLE 并在「设备」页把输出设为 CABLE Input。",
                         "⚠ Output is not a virtual cable, so others cannot hear the changed voice. Install VB-CABLE and select CABLE Input on the Devices page."));
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("怎么做？", "How?"))) requestTab_ = kTabDevices;
    }
    drawAiBanner();
}

// ============================================================================ preset panel

void App::drawPresetPanel() {
    const auto list = presetList();
    const char* cats[6][2] = {{"自然变声", "Natural voices"}, {"角色", "Characters"}, {"趣味", "Fun"},
                              {"场景", "Scenes"},          {"唱歌", "Singing"},    {"我的预设", "My presets"}};
    for (int c = 0; c < 6; ++c) {
        bool any = false;
        for (const Preset* p : list) if ((int)p->category == c) { any = true; break; }
        if (!any && c != 5) continue;
        ImGui::SeparatorText(TR(cats[c][0], cats[c][1]));
        if (!any) {
            ImGui::TextDisabled("%s", TR("调好参数后点“另存为”", "Tweak a voice, then \"Save as\""));
            continue;
        }
        for (const Preset* p : list) {
            if ((int)p->category != c) continue;
            const bool sel = p->id == s.presetId;
            ImGui::PushID(p->id.c_str());
            const std::string label = presetName(*p);
            int favSlot = -1;
            for (int f = 0; f < kFavorites; ++f)
                if (s.favorites[(size_t)f] == p->id && s.favoriteKeys[(size_t)f].valid()) favSlot = f;
            const float rightEdge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
            if (ImGui::Selectable(label.c_str(), sel, ImGuiSelectableFlags_AllowOverlap, ImVec2(0, ImGui::GetFrameHeight()))) selectPreset(p->id);
            if (favSlot >= 0) {
                const std::string key = HotkeyManager::keyName(s.favoriteKeys[(size_t)favSlot]);
                ImGui::SameLine(rightEdge - ImGui::CalcTextSize(key.c_str()).x - 4 * dpi_);
                ImGui::TextDisabled("%s", key.c_str());
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_DelayNormal)) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 22.0f);
                ImGui::TextUnformatted(presetDesc(*p).c_str());
                if (p->needsCalibration) ImGui::TextColored(kAccent2, "%s", TR("会根据你测量的音高自动计算升降调。", "Adapts to your measured speaking pitch."));
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            if (p->category == PresetCategory::User && ImGui::BeginPopupContextItem("##ctx")) {
                if (ImGui::MenuItem(TR("导出为文件…", "Export to file..."))) {
                    std::string path;
                    if (pickJsonFile(hwnd_, true, path)) writeFileAtomic(path, presetToJson(*p));
                }
                if (ImGui::MenuItem(TR("删除…", "Delete..."))) pendingDeleteId_ = p->id;  // confirmed below
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
    }
    ImGui::Spacing();
    if (ImGui::Button(TR("导入预设…", "Import preset..."), ImVec2(-FLT_MIN, 0))) {
        std::string path, text;
        Preset p;
        if (pickJsonFile(hwnd_, false, path)) {
            if (readFile(path, text) && presetFromJson(text, p)) {
                p.id = makeUniquePresetId(s.userPresets, p.id);
                s.userPresets.push_back(p);
                selectPreset(p.id);
                markDirty();
            } else {
                toast(TR("无法导入：不是有效的千声预设文件", "Import failed: not a valid QianSheng preset file"));
            }
        }
    }

    // delete confirmation for a user preset (requested from its context menu)
    if (!pendingDeleteId_.empty() && !ImGui::IsPopupOpen("##confirmdel")) ImGui::OpenPopup("##confirmdel");
    if (ImGui::BeginPopupModal("##confirmdel", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        const Preset* dp = findPreset(pendingDeleteId_);
        ImGui::TextUnformatted(fmt(TR("确定删除预设「%s」？此操作无法撤销。", "Delete the preset \"%s\"? This cannot be undone."),
                                   dp ? presetName(*dp).c_str() : "?").c_str());
        if (ImGui::Button(TR("删除", "Delete"))) {
            const std::string id = pendingDeleteId_;
            s.userPresets.erase(std::remove_if(s.userPresets.begin(), s.userPresets.end(), [&](const Preset& q) { return q.id == id; }), s.userPresets.end());
            if (s.presetId == id) s.presetId = "original";
            markDirty();
            pendingDeleteId_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("取消##del", "Cancel##del"))) {
            pendingDeleteId_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// ============================================================================ voice tab

void App::drawCalibrationCard() {
    const bool cal = s.userF0 > 0.0f;
    card("##calcard", 0, !cal);
    if (cal) {
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s %.0f Hz (%s)", TR("你的说话音高：", "Your speaking pitch:"), s.userF0, noteName(s.userF0).c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%s %.0f–%.0f Hz", TR("范围", "range"), s.userF0Low, s.userF0High);
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("重新测量", "Measure again"))) startCalibration();
    } else {
        ImGui::TextColored(kWarn, "%s", TR("还没测量你的声音", "Your voice has not been measured yet"));
        ImGui::TextWrapped("%s", TR("每个人的原声高低不同，固定升 8 个半音对低沉嗓音不够、对高嗓音又过头。花 10 秒读一段话，“男变女/女变男”等预设会自动算出最适合你的音高。",
                                    "Everyone's natural pitch differs, so a fixed shift is too little for deep voices and too much for high ones. Read a short text for ~10 s and the gender presets will compute the right shift for you."));
        if (ImGui::Button(TR("开始测量（约 10 秒）", "Measure now (~10 s)"))) startCalibration();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", TR("测量时会自动暂停监听", "the monitor pauses while measuring"));
    }
    endCard();
}

void App::drawVoiceTab() {
    VoiceParams& p = s.params;
    const Preset* cur = currentPreset();
    bool ch = false;

    // header
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    ImGui::TextUnformatted(cur ? presetName(*cur).c_str() : TR("自定义", "Custom"));
    ImGui::PopFont();
    if (cur && !voiceFieldsEqual(p, cur->params)) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kWarn, "%s", TR("● 已修改", "● modified"));
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("还原", "Revert"))) selectPreset(cur->id);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(TR("另存为我的预设…", "Save as my preset..."))) {
        std::snprintf(nameBuf_, sizeof nameBuf_, "%s", cur ? (presetName(*cur) + TR(" (我的)", " (mine)")).c_str() : "My voice");
        ImGui::OpenPopup("##savepreset");
    }
    if (ImGui::BeginPopup("##savepreset")) {
        ImGui::TextUnformatted(TR("预设名称", "Preset name"));
        ImGui::SetNextItemWidth(260 * dpi_);
        const bool enter = ImGui::InputText("##name", nameBuf_, sizeof nameBuf_, ImGuiInputTextFlags_EnterReturnsTrue);
        if ((ImGui::Button(TR("保存", "Save")) || enter) && nameBuf_[0]) {
            Preset np;
            np.nameZh = np.nameEn = nameBuf_;
            np.id = makeUniquePresetId(s.userPresets, std::string("user:") + nameBuf_);
            np.category = PresetCategory::User;
            np.params = p;
            np.needsCalibration = p.pitchAdaptive;
            np.descZh = np.descEn = cur ? std::string(TR("基于：", "Based on: ")) + presetName(*cur) : "";
            s.userPresets.push_back(np);
            s.presetId = np.id;
            markDirty();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (cur) {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("%s", presetDesc(*cur).c_str());
        ImGui::PopStyleColor();
    }
    if (s.ai.enabled) {
        card("##aion", 0, false);
        ImGui::TextColored(kAccent, "%s", TR("AI 声线已开启", "The AI voice is on"));
        ImGui::TextWrapped("%s", TR("现在用的是「AI 声线」页里选的声线：这里的预设、音高和音色设置暂不生效（增益、降噪、门限、压缩、输出音量仍然生效）。",
                                    "The voice selected on the AI voice page is in use: the presets, pitch and timbre here are not applied (gain, noise reduction, gate, compressor and output volume still are)."));
        if (ImGui::SmallButton(TR("去「AI 声线」页", "Open the AI voice page"))) requestTab_ = kTabAi;
        endCard();
    }

    if (p.pitchAdaptive || (cur && cur->needsCalibration) || s.userF0 <= 0) drawCalibrationCard();

    // live pitch read-out
    const MeterSnapshot m = audio.meters();
    ImGui::Spacing();
    ImGui::Text("%s", TR("实时音高", "Live pitch"));
    ImGui::SameLine();
    if (m.voiced && m.inF0 > 0 && m.outF0 > 0)
        ImGui::TextColored(kAccent2, "%.0f Hz (%s)  →  %.0f Hz (%s)", m.inF0, noteName(m.inF0).c_str(), m.outF0, noteName(m.outF0).c_str());
    else if (m.voiced && m.inF0 > 0)
        ImGui::TextColored(kAccent2, "%.0f Hz (%s)", m.inF0, noteName(m.inF0).c_str());
    else
        ImGui::TextDisabled("%s", TR("（对着麦克风说话）", "(speak into the microphone)"));
    pitchGraph(150 * dpi_);
    ImGui::Spacing();

    ImGui::SeparatorText(TR("声音", "Voice"));
    if (p.pitchAdaptive) {
        ch |= sliderRow("##target", TR("目标音高", "Target pitch"), &p.targetF0, 60.0f, 400.0f, "%.0f Hz", cur ? cur->params.targetF0 : 200.0f,
                        TR("变声后平均音高会对准这个值。常见：男声 85–155 Hz，女声 165–255 Hz。", "The changed voice's average pitch is aimed here. Typical: male 85-155 Hz, female 165-255 Hz."), true);
        ImGui::TextDisabled("%s %+.1f %s%s", TR("实际移调", "Effective shift"), effectiveSemitones(), TR("半音", "semitones"),
                            s.userF0 > 0 ? "" : TR("（未测量，使用默认值）", " (not measured: using a default)"));
        if (ImGui::SmallButton(TR("改为固定半音", "Use a fixed shift instead"))) { p.pitchAdaptive = false; p.pitch = effectiveSemitones(); ch = true; }
    } else {
        ch |= sliderRow("##pitch", TR("音高", "Pitch"), &p.pitch, -24.0f, 24.0f, TR("%+.1f 半音", "%+.1f semitones"), cur ? cur->params.pitch : 0.0f,
                        TR("升降调。12 个半音 = 1 个八度。", "Pitch shift. 12 semitones = one octave."));
        if (s.userF0 > 0 && ImGui::SmallButton(TR("改为自动对准目标音高", "Aim at a target pitch instead"))) {
            p.pitchAdaptive = true;
            p.targetF0 = s.userF0 * std::exp2(p.pitch / 12.0f);
            ch = true;
        }
    }
    float fp = (p.formant - 1.0f) * 100.0f;
    if (sliderRow("##formant", TR("音色（共振峰）", "Timbre (formant)"), &fp, -35.0f, 60.0f, "%+.0f%%", cur ? (cur->params.formant - 1.0f) * 100.0f : 0.0f,
                  TR("决定声音“像男/女/小孩/巨人”的关键，与音高分开调。往右 = 声道更短（更女性化、更亮），往左 = 声道更长（更男性化、更厚）。只调音高不调这个就会像花栗鼠。",
                     "The key to sounding male/female/small/large, independent of pitch. Right = shorter vocal tract (brighter, more feminine). Left = longer (fuller, more masculine). Shifting pitch without this sounds like a chipmunk."))) {
        p.formant = 1.0f + fp / 100.0f;
        ch = true;
    }
    ch |= sliderRow("##expr", TR("语调起伏", "Intonation"), &p.expressiveness, 0.0f, 2.0f, "%.2fx", cur ? cur->params.expressiveness : 1.0f,
                    TR("放大或压平说话时的音高起伏。女声通常起伏更大，男声更平；0 = 完全平（机器人）。", "Exaggerates or flattens pitch movement. 0 = flat (robotic)."));
    float br = p.breath * 100.0f;
    if (sliderRow("##breath", TR("气声", "Breathiness"), &br, 0.0f, 100.0f, "%.0f%%", cur ? cur->params.breath * 100.0f : 0.0f,
                  TR("加入一点气息声，让女声更柔、更自然。", "Adds airy breath noise; softer, more natural female voices."))) { p.breath = br / 100.0f; ch = true; }
    float dm = p.dryMix * 100.0f;
    if (sliderRow("##dry", TR("混入原声", "Blend original"), &dm, 0.0f, 100.0f, "%.0f%%", cur ? cur->params.dryMix * 100.0f : 0.0f,
                  TR("把原声和变声叠在一起（恶魔、和声效果）。正常变声请保持 0。", "Layers your original voice with the changed one (demon/harmony). Keep at 0 for normal use."))) { p.dryMix = dm / 100.0f; ch = true; }

    if (ImGui::CollapsingHeader(TR("机器人 / 自动修音 / 颤音", "Robot / auto-tune / vibrato"))) {
        ch |= checkRow("robot", TR("机器人（固定音高）", "Robot (fixed pitch)"), &p.robot);
        if (p.robot) ch |= sliderRow("##robothz", TR("机器人音高", "Robot pitch"), &p.robotHz, 50.0f, 400.0f, "%.0f Hz", 110.0f);
        ch |= checkRow("autotune", TR("自动修音", "Auto-tune"), &p.autotune, TR("把音高吸附到音阶上。“修音速度”= 0 时就是经典电音效果。", "Snaps pitch to a scale. Speed 0 gives the classic hard-tune effect."));
        if (p.autotune) {
            const float labelW = 128.0f * dpi_;
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(TR("调式", "Key"));
            ImGui::SameLine(labelW);
            ImGui::SetNextItemWidth(90 * dpi_);
            ch |= ImGui::Combo("##key", &p.autotuneKey, kNoteNames, 12);
            ImGui::SameLine();
            const char* scales[5] = {TR("半音阶（全部）", "Chromatic"), TR("大调", "Major"), TR("小调", "Minor"), TR("五声大调", "Major pentatonic"), TR("五声小调", "Minor pentatonic")};
            ImGui::SetNextItemWidth(-FLT_MIN);
            ch |= ImGui::Combo("##scale", &p.autotuneScale, scales, 5);
            ch |= sliderRow("##retune", TR("修音速度", "Retune speed"), &p.retuneMs, 0.0f, 200.0f, "%.0f ms", 25.0f, TR("越小越“电音”，越大越自然。", "Lower = more robotic, higher = more natural."));
            float am = p.autotuneAmount * 100.0f;
            if (sliderRow("##atamt", TR("修音强度", "Amount"), &am, 0.0f, 100.0f, "%.0f%%", 100.0f)) { p.autotuneAmount = am / 100.0f; ch = true; }
        }
        ch |= sliderRow("##vibc", TR("颤音深度", "Vibrato depth"), &p.vibratoCents, 0.0f, 150.0f, TR("%.0f 音分", "%.0f cents"), 0.0f);
        if (p.vibratoCents > 0) ch |= sliderRow("##vibr", TR("颤音速度", "Vibrato rate"), &p.vibratoRate, 1.0f, 12.0f, "%.1f Hz", 5.5f);
    }
    if (ch) pushParams();
}

// ============================================================================ effects tab

void App::drawEffectsTab() {
    VoiceParams& p = s.params;
    bool ch = false;
    if (aiAttached_) {
        card("##aieff", 0, true);
        ImGui::TextColored(kWarn, "%s", TR("当前正在使用 AI 声线：音色均衡与下列 7 个效果器仅作用于 DSP 声线（当前已旁路）；底部的压缩器、自动音量和输出音量仍然生效。",
                                           "AI voice is active: Tone EQ and the 7 effects below apply to DSP voices only (currently bypassed). Compressor, Auto level, and Output gain still apply."));
        if (ImGui::SmallButton(TR("前往 AI 声线设置", "Open AI voice tab"))) requestTab(kTabAi);
        endCard();
        ImGui::Spacing();
    }
    ImGui::SeparatorText(TR("音色均衡", "Tone EQ"));
    ch |= sliderRow("##eql", TR("低音", "Bass"), &p.eqLowDb, -12.0f, 12.0f, "%+.1f dB", 0.0f);
    ch |= sliderRow("##eqm", TR("中音", "Mid"), &p.eqMidDb, -12.0f, 12.0f, "%+.1f dB", 0.0f);
    ch |= sliderRow("##eqmf", TR("中音频率", "Mid frequency"), &p.eqMidHz, 300.0f, 5000.0f, "%.0f Hz", 1500.0f, nullptr, true);
    ch |= sliderRow("##eqh", TR("高音", "Treble"), &p.eqHighDb, -12.0f, 12.0f, "%+.1f dB", 0.0f);

    ImGui::SeparatorText(TR("效果器", "Effects"));
    if (effectHeader("dist", TR("失真", "Distortion"), &p.distOn, &ch)) {
        ch |= sliderRow("##dd", TR("驱动", "Drive"), &p.distDriveDb, 0.0f, 36.0f, "%.0f dB", 12.0f);
        ch |= sliderRow("##dm", TR("混合", "Mix"), &p.distMix, 0.0f, 1.0f, "%.2f", 0.5f);
        ImGui::Unindent(28.0f * dpi_);
    }
    if (effectHeader("ring", TR("金属感（环形调制）", "Metallic (ring modulator)"), &p.ringOn, &ch)) {
        ch |= sliderRow("##rh", TR("频率", "Frequency"), &p.ringHz, 10.0f, 1000.0f, "%.0f Hz", 60.0f, nullptr, true);
        ch |= sliderRow("##rm", TR("混合", "Mix"), &p.ringMix, 0.0f, 1.0f, "%.2f", 0.5f);
        ImGui::Unindent(28.0f * dpi_);
    }
    if (effectHeader("crush", TR("低保真（8-bit）", "Lo-fi (bit crusher)"), &p.crushOn, &ch)) {
        ch |= sliderRow("##cb", TR("位深", "Bits"), &p.crushBits, 2.0f, 16.0f, "%.0f bit", 8.0f);
        ch |= sliderRow("##cd", TR("降采样", "Downsample"), &p.crushDown, 1.0f, 32.0f, "%.0fx", 4.0f);
        ch |= sliderRow("##cm", TR("混合", "Mix"), &p.crushMix, 0.0f, 1.0f, "%.2f", 1.0f);
        ImGui::Unindent(28.0f * dpi_);
    }
    if (effectHeader("band", TR("频段滤波（电话/收音机）", "Band filter (phone/radio)"), &p.bandOn, &ch)) {
        ch |= sliderRow("##bl", TR("低切", "Low cut"), &p.bandLowHz, 50.0f, 2000.0f, "%.0f Hz", 300.0f, nullptr, true);
        ch |= sliderRow("##bh", TR("高切", "High cut"), &p.bandHighHz, 500.0f, 16000.0f, "%.0f Hz", 3400.0f, nullptr, true);
        ImGui::Unindent(28.0f * dpi_);
    }
    if (effectHeader("chorus", TR("合唱", "Chorus"), &p.chorusOn, &ch)) {
        ch |= sliderRow("##chr", TR("速度", "Rate"), &p.chorusRate, 0.1f, 5.0f, "%.2f Hz", 0.8f);
        ch |= sliderRow("##chd", TR("深度", "Depth"), &p.chorusDepthMs, 0.5f, 10.0f, "%.1f ms", 3.0f);
        ch |= sliderRow("##chm", TR("混合", "Mix"), &p.chorusMix, 0.0f, 1.0f, "%.2f", 0.5f);
        ImGui::Unindent(28.0f * dpi_);
    }
    if (effectHeader("echo", TR("回声", "Echo"), &p.echoOn, &ch)) {
        ch |= sliderRow("##et", TR("间隔", "Time"), &p.echoMs, 20.0f, 1200.0f, "%.0f ms", 280.0f);
        ch |= sliderRow("##ef", TR("反馈", "Feedback"), &p.echoFeedback, 0.0f, 0.9f, "%.2f", 0.35f);
        ch |= sliderRow("##em", TR("音量", "Level"), &p.echoMix, 0.0f, 1.0f, "%.2f", 0.3f);
        ImGui::Unindent(28.0f * dpi_);
    }
    if (effectHeader("reverb", TR("混响", "Reverb"), &p.reverbOn, &ch)) {
        ch |= sliderRow("##rs", TR("空间大小", "Room size"), &p.reverbSize, 0.0f, 1.0f, "%.2f", 0.5f);
        ch |= sliderRow("##rd", TR("阻尼", "Damping"), &p.reverbDamp, 0.0f, 1.0f, "%.2f", 0.5f);
        ch |= sliderRow("##rmx", TR("音量", "Level"), &p.reverbMix, 0.0f, 1.0f, "%.2f", 0.25f);
        ImGui::Unindent(28.0f * dpi_);
    }

    ImGui::SeparatorText(TR("输出", "Output"));
    ch |= checkRow("comp", TR("压缩器（让音量更稳）", "Compressor (steadier level)"), &p.compOn);
    if (p.compOn) {
        ch |= sliderRow("##ct", TR("阈值", "Threshold"), &p.compThresholdDb, -40.0f, 0.0f, "%.0f dB", -22.0f);
        ch |= sliderRow("##cr", TR("压缩比", "Ratio"), &p.compRatio, 1.0f, 10.0f, "%.1f:1", 3.0f);
    }
    ch |= checkRow("al", TR("自动音量（和原声一样响）", "Auto level (match original loudness)"), &p.autoLevel,
                   TR("换预设时音量不会忽大忽小。", "Keeps loudness consistent when switching voices."));
    ch |= sliderRow("##og", TR("输出音量", "Output gain"), &p.outputGainDb, -20.0f, 12.0f, "%+.1f dB", 0.0f);
    if (ch) pushParams();
}

// ============================================================================ noise tab

void App::drawNoiseTab() {
    VoiceParams& p = s.params;
    bool ch = false;
    ImGui::SeparatorText(TR("麦克风", "Microphone"));
    ch |= sliderRow("##ig", TR("输入增益", "Input gain"), &p.inputGainDb, -20.0f, 30.0f, "%+.1f dB", 0.0f,
                    TR("正常说话时，输入电平条应在黄色区域附近（约 -20 ~ -10 dB）。", "While talking, the input meter should reach around -20 to -10 dB."));
    ImGui::Dummy(ImVec2(128 * dpi_, 0));
    ImGui::SameLine();
    meterBar("##ignm", meterIn_, ImGui::GetContentRegionAvail().x, 10 * dpi_);
    ch |= sliderRow("##hp", TR("低切（去嗡嗡声）", "Low cut (rumble)"), &p.highpassHz, 0.0f, 250.0f, "%.0f Hz", 80.0f,
                    TR("去掉电脑风扇、空调、电流的低频嗡嗡声。", "Removes low rumble from fans, AC and mains hum."));

    ImGui::SeparatorText(TR("AI 降噪（RNNoise）", "AI noise suppression (RNNoise)"));
    bool dn = p.denoise;
    if (ImGui::Checkbox(TR("开启 AI 降噪（+10 ms 延迟）", "Enable AI noise suppression (+10 ms)"), &dn)) {
        p.denoise = dn;
        restartAudio();
        markDirty();
    }
    helpMarker(TR("在变声之前去掉键盘、风扇、环境噪音。噪音如果不先去掉，升调后会变得更刺耳。也请关闭 Discord 的 Krisp 等降噪，避免重复处理把变声“吃掉”。",
                  "Removes keyboard, fan and room noise before the voice change (noise gets harsher after pitch shifting). Turn off Discord's Krisp etc. to avoid double processing."));
    if (p.denoise) {
        float dm = p.denoiseMix * 100.0f;
        if (sliderRow("##dnm", TR("降噪强度", "Strength"), &dm, 0.0f, 100.0f, "%.0f%%", 100.0f)) { p.denoiseMix = dm / 100.0f; ch = true; }
    }

    ImGui::SeparatorText(TR("噪声门", "Noise gate"));
    ch |= checkRow("gate", TR("开启噪声门（不说话时完全静音）", "Enable gate (silence when not talking)"), &p.gate);
    if (p.gate) {
        ch |= sliderRow("##gt", TR("门限", "Threshold"), &p.gateThresholdDb, -80.0f, -20.0f, "%.0f dB", -50.0f,
                        TR("白线 = 门限。说话时电平应明显超过它，安静时低于它。", "White line = threshold. Speech should go well above it, silence below."));
        ImGui::Dummy(ImVec2(128 * dpi_, 0));
        ImGui::SameLine();
        meterBar("##gm", meterIn_, ImGui::GetContentRegionAvail().x - 130 * dpi_, 10 * dpi_, p.gateThresholdDb);
        ImGui::SameLine();
        const MeterSnapshot m = audio.meters();
        ImGui::TextColored(m.gateOpen ? kOk : kDim, "%s", m.gateOpen ? TR("● 打开", "● open") : TR("○ 关闭", "○ closed"));
        if (gateMeasureUntil_ > now_) {
            gateMeasureMax_ = std::max(gateMeasureMax_, audio.meters().inDb);
            ImGui::ProgressBar(1.0f - (float)((gateMeasureUntil_ - now_) / 2.0), ImVec2(-FLT_MIN, 0), TR("请保持安静…", "Stay quiet..."));
        } else if (gateMeasureMax_ > -119.0f) {
            p.gateThresholdDb = std::max(-70.0f, std::min(-30.0f, gateMeasureMax_ + 6.0f));
            gateMeasureMax_ = -120.0f;
            ch = true;
        } else if (ImGui::Button(TR("自动设置门限（保持安静 2 秒）", "Auto threshold (stay quiet for 2 s)"))) {
            gateMeasureUntil_ = now_ + 2.0;
            gateMeasureMax_ = -119.5f;
        }
        ch |= sliderRow("##gr", TR("释放时间", "Release"), &p.gateReleaseMs, 20.0f, 600.0f, "%.0f ms", 150.0f, TR("说完话后多久关门。太短会吞掉字尾。", "How long after speech the gate closes. Too short clips word endings."));
        if (p.denoise) ch |= checkRow("vad", TR("只对人声开门（挡住键盘声）", "Open only for voice (blocks keyboard)"), &p.gateUseVad,
                                     TR("用 AI 判断是不是人在说话；敲键盘、鼠标点击不会触发。", "Uses the AI voice detector so typing and clicks don't open the gate."));
    }
    if (ch) pushParams();
}

// ============================================================================ soundboard tab

void App::drawSoundTab() {
    Soundboard& sb = audio.soundboard();
    ImGui::TextWrapped("%s", TR("音效会混进你的麦克风输出，对方也能听到；开启监听时你自己也能听到。支持 WAV / MP3 / FLAC。",
                                "Sounds are mixed into your outgoing voice so others hear them (and you, with monitoring on). WAV / MP3 / FLAC."));
    float mv = s.soundsVolume * 100.0f;
    if (sliderRow("##sbm", TR("总音量", "Master volume"), &mv, 0.0f, 150.0f, "%.0f%%", 80.0f)) {
        s.soundsVolume = mv / 100.0f;
        sb.setMasterVolume(s.soundsVolume);
        markDirty();
    }
    if (ImGui::Button(TR("停止全部", "Stop all"))) sb.stopAll();
    ImGui::Spacing();
    const float cw = (ImGui::GetContentRegionAvail().x - 2 * ImGui::GetStyle().ItemSpacing.x) / 3.0f;
    for (int i = 0; i < Soundboard::kSlots; ++i) {
        auto& sl = s.sounds[(size_t)i];
        ImGui::PushID(i);
        if (i % 3) ImGui::SameLine();
        ImGui::BeginChild("##slot", ImVec2(cw, 150 * dpi_), ImGuiChildFlags_Borders);
        const bool has = sb.hasClip(i);
        ImGui::TextUnformatted(has ? (sl.name.empty() ? "…" : sl.name.c_str()) : TR("（空）", "(empty)"));
        if (has) {
            if (ImGui::Button(sb.playing(i) ? "■" : "▶", ImVec2(40 * dpi_, 0))) sb.playing(i) ? sb.stop(i) : sb.play(i);
            ImGui::SameLine();
            ImGui::ProgressBar(sb.playing(i) ? sb.progress(i) : 0.0f, ImVec2(-FLT_MIN, 0), fmt("%.1fs", sb.clipSeconds(i)).c_str());
        }
        if (ImGui::SmallButton(TR("加载…", "Load..."))) {
            std::string path, err;
            if (pickAudioFile(hwnd_, path)) {
                if (sb.load(i, path, err)) {
                    sl.path = path;
                    const size_t k = path.find_last_of("\\/");
                    sl.name = k == std::string::npos ? path : path.substr(k + 1);
                    markDirty();
                } else {
                    toast(TR("无法读取这个音频文件", "Could not read that audio file"));
                }
            }
        }
        if (has) {
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("清除", "Clear"))) { sb.clear(i); sl = SoundSlotCfg{}; markDirty(); hk.setBindings(s); }
        }
        float v = sl.volume * 100.0f;
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::SliderFloat("##v", &v, 0.0f, 150.0f, TR("音量 %.0f%%", "Volume %.0f%%"))) { sl.volume = v / 100.0f; sb.setVolume(i, sl.volume); markDirty(); }
        const bool waiting = capTarget_ == &sl.hotkey;
        if (ImGui::SmallButton(waiting ? TR("按下按键…", "Press a key...") : (sl.hotkey.valid() ? HotkeyManager::keyName(sl.hotkey).c_str() : TR("设置热键", "Set hotkey")))) {
            capTarget_ = &sl.hotkey;
            hk.beginCapture();
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
}

// ============================================================================ devices tab

void App::drawGuides() {
    ImGui::SeparatorText(TR("在其他软件里使用", "Using it in other apps"));
    ImGui::TextWrapped("%s", TR("原理：千声把变声后的声音送进虚拟声卡的“CABLE Input”，其他软件从“CABLE Output”（把它当麦克风）收到变声。",
                                "How it works: QianSheng sends the changed voice to the virtual cable's \"CABLE Input\"; other apps pick up \"CABLE Output\" as their microphone."));
    struct G { const char* zh; const char* en; const char* tzh; const char* ten; };
    const G g[] = {
        {"Discord", "Discord",
         "1. 用户设置 → 语音和视频 → 输入设备：选「CABLE Output (VB-Audio Virtual Cable)」。\n2. 关闭「噪声抑制 / Krisp」「回声消除」「自动增益控制」——它们会把变声当成噪音处理，导致断断续续或“机器人”。降噪交给千声。\n3. 输入灵敏度可调低一些，或改用按键说话。",
         "1. User Settings > Voice & Video > Input Device: \"CABLE Output (VB-Audio Virtual Cable)\".\n2. Turn OFF Noise Suppression/Krisp, Echo Cancellation and Automatic Gain Control - they treat the changed voice as noise. Let QianSheng handle noise.\n3. Lower input sensitivity, or use push-to-talk."},
        {"QQ / 微信 / 钉钉", "QQ / WeChat / DingTalk",
         "QQ：设置 → 音视频通话 → 麦克风 选「CABLE Output」。\n微信电脑版：通话窗口里点麦克风旁的箭头选择设备；找不到时把 Windows 默认录音设备设为 CABLE Output（设置 → 系统 → 声音 → 输入），用完再改回。\n钉钉 / 腾讯会议：音频设置 → 麦克风 选「CABLE Output」，并关闭其“降噪 / 音频增强”。",
         "QQ: Settings > Audio & Video > Microphone: \"CABLE Output\".\nWeChat (PC): pick the microphone from the arrow in the call window; otherwise set CABLE Output as the Windows default input (Settings > System > Sound > Input).\nDingTalk / Tencent Meeting: audio settings > microphone \"CABLE Output\", and turn off their noise suppression."},
        {"KOOK / YY / 游戏语音", "Games / in-game voice",
         "在语音设置里把输入设备选为「CABLE Output」。如果游戏没有输入设备选项，就把 Windows 默认录音设备改为 CABLE Output。\n千声不注入游戏、不读写游戏内存，只是一个普通的音频程序。若游戏以管理员身份运行而热键失灵，请右键千声 → 以管理员身份运行。",
         "Choose \"CABLE Output\" as the input device in voice settings. If the game has no option, make CABLE Output the Windows default input.\nQianSheng does not inject into games or touch their memory; it is a plain audio app. If hotkeys don't work while a game runs as administrator, run QianSheng as administrator too."},
        {"OBS 直播 / 录屏", "OBS streaming / recording",
         "来源 → + → 音频输入采集 → 设备选「CABLE Output」。\n把原来的麦克风音频源静音或删除，否则观众会同时听到原声和变声。",
         "Sources > + > Audio Input Capture > device \"CABLE Output\".\nMute or remove your original microphone source, or viewers will hear both voices."},
        {"自己怎么听到变声？", "How do I hear myself?",
         "打开顶部的「监听」并戴上耳机。注意：任何监听都有几十毫秒延迟，边说边听会有轻微“回音感”，确认效果后建议关掉。",
         "Turn on \"Monitor\" at the top and wear headphones. Any monitoring has some delay, which feels odd while talking - turn it off once you're happy with the sound."},
    };
    for (const auto& x : g) {
        if (ImGui::CollapsingHeader(TR(x.zh, x.en))) {
            ImGui::Indent();
            ImGui::TextWrapped("%s", TR(x.tzh, x.ten));
            ImGui::Unindent();
        }
    }
}

void App::drawDeviceTab() {
    const MeterSnapshot m = audio.meters();
    bool restart = false;
    ImGui::SeparatorText(TR("麦克风（输入）", "Microphone (input)"));
    restart |= deviceCombo("##in", &s.inputDevice, true, true);
    for (const auto& d : audio.captureDevices()) {
        if (d.name != s.inputDevice) continue;
        if (d.loopbackRisk) ImGui::TextColored(kErr, "%s", TR("⚠ 这是虚拟声卡/混音设备，不是麦克风，会造成声音回路！请选真实麦克风。", "⚠ This is a virtual cable / mix device, not a microphone: feedback loop! Choose your real mic."));
        if (d.handsFree) ImGui::TextColored(kWarn, "%s", TR("⚠ 蓝牙耳机的免提麦克风只有 8–16 kHz 窄带，变声效果会很差，且会让耳机变成电话音质。建议用有线/USB 麦克风或电脑自带麦克风。",
                                                            "⚠ Bluetooth hands-free microphones are narrow-band (8-16 kHz) and also degrade the headphone audio. Prefer a wired/USB or built-in microphone."));
    }

    ImGui::SeparatorText(TR("输出（给其他软件当麦克风）", "Output (becomes the microphone for other apps)"));
    restart |= deviceCombo("##out", &s.outputDevice, false, false);
    const std::string cable = audio.firstVirtualCable();
    if (cable.empty()) {
        card("##nocable", 0, true);
        ImGui::TextColored(kWarn, "%s", TR("没有检测到虚拟声卡", "No virtual audio cable found"));
        ImGui::TextWrapped("%s", TR("Windows 本身不允许普通程序“假装”成麦克风，需要装一个免费的虚拟声卡驱动 VB-CABLE（官方下载、免费、已签名）：\n1. 打开官网，下载 VBCABLE_Driver_Pack（zip）。\n2. 解压后右键 VBCABLE_Setup_x64.exe → 以管理员身份运行 → Install Driver。\n3. 重启电脑（或至少重启千声），然后点下面的“重新检测”。",
                                    "Windows doesn't let normal programs act as a microphone, so a free virtual cable driver is needed - VB-CABLE (official, free, signed):\n1. Download VBCABLE_Driver_Pack (zip) from the official site.\n2. Unzip, right-click VBCABLE_Setup_x64.exe > Run as administrator > Install Driver.\n3. Reboot (or at least restart QianSheng), then press \"Detect again\"."));
        if (ImGui::Button(TR("打开 VB-CABLE 官网", "Open VB-CABLE website"))) openUrl("https://vb-audio.com/Cable/");
        ImGui::SameLine();
        if (ImGui::Button(TR("重新检测", "Detect again"))) {
            chooseDefaultDevices(false);
            const std::string c2 = audio.firstVirtualCable();
            if (!c2.empty()) { s.outputDevice = c2; restart = true; toast(TR("已找到虚拟声卡 ✓", "Virtual cable found ✓")); }
            else toast(TR("仍未检测到，安装后可能需要重启电脑", "Still not found - a reboot may be needed"));
        }
        endCard();
    } else if (!outputIsVirtualCable()) {
        if (ImGui::Button(TR("改为虚拟声卡输出（推荐）", "Switch to the virtual cable (recommended)"))) { s.outputDevice = cable; restart = true; }
    } else {
        ImGui::TextColored(kOk, "%s", TR("✓ 正在输出到虚拟声卡。在其他软件里把麦克风设为「CABLE Output」。", "✓ Sending to the virtual cable. Set \"CABLE Output\" as the microphone in other apps."));
    }

    ImGui::SeparatorText(TR("监听（自己听）", "Monitor (hear yourself)"));
    bool mon = s.monitorOn;
    if (ImGui::Checkbox(TR("开启监听", "Enable monitor"), &mon)) { s.monitorOn = mon; restart = true; }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", TR("请戴耳机，外放会啸叫", "use headphones"));
    restart |= deviceCombo("##mon", &s.monitorDevice, false, true);
    ImGui::TextDisabled("%s", TR("推荐“跟随系统默认”：和看视频的声音走同一个设备，插拔耳机会自动切换。", "\"Follow the system default\" is recommended: same device as your videos, switches automatically with headphones."));
    if (s.monitorOn && audio.running()) {
        const std::string used = audio.activeMonitor().empty() ? (outputIsVirtualCable() ? std::string("-") : audio.activeOutput()) : audio.activeMonitor();
        ImGui::TextDisabled("%s %s", TR("正在使用：", "In use:"), used.c_str());
    }
    float mv = s.monitorVolume * 100.0f;
    if (sliderRow("##monv", TR("监听音量", "Monitor volume"), &mv, 0.0f, 150.0f, "%.0f%%", 80.0f)) {
        s.monitorVolume = mv / 100.0f;
        audio.setMonitorVolume(s.monitorVolume);
        markDirty();
    }

    ImGui::SeparatorText(TR("性能", "Performance"));
    bool ll = s.lowLatency;
    if (ImGui::Checkbox(TR("低延迟模式", "Low-latency mode"), &ll)) { s.lowLatency = ll; restart = true; }
    helpMarker(TR("缩短处理窗口和缓冲。同时关闭 AI 降噪时延迟最低。极低沉的嗓音（<70 Hz）在此模式下效果会差一点。",
                  "Shorter processing windows and buffers; lowest with AI noise suppression off. Very deep voices (<70 Hz) sound slightly worse."));
    ImGui::Text("%s %.0f ms   %s %.0f ms   %s %.0f ms   CPU %.1f%%", TR("总延迟约", "Total latency ~"), m.latencyMs, TR("其中变声算法", "of which processing"),
                m.engineLatencyMs, TR("抖动缓冲", "jitter buffer"), m.jitterMs, m.cpu * 100.0f);
    ImGui::TextDisabled("%s %s   %s %u", TR("音频接口", "Audio API"), audio.backendName().c_str(), TR("缓冲欠载次数", "Buffer underruns"), m.underruns);
    if (ImGui::Button(TR("刷新设备列表", "Refresh devices"))) chooseDefaultDevices(false);
    ImGui::SameLine();
    if (ImGui::Button(TR("重启音频", "Restart audio"))) restart = true;
    ImGui::SameLine();
    if (ImGui::Button(TR("重新运行设置向导", "Run setup wizard"))) { wizard_ = true; wizStep_ = 0; }

    if (restart) {
        restartAudio();
        markDirty();
    }
    drawLinkCheck();
    drawGuides();
}

// ============================================================================ hotkeys tab

void App::drawHotkeyTab() {
    ImGui::TextWrapped("%s", TR("热键在任何时候都有效（包括在游戏里）。支持鼠标侧键（Mouse4/Mouse5）。点按钮后按下想要的组合键。",
                                "Hotkeys work everywhere, including in games. Mouse side buttons (Mouse4/5) are supported. Click a button, then press the combination."));
    const char* names[kHkActions][2] = {{"变声开 / 关", "Voice changer on/off"}, {"静音 / 取消静音", "Mute / unmute"}, {"按键说话（按住）", "Push-to-talk (hold)"},
                                        {"下一个声音", "Next voice"},            {"上一个声音", "Previous voice"},    {"停止所有音效", "Stop all sounds"},
                                        {"监听开 / 关", "Monitor on/off"}};
    if (ImGui::BeginTable("##hk", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn("a", ImGuiTableColumnFlags_WidthFixed, 200 * dpi_);
        ImGui::TableSetupColumn("b", ImGuiTableColumnFlags_WidthStretch);
        for (int a = 0; a < kHkActions; ++a) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(TR(names[a][0], names[a][1]));
            ImGui::TableSetColumnIndex(1);
            hotkeyButton(fmt("hk%d", a).c_str(), &s.hotkeys[(size_t)a]);
        }
        ImGui::EndTable();
    }
    bool ptt = s.pttEnabled;
    if (ImGui::Checkbox(TR("启用按键说话（只有按住热键时对方才听得到）", "Enable push-to-talk (others hear you only while the key is held)"), &ptt)) {
        s.pttEnabled = ptt;
        audio.setPttEnabled(ptt);
        if (!ptt) audio.setPttHeld(false);
        hk.setBindings(s);
        markDirty();
    }
    ImGui::SeparatorText(TR("快捷切换声音", "Quick voice slots"));
    const auto list = presetList();
    if (ImGui::BeginTable("##fav", 3, ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("n", ImGuiTableColumnFlags_WidthFixed, 30 * dpi_);
        ImGui::TableSetupColumn("p", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 300 * dpi_);
        for (int i = 0; i < kFavorites; ++i) {
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%d", i + 1);
            ImGui::TableSetColumnIndex(1);
            const Preset* fp = findPreset(s.favorites[(size_t)i]);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##fp", fp ? presetName(*fp).c_str() : TR("（无）", "(none)"))) {
                if (ImGui::Selectable(TR("（无）", "(none)"), !fp)) { s.favorites[(size_t)i].clear(); markDirty(); }
                for (const Preset* q : list)
                    if (ImGui::Selectable(presetName(*q).c_str(), fp == q)) { s.favorites[(size_t)i] = q->id; markDirty(); }
                ImGui::EndCombo();
            }
            ImGui::TableSetColumnIndex(2);
            hotkeyButton("k", &s.favoriteKeys[(size_t)i]);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ============================================================================ settings tab

void App::drawSettingsTab() {
    ImGui::SeparatorText(TR("常规", "General"));
    int lang = gZh ? 0 : 1;
    const char* langs[2] = {"中文", "English"};
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("界面语言", "Language"));
    ImGui::SameLine(128 * dpi_);
    ImGui::SetNextItemWidth(200 * dpi_);
    if (ImGui::Combo("##lang", &lang, langs, cjk_ ? 2 : 1)) {
        gZh = lang == 0;
        s.language = gZh ? "zh" : "en";
        markDirty();
    }
    if (!cjk_) ImGui::TextDisabled("%s", "Chinese UI needs a CJK system font (Microsoft YaHei / SimSun).");
    bool tray = s.closeToTray;
    if (ImGui::Checkbox(TR("关闭窗口时最小化到托盘（继续变声）", "Closing the window keeps running in the tray"), &tray)) { s.closeToTray = tray; markDirty(); }
    bool as = autostart_;
    if (ImGui::Checkbox(TR("开机自动启动（最小化到托盘）", "Start with Windows (minimised to tray)"), &as)) { setAutostart(as); autostart_ = autostartEnabled(); }
    if (ImGui::Button(TR("打开配置文件夹", "Open settings folder"))) openFolder(configDirectory());
    ImGui::SameLine();
    if (!confirmReset_) {
        if (ImGui::Button(TR("恢复全部默认设置…", "Reset all settings..."))) confirmReset_ = true;
    } else {
        ImGui::TextColored(kWarn, "%s", TR("确定？我的预设也会被清除。", "Sure? Your presets will be deleted too."));
        ImGui::SameLine();
        if (ImGui::Button(TR("确定重置", "Reset"))) {
            const std::string lang2 = s.language;
            s.setDefaults();
            s.language = lang2;
            s.firstRunDone = true;
            chooseDefaultDevices(true);
            restartAudio();
            hk.setBindings(s);
            saveNow();
            confirmReset_ = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("取消", "Cancel"))) confirmReset_ = false;
    }

    drawDiagnosticsSection();

    ImGui::SeparatorText(TR("关于", "About"));
    ImGui::Text("%s %s", TR("千声 QianSheng 实时变声器  版本", "QianSheng real-time voice changer  version"), kAppVersion);
    ImGui::TextWrapped("%s", TR("• 本地运行：DSP 与 AI 推理不联网、不需要账号；安装 AI 环境时需下载依赖和权重。\n• 免费开源，没有广告和会员。\n• 内置 PSOLA + 独立共振峰控制，无需显卡；可选 RVC AI 声线推荐 NVIDIA 显卡。\n• 不注入游戏进程，只是一个普通的 Windows 音频程序。",
                                "• Local processing: DSP and AI inference need no network or account; installing the AI environment downloads dependencies and weights.\n• Free and open source: no ads, no subscription.\n• Built-in PSOLA with independent formant control needs no GPU; optional RVC AI voices recommend NVIDIA GPUs.\n• Does not inject into games; it is a plain Windows audio program."));
    ImGui::TextColored(kWarn, "%s", TR("请合法使用：不要用于冒充他人、诈骗、骚扰等用途。", "Use responsibly: never to impersonate, defraud or harass anyone."));
    if (ImGui::CollapsingHeader(TR("开源组件与许可证", "Open-source components & licences"))) {
        ImGui::BulletText("Dear ImGui - MIT (c) Omar Cornut");
        ImGui::BulletText("miniaudio - MIT-0 / public domain (c) David Reid");
        ImGui::BulletText("RNNoise - BSD-3-Clause (c) Xiph.Org, Jean-Marc Valin");
        ImGui::BulletText("nlohmann/json - MIT (c) Niels Lohmann");
        ImGui::TextDisabled("%s", TR("完整许可证文本见源码 third_party/、ai/rvc/ 与发布包。", "Full licence texts are in third_party/, ai/rvc/ and the release package."));
    }
}

// Diagnostics bundle: system, devices, link and AI state plus the settings file, zipped next to the
// logs. No recordings and no models (diagbundle.cpp leaves them out); nothing leaves this PC.
void App::makeDiagnosticsBundle() {
    const std::string base = configDirectory();
    BundleInput in;
    in.baseDir = base;
    in.appVersion = kAppVersion;
#ifdef _WIN32
    const std::string display = windowsVersionValue(L"DisplayVersion"), build = windowsVersionValue(L"CurrentBuild"),
                      ubr = windowsVersionValue(L"UBR");
    in.systemInfo = fmt("QianSheng %s\nOS: Windows %s (build %s.%s)\nArchitecture: %s\nDPI scale: %.2f\nConfig directory: %s\nLogs directory: %s\nCrash dumps directory: %s\n",
                        kAppVersion, display.c_str(), build.c_str(), ubr.c_str(), environmentVariable("PROCESSOR_ARCHITECTURE").c_str(), dpi_,
                        base.c_str(), logDirectory(base.c_str()).c_str(), joinPath(base, "crashes").c_str());
#else
    in.systemInfo = fmt("QianSheng %s\nDPI scale: %.2f\nConfig directory: %s\n", kAppVersion, dpi_, base.c_str());
#endif
    in.devicesInfo = "backend: " + audio.backendName() + "\n" + audio.formatReport();
    {
        const LinkSnapshot snap = chain_.snapshot();
        const std::vector<LinkNodeStatus> nodes = linkNodes(snap);
        std::string apps;
        for (const auto& l : snap.listeners) {
            const std::string name = l.exe.empty() ? l.display : l.exe;
            if (name.empty()) continue;
            if (!apps.empty()) apps += ", ";
            apps += name;
        }
        in.linkInfo = fmt("endpoint: %s\nlisteners: %s\nnodes: microphone=%s voice=%s cable=%s listeners=%s\n", snap.endpointName.c_str(),
                          apps.empty() ? "none" : apps.c_str(), nodes[0].reason, nodes[1].reason, nodes[2].reason, nodes[3].reason);
    }
    // Paths and state codes only: no model files, no training data, no status text (it can hold paths).
    std::string ai = aiPaths_.envInstalled ? "environment: installed\n" : "environment: not installed\n";
    ai += fmt("root: %s\nprogram dir: %s\nprogram files found: %s\n", aiPaths_.root.c_str(), aiPaths_.programDir.c_str(),
              aiPaths_.programFound ? "yes" : "no");
    if (aiModels_.empty()) ai += "models: none\n";
    for (const auto& m : aiModels_) ai += fmt("model: %s (index: %s)\n", m.name.c_str(), m.hasIndex ? "yes" : "no");
    if (aiDoctor_.valid)
        ai += fmt("doctor: ok=%s cuda=%s weights=%s gpu=%s torch=%s python=%s vram=%.1fGB freeDisk=%.1fGB\n", aiDoctor_.ok ? "yes" : "no",
                  aiDoctor_.cuda ? "yes" : "no", aiDoctor_.weightsOk ? "yes" : "no", aiDoctor_.gpu.c_str(), aiDoctor_.torch.c_str(),
                  aiDoctor_.python.c_str(), aiDoctor_.vramGb, aiDoctor_.freeDiskGb);
    else ai += "doctor: not run\n";
    const AiStatus st = ai_.status();
    ai += fmt("worker: state=%s block=%dms latency=%.0fms late=%llu dropped=%llu\n", aiStateName(st.state), st.blockMs, st.latencyMs,
              (unsigned long long)st.late, (unsigned long long)st.dropped);
    in.aiInfo = ai;
    std::string settingsText;
    if (readFile(joinPath(base, "QianSheng.json"), settingsText)) in.settingsJson = settingsText;  // redacted by the bundle
    in.aiRoot = aiPaths_.root;
    in.userProfile = environmentVariable("USERPROFILE");
    const BundleResult r = createDiagnosticsBundle(in);
    if (r.ok) {
        bundleShown_ = true;
        toast(fmt(TR("诊断包已保存：%s", "Diagnostics bundle saved: %s"), r.path.c_str()));
        logf(LogLevel::Info, "diag", "bundle created: %s (%d files, %llu bytes)", r.path.c_str(), r.files, (unsigned long long)r.bytes);
    } else {
        toast(fmt(TR("诊断包生成失败：%s", "Could not create the diagnostics bundle: %s"), r.error.c_str()));
        logf(LogLevel::Error, "diag", "bundle failed: %s", r.error.c_str());
    }
}

void App::drawDiagnosticsSection() {
    ImGui::SeparatorText(TR("诊断", "Diagnostics"));
    ImGui::TextWrapped("%s", TR("变声效果不对、声音断续或没声音时：点下面的按钮，然后对着麦克风正常说话 10 秒。会在程序目录的 diagnostics 文件夹里保存原始麦克风录音、变声后的声音和一份报告，方便排查。",
                                "If the effect sounds wrong, choppy or silent: press the button and talk normally for 10 s. The raw microphone, the processed output and a report are saved in the diagnostics folder next to the program."));
    if (audio.diagnosticsRunning()) {
        ImGui::ProgressBar(audio.diagnosticsProgress(), ImVec2(-FLT_MIN, 0), TR("正在录制，请一直说话…", "Recording - keep talking..."));
    } else {
        if (ImGui::Button(TR("录制 10 秒诊断", "Record 10 s of diagnostics"))) {
            if (!audio.startDiagnostics(10.0f)) toast(TR("音频未运行，先在「设备」页检查麦克风", "Audio is not running - check the Devices page"));
            diagShown_ = false;
        }
        if (diagShown_ && diag_.ok) {
            ImGui::TextWrapped("%s", diag_.summary.c_str());
            if (!diag_.folder.empty() && ImGui::Button(TR("打开诊断文件夹", "Open diagnostics folder"))) openFolder(diag_.folder);
        }
    }
    // Logs, crash dumps and the bundle (v1.4.0): all local, nothing is uploaded.
    if (ImGui::Button(TR("打包诊断信息", "Create diagnostics bundle"))) makeDiagnosticsBundle();
    if (bundleShown_) {
        ImGui::SameLine();
        if (ImGui::Button(TR("打开诊断文件夹##bundle", "Open diagnostics folder##bundle"))) openFolder(joinPath(configDirectory(), "diagnostics"));
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("打开日志文件夹##diag", "Open logs folder##diag"))) {
        const std::string dir = logsFolder();
        if (!dir.empty()) openFolder(dir);
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("清除日志和崩溃转储", "Clear logs and crash dumps"))) {
        const std::string dir = logsFolder();
        const auto removed = dir.empty() ? 0 : cleanLogs(dir.c_str(), true);
        toast(fmt(TR("已删除 %lld 个日志和崩溃转储文件", "Deleted %lld log and crash dump files"), (long long)removed));
    }
    ImGui::TextWrapped("%s", TR("试听录音只在内存里，不写文件；试听使用内置 DSP 变声，AI 声线不参与。",
                                "Preview recordings stay in memory and are never written to disk; previews use the built-in DSP voice, the AI voice is not included."));
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextWrapped("%s", TR("日志、崩溃转储和诊断包只保存在本机，不联网、不上传；诊断包不含录音和模型。",
                                "Logs, crash dumps and the diagnostics bundle stay on this PC: no network, no upload. The bundle contains no recordings and no models."));
    ImGui::PopStyleColor();
    ImGui::TextColored(kWarn, "%s", TR("注意：诊断录音包含你的原声，只保存在本机。发给别人之前请确认你愿意分享。",
                                      "Note: the recordings contain your own voice and stay on this PC. Only share them if you are comfortable with that."));
    if (ImGui::Button(TR("删除全部诊断录音", "Delete all diagnostics recordings"))) {
        const int n = cleanDiagnostics(configDirectory(), -1.0);
        diagShown_ = false;
        toast(fmt(TR("已删除 %d 份诊断录音", "Deleted %d diagnostics recordings"), n));
    }
    ImGui::SameLine();
    bool ac = s.diagAutoClean;
    if (ImGui::Checkbox(TR("自动删除 30 天前的诊断录音", "Auto-delete recordings older than 30 days"), &ac)) {
        s.diagAutoClean = ac;
        markDirty();
    }
}

// ============================================================================ status bar, toast

void App::drawStatusBar() {
    const MeterSnapshot m = audio.meters();
    ImGui::Separator();
    ImGui::TextColored(m.running ? kOk : kErr, "%s", m.running ? TR("● 运行中", "● Running") : TR("● 已停止", "● Stopped"));
    ImGui::SameLine();
    const std::string ain = audio.activeInput().empty() ? std::string(TR("默认麦克风", "default mic")) : audio.activeInput();
    const std::string aout = audio.activeOutput().empty() ? std::string(TR("默认输出", "default output")) : audio.activeOutput();
    ImGui::TextDisabled("%s → %s", ain.c_str(), aout.c_str());
    ImGui::SameLine();
    if (aiAttached_) {
        ImGui::TextColored(kAccent, "[AI: %s]", s.ai.model.empty() ? "?" : s.ai.model.c_str());
    } else {
        ImGui::TextDisabled("[DSP]");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("|  %s %.0f ms  |  CPU %.1f%%", TR("延迟约", "latency ~"), m.latencyMs, m.cpu * 100.0f);
    if (m.voiced && m.inF0 > 0) {
        ImGui::SameLine();
        if (aiAttached_) ImGui::TextDisabled("|  %.0f Hz", m.inF0);
        else ImGui::TextDisabled("|  %.0f → %.0f Hz", m.inF0, m.outF0);
    }
}

void App::drawToast() {
    if (now_ >= toastUntil_ || toast_.empty()) return;
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 70 * dpi_), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f);
    ImGui::TextUnformatted(toast_.c_str());
    ImGui::PopFont();
    ImGui::End();
}

// ============================================================================ calibration popup

void App::drawCalibrationPopup() {
    if (calibPopup_ && !ImGui::IsPopupOpen("##calib")) ImGui::OpenPopup("##calib");
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(560 * dpi_, 0));
    if (!ImGui::BeginPopupModal("##calib", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (!calibPopup_) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
    ImGui::TextUnformatted(TR("测量你的说话音高", "Measure your speaking pitch"));
    ImGui::PopFont();
    if (!calibDone_) {
        ImGui::TextWrapped("%s", TR("用你平时聊天的音量和语调，读出下面这段话（读完可以继续随便说）：", "Read this aloud in your normal conversational voice (keep talking if it finishes early):"));
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.82f, 1.0f, 1.0f));
        ImGui::TextWrapped("%s", TR("“今天天气不错，我打算下午去公园走走，顺便买点水果回来。最近工作有点忙，周末想好好休息一下。你最近怎么样？有空的话，我们一起吃个饭吧。”",
                                    "\"The weather is nice today. I'm planning to take a walk in the park this afternoon and pick up some fruit on the way back. Work has been busy lately, so I want to rest this weekend. How have you been? Let's grab a meal sometime.\""));
        ImGui::PopStyleColor();
        ImGui::Spacing();
        ImGui::ProgressBar(audio.calibrationProgress(), ImVec2(-FLT_MIN, 0), TR("正在听…", "Listening..."));
        if (s.monitorOn) ImGui::TextDisabled("%s", TR("（测量期间监听已暂停，避免外放干扰）", "(monitor paused while measuring)"));
        const MeterSnapshot m = audio.meters();
        ImGui::TextDisabled("%s %s", TR("当前：", "Now:"), m.voiced && m.inF0 > 0 ? fmt("%.0f Hz", m.inF0).c_str() : TR("（没有检测到说话声）", "(no voice detected)"));
        if (ImGui::Button(TR("取消", "Cancel"))) {
            calibPopup_ = false;
            audio.cancelCalibration();
            ImGui::CloseCurrentPopup();
        }
    } else {
        if (lastCal_.valid) {
            const float f = lastCal_.medianF0;
            ImGui::Text("%s %.0f Hz (%s)", TR("你的平均音高：", "Your average pitch:"), f, noteName(f).c_str());
            const char* range = f < 160 ? TR("偏低音域（常见于男声）。可以试试「男变女」系列。", "Lower range (typical of male voices). Try the \"Male to female\" voices.")
                                        : TR("偏高音域（常见于女声）。可以试试「女变男」系列。", "Higher range (typical of female voices). Try the \"Female to male\" voices.");
            ImGui::TextWrapped("%s", range);
            if (lastCal_.confidence < 0.6f)
                ImGui::TextColored(kWarn, "%s", TR("测量不太稳定（可能有回声、外放或噪音）。建议戴耳机、在安静处再测一次。",
                                                   "The measurement was unsteady (echo, loudspeakers or noise?). Consider measuring again with headphones in a quiet place."));
            if (lastCal_.speechLevelDb < -38.0f) {
                const float add = std::min(24.0f, -26.0f - lastCal_.speechLevelDb);
                ImGui::TextColored(kWarn, TR("说话音量偏小（%.0f dB），建议把输入增益调高 %.0f dB。", "Your level is low (%.0f dB); consider +%.0f dB input gain."), lastCal_.speechLevelDb, add);
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("应用", "Apply"))) { s.params.inputGainDb = std::min(30.0f, s.params.inputGainDb + add); pushParams(); }
            } else if (lastCal_.speechLevelDb > -12.0f) {
                const float sub = lastCal_.speechLevelDb + 20.0f;
                ImGui::TextColored(kWarn, TR("音量偏大（%.0f dB），可能爆音，建议调低 %.0f dB。", "Your level is high (%.0f dB) and may clip; consider -%.0f dB."), lastCal_.speechLevelDb, sub);
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("应用", "Apply"))) { s.params.inputGainDb = std::max(-20.0f, s.params.inputGainDb - sub); pushParams(); }
            }
        } else {
            ImGui::TextColored(kWarn, "%s", TR("没有采集到足够的说话声，请检查麦克风后重试。", "Not enough speech was captured; check the microphone and try again."));
        }
        if (ImGui::Button(TR("完成", "Done"))) { calibPopup_ = false; ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button(TR("重新测量", "Measure again"))) startCalibration();
    }
    ImGui::EndPopup();
}

// ============================================================================ first-run wizard

void App::drawWizard() {
    if (!wizard_ || calibPopup_) return;
    if (!ImGui::IsPopupOpen("##wizard")) ImGui::OpenPopup("##wizard");
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(640 * dpi_, 0));
    if (!ImGui::BeginPopupModal("##wizard", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize)) return;
    const int steps = 5;
    ImGui::TextDisabled("%s %d / %d", TR("设置向导", "Setup"), wizStep_ + 1, steps);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    const char* titles[steps][2] = {{"欢迎使用千声 · 选择麦克风", "Welcome · choose your microphone"},
                                    {"安装虚拟声卡", "Virtual audio cable"},
                                    {"测量你的声音", "Measure your voice"},
                                    {"选一个声音试试", "Pick a voice"},
                                    {"在聊天/游戏软件里选麦克风", "Select the microphone in your apps"}};
    ImGui::TextUnformatted(TR(titles[wizStep_][0], titles[wizStep_][1]));
    ImGui::PopFont();
    ImGui::Separator();
    bool restart = false;
    switch (wizStep_) {
        case 0:
            ImGui::TextWrapped("%s", TR("选择你平时说话用的麦克风，然后说几句话，看下面的电平条有没有跳动。", "Choose the microphone you talk into, say something and watch the level meter move."));
            restart |= deviceCombo("##wizin", &s.inputDevice, true, true);
            meterBar("##wizm", meterIn_, ImGui::GetContentRegionAvail().x, 12 * dpi_);
            break;
        case 1: {
            const std::string cable = audio.firstVirtualCable();
            if (!cable.empty()) {
                ImGui::TextColored(kOk, TR("✓ 已检测到虚拟声卡：%s", "✓ Virtual cable found: %s"), cable.c_str());
                ImGui::TextWrapped("%s", TR("千声会把变声后的声音送进它，其他软件选「CABLE Output」当麦克风即可。", "QianSheng sends the changed voice into it; other apps use \"CABLE Output\" as their microphone."));
                if (s.outputDevice != cable && ImGui::Button(TR("使用它作为输出", "Use it as output"))) { s.outputDevice = cable; restart = true; }
            } else {
                ImGui::TextWrapped("%s", TR("Windows 不允许普通程序直接当麦克风，需要一个免费的虚拟声卡驱动 VB-CABLE（官方、免费、已签名）。\n1. 打开官网下载 VBCABLE_Driver_Pack。\n2. 解压，右键 VBCABLE_Setup_x64.exe → 以管理员身份运行 → Install Driver。\n3. 安装后点“重新检测”（个别电脑需要重启）。\n\n装好之前千声不会把声音放到扬声器上。也可以先跳过：开启监听并戴耳机试听效果。",
                                            "Windows doesn't let normal programs act as a microphone, so install the free VB-CABLE driver (official, free, signed).\n1. Download VBCABLE_Driver_Pack from the official site.\n2. Unzip, right-click VBCABLE_Setup_x64.exe > Run as administrator > Install Driver.\n3. Press \"Detect again\" (some PCs need a reboot).\n\nUntil then QianSheng plays nothing on your speakers. You can skip for now and preview in headphones (monitor)."));
                if (ImGui::Button(TR("打开 VB-CABLE 官网", "Open VB-CABLE website"))) openUrl("https://vb-audio.com/Cable/");
                ImGui::SameLine();
                if (ImGui::Button(TR("重新检测", "Detect again"))) {
                    chooseDefaultDevices(false);
                    const std::string c2 = audio.firstVirtualCable();
                    if (!c2.empty()) { s.outputDevice = c2; restart = true; }
                }
            }
            bool mon = s.monitorOn;
            if (ImGui::Checkbox(TR("开启监听（戴耳机试听）", "Monitor in headphones"), &mon)) { s.monitorOn = mon; restart = true; }
            if (s.monitorOn) {
                ImGui::TextDisabled("%s", TR("监听设备：", "Monitor device:"));
                restart |= deviceCombo("##wizmon", &s.monitorDevice, false, true);
            }
            break;
        }
        case 2:
            ImGui::TextWrapped("%s", TR("每个人的原声高低不同。测一下你的平均音高，男变女 / 女变男会自动算出最合适的升降调，而不是一刀切。",
                                        "Everyone's natural pitch is different. Measuring yours lets the gender voices compute the right shift for you instead of one-size-fits-all."));
            if (s.userF0 > 0) ImGui::TextColored(kOk, TR("✓ 已测量：%.0f Hz", "✓ Measured: %.0f Hz"), s.userF0);
            if (ImGui::Button(s.userF0 > 0 ? TR("重新测量", "Measure again") : TR("开始测量（约 10 秒）", "Measure (~10 s)"))) startCalibration();
            break;
        case 3: {
            ImGui::TextWrapped("%s", TR("点一下试试（开启监听可以在耳机里听）。之后左侧还有更多声音。", "Click to try (enable monitoring to hear it). More voices are in the left panel."));
            const char* quick[] = {"m2f_natural", "m2f_sweet", "f2m_natural", "uncle", "robot", "original"};
            for (int i = 0; i < 6; ++i) {
                const Preset* p = findPreset(quick[i]);
                if (!p) continue;
                if (i % 3) ImGui::SameLine();
                const bool sel = s.presetId == p->id;
                if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.8f));
                if (ImGui::Button(presetName(*p).c_str(), ImVec2(190 * dpi_, 40 * dpi_))) selectPreset(p->id);
                if (sel) ImGui::PopStyleColor();
            }
            break;
        }
        case 4:
            ImGui::TextWrapped("%s", TR("在 Discord / QQ / 微信 / 游戏 / OBS 里，把麦克风（输入设备）选成：", "In Discord / QQ / WeChat / games / OBS, set the microphone (input device) to:"));
            ImGui::TextColored(kAccent2, "%s", "CABLE Output (VB-Audio Virtual Cable)");
            ImGui::TextWrapped("%s", TR("并关闭这些软件自带的“噪声抑制 / Krisp / 回声消除 / 自动增益”，否则变声可能断断续续。各软件的详细步骤在「设备」页底部。",
                                        "Also turn off their own noise suppression / Krisp / echo cancellation / auto gain, or the changed voice may cut out. Per-app steps are at the bottom of the Devices page."));
            ImGui::TextWrapped("%s", TR("常用热键：Ctrl+Alt+V 变声开关，Ctrl+Alt+M 静音，Ctrl+Alt+1~9 快速换声音。", "Handy hotkeys: Ctrl+Alt+V voice on/off, Ctrl+Alt+M mute, Ctrl+Alt+1..9 switch voices."));
            break;
        default: break;
    }
    if (restart) { restartAudio(); markDirty(); }
    ImGui::Separator();
    if (wizStep_ > 0 && ImGui::Button(TR("上一步", "Back"))) --wizStep_;
    if (wizStep_ > 0) ImGui::SameLine();
    if (wizStep_ < steps - 1) {
        if (ImGui::Button(TR("下一步", "Next"))) ++wizStep_;
        ImGui::SameLine();
        if (ImGui::Button(TR("跳过向导", "Skip"))) { wizard_ = false; s.firstRunDone = true; markDirty(); ImGui::CloseCurrentPopup(); }
    } else if (ImGui::Button(TR("完成", "Finish"))) {
        wizard_ = false;
        s.firstRunDone = true;
        markDirty();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

}  // namespace qs
