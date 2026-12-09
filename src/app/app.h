// Application state + Dear ImGui user interface.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "ai_bridge.h"
#include "ai_runtime.h"
#include "audio_engine.h"
#include "config.h"
#include "diagnostics.h"
#include "hotkeys.h"
#include "link_status.h"
#include "app/link_monitor.h"
#include "version.h"  // generated from src/app/version.h.in

struct ImFont;

namespace qs {

extern bool gZh;
inline const char* TR(const char* zh, const char* en) { return gZh ? zh : en; }

constexpr const char* kAppVersion = QS_VERSION_STRING;

// Tray menu / window commands
enum TrayCmd : int { kTrayShow = 1, kTrayToggleVoice, kTrayToggleMute, kTrayExit };

// Main tabs, in display order.
enum Tab : int { kTabVoice = 0, kTabAi, kTabEffects, kTabNoise, kTabSound, kTabDevices, kTabHotkeys, kTabSettings, kTabCount };

class App {
public:
    ~App();  // aiShutdown(): the AI worker must be gone before the audio engine is destroyed
    // Reads QianSheng.json once (main_win needs size + language before the window exists).
    void loadSettingsOnce();
    bool init(void* hwnd, float dpiScale, bool fontHasCjk);
    bool shutdown(bool save = true);
    void frame();             // builds the ImGui UI for one frame
    void tick(double now);    // housekeeping; called even while hidden
    void onHotkey(int code);
    void onTrayCommand(int cmd);
    void onResize(int w, int h);
    void onDpiChanged(float newDpi);
    bool closeToTray() const { return s.closeToTray; }
    bool voiceOn() const { return s.params.voiceOn; }
    bool muted() const { return audio.muted(); }
    void markTrayHintShown() { s.trayHintShown = true; markDirty(); }
    bool trayHintShown() const { return s.trayHintShown; }
    bool saveNow();
    bool wantsFastRedraw() const;
    void requestTab(int t) { requestTab_ = t; }
    void setWizard(bool on) { wizard_ = on; wizStep_ = 0; if (!on) s.firstRunDone = true; }
#ifdef QS_UI_PREVIEW
    // Screenshots: what init() does, minus audio devices and global hotkeys.
    void initPreview(float dpiScale, bool fontHasCjk);
    void debugWizardStep(int st) { wizard_ = true; wizStep_ = st; }
    void debugCalibrate() { startCalibration(); }
    bool debugCalibrating() const { return calibPopup_ && !calibDone_; }
    void debugCloseCalibration() { calibPopup_ = false; }
    void debugSaveFailure() {
        saveError_ = TR("⚠ 设置保存失败：QianSheng.json。本次修改仍在内存中，重启前请检查配置文件夹权限和磁盘空间，然后重试。",
                        "⚠ Could not save settings: QianSheng.json. Changes remain in memory; check folder permissions and disk space, then retry before restarting.");
    }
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
    void makeDiagnosticsBundle();  // zips system/device/link/AI state + settings for support (no recordings, no models)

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

    // link chain bar (chain_bar.cpp)
    void chainTick(double now);
    void drawChainBar();
    void drawLinkCheck();
    std::vector<LinkNodeStatus> linkNodes(const LinkSnapshot& snap) const;

    // AI voice (ai_page.cpp)
    void aiInit();
    void aiShutdown();
    void aiTick();
    void aiRefresh();                 // paths + voice library
    void aiApply();                   // start/stop/restart the worker to match s.ai
    void aiPushParams();
    float aiPitch() const;            // semitones actually sent to the worker
    const AiModelInfo* aiCurrentModel() const;
    std::string aiBlockedReason() const;  // why the AI voice cannot run ("" = it can)
    void aiStartTask(AiTask::Kind kind);
    void aiOnTaskFinished();
    void drawAiTab();
    void drawAiBanner();
    void drawAiLiveCard();
    void drawAiLibraryCard();
    void drawAiTrainCard();
    void drawAiEnvCard();
    void drawAiImportPopup();

    // One-click A/B preview (preview_ui.cpp): record the last 5 s of microphone input, render it
    // with the built-in DSP voice on a worker thread, play original -> processed on the monitor.
    enum class PvState : int { Idle = 0, Recording, Rendering, Playing };
    void previewTick(double now);
    void previewStartRecording();   // Idle/Playing -> Recording (needs running audio)
    void previewStop();             // stop playback, keep the recording
    void previewParamsChanged();    // a preset/parameter change: re-render what we recorded
    void previewSubmitRender();     // hand the recording + current params to the render worker
    void previewRenderLoop();       // worker thread
    void previewShutdown();         // stop playback and join the worker (idempotent)
    void previewRetire(const std::shared_ptr<const std::vector<float>>& buf);  // keep a replaced buffer alive for the mixer's fade
    void drawPreviewButton();       // top bar: Preview / Stop
    void drawPreviewStatus();       // top bar, second line: progress, level, A/B buttons, hints

    // widgets
    bool sliderRow(const char* id, const char* label, float* v, float lo, float hi, const char* fmt, float def,
                   const char* tip = nullptr, bool logScale = false);
    bool checkRow(const char* id, const char* label, bool* v, const char* tip = nullptr);
    bool effectHeader(const char* id, const char* label, bool* on, bool* changedOut = nullptr);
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
    std::string saveError_;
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
    std::string deviceNoticeLogged_;    // device notice already written to the log
    std::string crashNotice_;          // crash dump (file name) the user has not acknowledged yet
    bool bundleShown_ = false;          // a diagnostics bundle was created this session
    unsigned statsUnderruns_ = 0;      // underrun counter at the last log line
    double statsCheckedAt_ = -1e9;     // when the audio counters were last read
    bool calibNotice_ = false;       // old measurement was discarded: ask for a new one
    bool monWarnDismissed_ = false;  // "monitor is on loudspeakers" banner closed this session
    double micPrivacyCheckedAt_ = -1e9;
    bool micPrivacyBlocked_ = false;
    DiagSummary diag_;
    bool diagShown_ = false;

    // AI voice
    AiVoiceClient ai_;
    AiTask aiTask_;                   // one background tool at a time (check, setup, training, import)
    bool aiTaskHandled_ = true;
    AiPaths aiPaths_;
    AiDoctorReport aiDoctor_;
    std::vector<AiModelInfo> aiModels_;
    bool aiAttached_ = false;         // ai_ is the engine's voice (silence unless the worker is ready)
    std::string aiRunningKey_;        // model + stream settings the worker was started with
    float aiPushedPitch_ = 1e9f;
    bool aiTabSeen_ = false;
    std::string aiPendingDelete_;     // model folder waiting for delete confirmation
    std::string aiTrainData_;
    char aiTrainName_[128] = {0};
    int aiTrainLevel_ = 0;            // 0 automatic, 1 quick, 2 standard, 3 fine
    bool aiTrainConsent_ = false;
    std::string aiTrainedName_;       // select this voice when the training ends
    std::string aiImportPth_, aiImportIndex_;
    char aiImportName_[128] = {0};
    bool aiImportConsent_ = false;
    const char* aiOpenPopup_ = nullptr;  // modal to open at the tab's ID level this frame
    char aiRootBuf_[512] = {0};
    std::string aiNotice_;            // outcome of the last finished task
    bool aiNoticeError_ = false;
    int aiLogState_ = -1;              // ai_.status() state/errorCode/stalled at the last log line
    bool aiLogStalled_ = false;
    std::string aiLogError_;

    // device self-healing (device_health.h): a device that vanished from the list while its
    // stream keeps running must not stay silent, and a failed restart must not hammer the engine.
    double deviceCheckedAt_ = -1e9;  // when the open devices were last compared with the device list
    int deviceMissing_ = 0;          // consecutive checks that found an open device gone
    int restartAttempts_ = 0;        // automatic restarts since the audio last ran for 30 s
    double runningSince_ = -1.0;     // when the audio started running (continuous), -1 = not running

    // one-click A/B preview (preview_ui.cpp)
    PvState pvState_ = PvState::Idle;
    double pvRecordStart_ = 0.0;     // when the current recording started
    bool pvFinishNow_ = false;       // Stop pressed after the minimum length: take the tap now
    bool pvHasRecording_ = false;    // a recording exists, so parameter changes can re-render it
    std::shared_ptr<const std::vector<float>> pvOrig_, pvProcessed_;
    // Buffers the mixer may still be fading out (10 ms): freed a moment after they were replaced.
    std::vector<std::pair<double, std::shared_ptr<const std::vector<float>>>> pvRetired_;
    int pvSource_ = 0;               // what is playing: 0 original, 1 processed
    bool pvParamsDirty_ = false;     // params changed since the last render request
    double pvParamsChangedAt_ = -1e9;
    double pvRenderSeconds_ = 0.0;   // wall time of the last render (log only)
    // render worker: one request slot, only the newest request is kept
    std::thread pvThread_;
    std::mutex pvMutex_;
    std::condition_variable pvCv_;
    bool pvQuit_ = false, pvRequest_ = false;
    uint64_t pvReqGen_ = 0, pvDoneGen_ = 0;   // generation of the newest request / of the finished result
    std::shared_ptr<const std::vector<float>> pvReqInput_, pvResult_;
    VoiceParams pvReqParams_;
    float pvReqF0_ = 0.0f;
    bool pvReqLowLatency_ = false, pvReqDenoise_ = true;

    // link chain
    LinkMonitor chain_;            // who is listening to the changed voice; polls on its own thread
    std::string chainDevice_;      // playback device the monitor was last told about
    std::string chainLogKey_;      // endpoint + sorted listener names at the last log line
    bool chainLogged_ = false;    // the first snapshot is logged too (the baseline for "nobody is listening")
};

}  // namespace qs
