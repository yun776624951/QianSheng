// Device layer: microphone -> VoiceEngine -> virtual cable (+ optional monitor).
// Uses miniaudio (WASAPI shared mode on Windows). Everything public is called from
// the UI thread; the audio callbacks only touch lock-free state (plus try_lock).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "../dsp/voice_engine.h"
#include "soundboard.h"

namespace qs {

struct AudioDeviceInfo {
    std::string name;
    bool isDefault = false;
    bool virtualCable = false;  // playback side of a virtual cable, e.g. "CABLE Input"
    bool loopbackRisk = false;  // capture side of a virtual cable / stereo mix: feedback risk
    bool handsFree = false;     // Bluetooth hands-free (narrow-band) microphone
    bool headphones = false;    // name looks like headphones / a headset
    bool speakers = false;      // name looks like loudspeakers (monitoring there feeds back into the mic)
};

// One 10 ms-ish analysis frame recorded by the diagnostics recorder.
struct DiagFrame {
    float inDb = -120.0f, outDb = -120.0f, inF0 = 0.0f, outF0 = 0.0f, vad = 0.0f;
    unsigned char voiced = 0, gate = 0;
};
struct DiagCapture {
    std::vector<float> mic;   // raw microphone, 48 kHz, interleaved micChannels (1, or the first 2 of an array)
    int micChannels = 1;
    int deviceChannels = 1, usedChannel = 0;  // microphone channel count and the one in use
    float channelCorr = 0.0f;                 // ch0/ch1 correlation (-1 = anti-phase array)
    std::vector<float> out;   // what was sent to the output device
    std::vector<DiagFrame> frames;
    std::vector<int> frameLens;  // samples per frame (host block sizes)
};

struct AudioConfig {
    std::string input, output, monitor;  // device names, "" = follow the Windows default device
    // false = do not open a main output at all (no virtual cable installed: the changed voice
    // must not go to the loudspeakers; the monitor is the only way to preview it)
    bool mainOutputEnabled = true;
    bool monitorOn = false;
    float monitorVolume = 0.8f;
    bool lowLatency = false;
    bool denoise = true;
};

struct MeterSnapshot {
    float inDb = -120.0f, outDb = -120.0f;
    float inF0 = 0.0f, outF0 = 0.0f, medianF0 = 0.0f, vad = 0.0f;
    bool gateOpen = false, voiced = false, outputOpen = true;
    float cpu = 0.0f;           // fraction of the real-time budget used by the audio callback
    float latencyMs = 0.0f;     // estimated microphone-to-output latency
    float engineLatencyMs = 0.0f;
    float jitterMs = 0.0f;      // current size of the adaptive jitter buffer
    unsigned underruns = 0;
    bool running = false;
    float silentSeconds = 0.0f; // capture delivered pure digital silence for this long
};

class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();

    bool initContext(std::string& error);
    void refreshDevices();
    const std::vector<AudioDeviceInfo>& captureDevices() const;
    const std::vector<AudioDeviceInfo>& playbackDevices() const;
    std::string defaultCaptureName() const;   // a safe microphone: the default unless it is a loopback device
    std::string defaultPlaybackName() const;  // Windows default playback device ("" if unknown)
    std::string firstVirtualCable() const;    // "" if none installed
    bool defaultPlaybackIsVirtual() const;    // Windows default output is a virtual cable (VB-CABLE install side effect)
    bool defaultCaptureIsRisky() const;       // Windows default input is a cable / stereo mix
    std::string bestRealPlayback() const;     // a real output device, headphones first
    // Devices actually opened by the last start() ("follow default" resolved).
    std::string activeInput() const;
    std::string activeOutput() const;
    std::string activeMonitor() const;
    bool monitorFollowsDefault() const;
    // True once after Windows switched a "follow default" stream to another device.
    bool consumeRerouted();
    std::string formatReport() const;  // negotiated device formats (diagnostics)

    bool start(const AudioConfig& cfg, std::string& error);
    void stop();
    bool running() const;
    bool mainOutputOpen() const;   // false when started without a main output
    bool monitorFailed() const;    // the monitor was requested but its device could not be opened/started
    const AudioConfig& config() const;
    std::string backendName() const;

    void setParams(const VoiceParams& p);
    void setUserF0(float hz);
    void setMuted(bool m);
    bool muted() const;
    void setPttEnabled(bool e);
    void setPttHeld(bool held);  // safe from any thread
    void setMonitorVolume(float v);
    Soundboard& soundboard();
    // The AI voice (or nullptr for the built-in PSOLA voice); see VoiceEngine::setExternalVoice.
    // Survives device restarts. Detaching does not wait for a running callback: the external
    // voice must tolerate one more process() call (AiVoiceClient::stop handles that).
    void setExternalVoice(ExternalVoice* v);

    // Voice measurement. start returns a generation; only that generation's result is ever
    // reported back (see calibration_channel.h).
    uint32_t startCalibration(float voicedSeconds);
    void cancelCalibration();
    bool calibrationPending(uint32_t gen) const;
    bool calibrationResult(uint32_t gen, CalibrationResult& out) const;
    float calibrationProgress() const;
    bool calibrating() const;  // the audio thread is measuring right now (display only)

    MeterSnapshot meters() const;
    // Copies up to maxN recent pitch values (10 ms each, oldest first). Returns count.
    int pitchHistory(float* in, float* out, int maxN) const;
    // True once after a device disappeared / stopped unexpectedly.
    bool consumeDeviceLost();

    // Diagnostics: record raw mic + output + per-frame analysis for `seconds`.
    bool startDiagnostics(float seconds);
    bool diagnosticsRunning() const;
    float diagnosticsProgress() const;
    bool takeDiagnostics(DiagCapture& out);  // true once, when a finished recording is available

    // Preview (F1): the last `seconds` of microphone input, in memory only. False when not running.
    bool takeTap(std::vector<float>& out, double seconds);
    // Starts A/B playback through the monitor device: original first. Opens the monitor device for the
    // preview when monitoring is off, and closes it again afterwards. False when no playback device could be opened.
    bool startPreview(const std::vector<float>& original, const std::vector<float>& processed);
    void setPreviewProcessed(const std::vector<float>& processed);  // same length as the original
    void selectPreviewSource(int which);                            // 0 original, 1 processed; keeps the position
    void stopPreview();
    bool previewPlaying() const;                                    // true while the mixer is playing
    bool previewActive() const;                                     // true from startPreview until the fade-out finished
    float previewProgress() const;                                  // 0..1 within the current source
    void pollPreview();                                             // closes a preview-only monitor device once playback ended

#ifdef QS_UI_PREVIEW
    void setTestInput(const std::vector<float>& mono48k);  // replaces the microphone (tests only)
#endif
    struct Impl;

private:
    std::unique_ptr<Impl> d_;
};

}  // namespace qs
