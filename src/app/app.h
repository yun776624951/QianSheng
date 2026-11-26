// Application state + Dear ImGui user interface.
#pragma once
#include <string>
#include <vector>
#include "audio_engine.h"
#include "config.h"
#include "diagnostics.h"
#include "hotkeys.h"
#include "version.h"  // generated from src/app/version.h.in

struct ImFont;

namespace qs {

extern bool gZh;
inline const char* TR(const char* zh, const char* en) { return gZh ? zh : en; }

constexpr const char* kAppVersion = QS_VERSION_STRING;

// Tray menu / window commands
enum TrayCmd : int { kTrayShow = 1, kTrayToggleVoice, kTrayToggleMute, kTrayExit };

class App {
public:
    // Reads QianSheng.json once (main_win needs size + language before the window exists).
    void loadSettingsOnce();
    bool init(void* hwnd, float dpiScale, bool fontHasCjk);
    void shutdown();
    void frame();             // builds the ImGui UI for one frame
    void tick(double now);    // housekeeping; called even while hidden
    void onHotkey(int code);
    void onTrayCommand(int cmd);
    void onResize(int w, int h);
    bool closeToTray() const { return s.closeToTray; }
    bool voiceOn() const { return s.params.voiceOn; }
    bool muted() const { return audio.muted(); }
    void markTrayHintShown() { s.trayHintShown = true; markDirty(); }
    bool trayHintShown() const { return s.trayHintShown; }
    void saveNow();
    bool wantsFastRedraw() const;
    void requestTab(int t) { requestTab_ = t; }
    void setWizard(bool on) { wizard_ = on; wizStep_ = 0; if (!on) s.firstRunDone = true; }
#ifdef QS_UI_PREVIEW
    void debugWizardStep(int st) { wizard_ = true; wizStep_ = st; }
    void debugCalibrate() { startCalibration(); }
    bool debugCalibrating() const { return calibPopup_ && !calibDone_; }
    void debugCloseCalibration() { calibPopup_ = false; }
    void debugDiagnostics() { audio.startDiagnostics(10.0f); diagShown_ = false; }
    bool debugDiagRunning() const { return audio.diagnosticsRunning(); }
    const DiagSummary& debugDiag() const { return diag_; }
#endif

    AppSettings s;
    AudioEngine audio;
    HotkeyManager hk;

private:
    // logic
    std::vector<const Preset*> presetList() const;
    const Preset* findPreset(const std::string& id) const;
    const Preset* currentPreset() const { return findPreset(s.presetId); }
    void selectPreset(const std::string& id, bool toast = false);
    void stepPreset(int dir);
    void setVoiceOn(bool on);
    void pushParams();
    void markDirty();
    void restartAudio();
    void chooseDefaultDevices(bool force);
    void loadSounds();
    void toast(const std::string& msg);
    void startCalibration();
    void applyCalibration(const CalibrationResult& r);
    std::string presetName(const Preset& p) const { return gZh ? p.nameZh : p.nameEn; }
    std::string presetDesc(const Preset& p) const { return gZh ? p.descZh : p.descEn; }
    bool outputIsVirtualCable() const;
    float effectiveSemitones() const;
    void migrateSettings();
    const AudioDeviceInfo* playbackInfo(const std::string& name) const;
    std::string monitorDeviceShown() const;  // what the monitor really plays on
    void drawDiagnosticsSection();

    // ui pieces
    void setupStyle();
    void drawTopBar();
    void drawConfigNotice();
    void drawPresetPanel();
    void drawVoiceTab();
    void drawEffectsTab();
    void drawNoiseTab();
    void drawSoundTab();
    void drawDeviceTab();
    void drawHotkeyTab();
    void drawSettingsTab();
    void drawStatusBar();
    void drawBanners();
    void drawWizard();
    void drawCalibrationPopup();
    void drawToast();
    void drawGuides();
    void drawCalibrationCard();

    // widgets
    bool sliderRow(const char* id, const char* label, float* v, float lo, float hi, const char* fmt, float def,
                   const char* tip = nullptr, bool logScale = false);
    bool checkRow(const char* id, const char* label, bool* v, const char* tip = nullptr);
    bool effectHeader(const char* id, const char* label, bool* on);
    void meterBar(const char* id, float db, float width, float height, float markerDb = -999.0f);
    void pitchGraph(float height);
    bool hotkeyButton(const char* id, Hotkey* h);
    bool deviceCombo(const char* id, std::string* value, bool capture, bool allowDefault);
    void card(const char* id, float height, bool warn);
    void endCard();
    void helpMarker(const char* text);

    void* hwnd_ = nullptr;
    float dpi_ = 1.0f;
    bool cjk_ = true;
    int tab_ = 0;
    int requestTab_ = -1;
    double now_ = 0.0;
    double dirtyAt_ = -1.0;
    double restartAt_ = -1.0;
    std::string audioError_;
    std::string toast_;
    double toastUntil_ = 0.0;
    bool wizard_ = false;
    int wizStep_ = 0;
    bool calibPopup_ = false;
    bool calibDone_ = false;
    uint32_t calibGen_ = 0;  // the measurement this popup started
    CalibrationResult lastCal_;
    Hotkey* capTarget_ = nullptr;
    char nameBuf_[64] = {0};
    std::string pendingDeleteId_;  // user preset waiting for delete confirmation
    bool settingsLoaded_ = false;
    bool configNoticeDismissed_ = false;
    float meterIn_ = -120.0f, meterOut_ = -120.0f;
    double gateMeasureUntil_ = 0.0;
    float gateMeasureMax_ = -120.0f;
    bool autostart_ = false;
    bool confirmReset_ = false;
    std::string deviceNotice_;
    bool calibNotice_ = false;       // old measurement was discarded: ask for a new one
    bool monWarnDismissed_ = false;  // "monitor is on loudspeakers" banner closed this session
    DiagSummary diag_;
    bool diagShown_ = false;
};

}  // namespace qs
