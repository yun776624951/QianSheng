#include "audio_engine.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include "../../third_party/miniaudio.h"
#include "calibration_channel.h"
#include "channel_picker.h"
#include "preview.h"
#include "ring_buffer.h"

namespace qs {

namespace {

std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
bool has(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }

AudioDeviceInfo classify(const ma_device_info& mi, bool capture) {
    AudioDeviceInfo d;
    d.name = mi.name;
    d.isDefault = mi.isDefault != 0;
    const std::string n = lower(d.name);
    const bool vac = has(n, "virtual audio cable") || has(n, "line 1 (") || has(n, "vb-audio") || has(n, "voicemeeter") ||
                     has(n, "hi-fi cable") || has(n, "cable input") || has(n, "cable output");
    // 耳机 / 耳麦 / 扬声器
    d.headphones = has(n, "headphone") || has(n, "headset") || has(n, "earphone") || has(n, "earbud") || has(n, "airpods") ||
                   has(n, "\xe8\x80\xb3\xe6\x9c\xba") || has(n, "\xe8\x80\xb3\xe9\xba\xa6");
    d.speakers = !d.headphones && !vac && (has(n, "speaker") || has(n, "\xe6\x89\xac\xe5\xa3\xb0\xe5\x99\xa8"));
    if (capture) {
        d.loopbackRisk = vac || has(n, "stereo mix") || has(n, "\xe7\xab\x8b\xe4\xbd\x93\xe5\xa3\xb0\xe6\xb7\xb7\xe9\x9f\xb3");  // 立体声混音
        d.handsFree = has(n, "hands-free") || has(n, "hands free") || has(n, "ag audio") || has(n, "\xe5\x85\x8d\xe6\x8f\x90");  // 免提
    } else {
        d.virtualCable = vac;
    }
    return d;
}

constexpr std::size_t kPvSeconds = 5;  // length of a preview take (and of the input tap)
constexpr int kPvSlots = 3;              // processed buffers kept alive for the mixer's cross-fades

const ma_device_id* findId(const std::vector<ma_device_info>& v, const std::string& name) {
    if (name.empty()) return nullptr;
    for (const auto& i : v) if (name == i.name) return &i.id;
    return nullptr;
}

// The monitor device: the configured one, else the Windows default - except when that default is
// a virtual cable: then a real device is picked explicitly. `follows` = the stream follows the default.
const ma_device_id* monitorDeviceId(const AudioEngine& e, const std::vector<ma_device_info>& playInfo, const std::string& name,
                                    bool& follows) {
    const ma_device_id* id = findId(playInfo, name);
    follows = id == nullptr;
    if (!id && e.defaultPlaybackIsVirtual()) {
        id = findId(playInfo, e.bestRealPlayback());
        follows = false;
    }
    return id;
}

}  // namespace

struct AudioEngine::Impl {
    ma_context ctx{};
    bool ctxOk = false;
    std::vector<ma_device_info> capInfo, playInfo;
    std::vector<AudioDeviceInfo> caps, plays;

    ma_device cap{}, mainOut{}, mon{};
    bool capOk = false, mainOk = false, monOk = false;
    bool monFailed = false;  // monitor requested but its device failed (UI thread only)
    std::atomic<bool> stopping{false};
    bool isRunning = false;
    AudioConfig cfg;
    int capPeriod = 480, playPeriod = 480;

    VoiceEngine engine;
    SpscRing ringMain, ringMon;
    DriftReader readMain, readMon;
    Soundboard sb;
    std::vector<float> outBuf, sfxBuf;

    std::mutex paramMtx;
    VoiceParams pending;
    std::atomic<uint32_t> paramVer{1};
    uint32_t appliedVer = 0;
    std::atomic<float> userF0{0.0f};
    float appliedUserF0 = -1.0f;

    std::atomic<bool> muted{false}, pttEnabled{false}, pttHeld{false};
    float outGateGain = 1.0f;
    std::atomic<float> monVol{0.8f};

    CalibrationChannel cal;

    std::atomic<float> mIn{-120}, mOut{-120}, mInF0{0}, mOutF0{0}, mMed{0}, mVad{0}, mCpu{0}, mSilent{0};
    std::atomic<bool> mGate{false}, mVoiced{false}, mOpen{true};
    double cpuAvg = 0.0;

    static constexpr int kHist = 512;
    std::array<std::atomic<float>, kHist> histIn{}, histOut{};
    std::atomic<uint32_t> histPos{0};
    // Multi-channel microphones (laptop arrays) are captured natively and reduced to the best
    // single channel: averaging can cancel the voice when the array's channels are in anti-phase.
    std::vector<float> monoIn;
    ChannelPicker picker;
    std::atomic<int> chCountPub{1}, chSelPub{0};
    std::atomic<float> chCorrPub{0.0f};

    std::atomic<bool> deviceLost{false}, rerouted{false};
    std::string actIn, actOut, actMon;
    bool monFollows = false;
    std::vector<float> zeros;

    // diagnostics recorder (buffers are only touched by the audio thread while diagActive)
    std::atomic<bool> diagActive{false}, diagDone{false};
    DiagCapture diag;
    size_t diagCap = 0, diagPos = 0;
    std::atomic<float> diagProgress{0.0f};

    // A/B preview (preview.h): the capture thread fills the tap, the monitor thread mixes the take
    // in, the UI thread owns the buffers and hands them to the mixer.
    InputTap tap;
    // The tap drops its oldest samples from the producer side when it is full, which would race
    // with take(): the capture thread must not write while the UI thread copies the take out.
    // Both sides store first and load second, so these need sequential consistency.
    std::atomic<bool> tapHold{false};  // UI thread: keep the capture thread off the tap
    std::atomic<bool> tapBusy{false};  // capture thread: inside the callback
    PreviewMixer mixer;
    std::vector<float> pvOrig, pvProc[kPvSlots];
    int pvSlot = 1;                      // next processed slot to write (UI thread)
    std::atomic<bool> pvActive{false};   // a take is wanted; the audio thread ends it at the last sample
    std::atomic<bool> pvAudible{false};  // audio thread: the fade back to the live monitor is still running
    bool pvOwnsMon = false;              // the monitor device was opened for the preview alone
    float pvMix_ = 0.0f;                 // audio thread only
#ifdef QS_UI_PREVIEW
    std::vector<float> testIn, testBuf;
    size_t testPos = 0;
#endif
};

namespace {

constexpr int kPvBlock = 2048;            // preview read chunk (stack buffer)
constexpr float kPvStep = 1.0f / 480.0f;  // 10 ms cross-fade at 48 kHz

void onNotification(const ma_device_notification* n) {
    auto* d = (AudioEngine::Impl*)n->pDevice->pUserData;
    if (!d) return;
    if (n->type == ma_device_notification_type_stopped && !d->stopping.load()) d->deviceLost.store(true);
    if (n->type == ma_device_notification_type_rerouted) d->rerouted.store(true);
}

void captureCallback(ma_device* dev, void*, const void* pInput, ma_uint32 frameCount) {
    auto* d = (AudioEngine::Impl*)dev->pUserData;
    if (!d || !pInput) return;
    d->tapBusy.store(true);
    const auto t0 = std::chrono::steady_clock::now();
    const float* raw = (const float*)pInput;
    const int ch = std::max(1, (int)dev->capture.channels);
    frameCount = std::min<ma_uint32>(frameCount, (ma_uint32)d->monoIn.size());
    const float* in = raw;
    if (ch > 1) {
        d->picker.process(raw, ch, (int)frameCount, d->monoIn.data());
        in = d->monoIn.data();
        d->chSelPub.store(d->picker.selected(), std::memory_order_relaxed);
        d->chCorrPub.store(d->picker.correlation(), std::memory_order_relaxed);
    }
    d->chCountPub.store(ch, std::memory_order_relaxed);
    bool rawMulti = ch > 1;
#ifdef QS_UI_PREVIEW
    if (!d->testIn.empty()) {
        rawMulti = false;
        d->testBuf.resize(frameCount);
        for (ma_uint32 i = 0; i < frameCount; ++i) { d->testBuf[i] = d->testIn[d->testPos]; d->testPos = (d->testPos + 1) % d->testIn.size(); }
        in = d->testBuf.data();
    }
#endif

    const uint32_t v = d->paramVer.load(std::memory_order_acquire);
    if (v != d->appliedVer && d->paramMtx.try_lock()) {
        const VoiceParams p = d->pending;
        d->paramMtx.unlock();
        d->engine.setParams(p);
        d->appliedVer = v;
    }
    const float uf = d->userF0.load();
    if (uf != d->appliedUserF0) { d->engine.setUserF0(uf); d->appliedUserF0 = uf; }
    d->cal.beginBlock(d->engine);
    // Silence both outputs while measuring so speaker playback cannot bias the microphone.
    const bool measuring = d->cal.audioMeasuring(d->engine);

    bool allZero = true;
    ma_uint32 off = 0;
    const float kGateStep = 1.0f / (0.006f * 48000.0f);
    while (off < frameCount) {
        const int n = (int)std::min<ma_uint32>(frameCount - off, (ma_uint32)d->outBuf.size());
        for (int i = 0; i < n && allZero; ++i) if (in[off + (ma_uint32)i] != 0.0f) allZero = false;
        if (!d->tapHold.load()) d->tap.write(in + off, (size_t)n);  // rolling copy for the preview: memory only, lock-free
        const bool sfx = d->sb.render(d->sfxBuf.data(), n);
        d->engine.process(in + off, d->outBuf.data(), n, sfx ? d->sfxBuf.data() : nullptr);
        const bool open = !d->muted.load(std::memory_order_relaxed) &&
                          (!d->pttEnabled.load(std::memory_order_relaxed) || d->pttHeld.load(std::memory_order_relaxed));
        const float target = open ? 1.0f : 0.0f;
        float g = d->outGateGain;
        for (int i = 0; i < n; ++i) {
            if (g < target) g = std::min(target, g + kGateStep);
            else if (g > target) g = std::max(target, g - kGateStep);
            d->outBuf[(size_t)i] *= g;
        }
        d->outGateGain = g;
        if (d->mainOk) d->ringMain.write(measuring ? d->zeros.data() : d->outBuf.data(), (size_t)n);
        if (d->monOk) d->ringMon.write(measuring ? d->zeros.data() : d->outBuf.data(), (size_t)n);
        if (d->diagActive.load(std::memory_order_acquire)) {
            const size_t room = d->diagCap - d->diagPos;
            const size_t k = std::min(room, (size_t)n);
            const int mc = d->diag.micChannels;
            float* dst = d->diag.mic.data() + d->diagPos * (size_t)mc;
            for (size_t i = 0; i < k; ++i) {
                if (mc == 1) {
                    dst[i] = in[off + i];
                } else {
                    // raw microphone channels 0 and 1 (before channel selection)
                    const size_t fi = (size_t)(off + (ma_uint32)i);
                    dst[2 * i] = rawMulti ? raw[fi * (size_t)ch] : in[fi];
                    dst[2 * i + 1] = rawMulti ? raw[fi * (size_t)ch + 1] : in[fi];
                }
            }
            std::memcpy(d->diag.out.data() + d->diagPos, d->outBuf.data(), k * sizeof(float));
            d->diagPos += k;
        }
        off += (ma_uint32)n;
    }

    const EngineMeters& m = d->engine.meters();
    d->mIn.store(m.inPeakDb);
    d->mOut.store(m.outPeakDb);
    d->mInF0.store(m.inF0);
    d->mOutF0.store(m.outF0);
    d->mMed.store(m.medianF0);
    d->mVad.store(m.vad);
    d->mGate.store(m.gateOpen);
    d->mVoiced.store(m.voiced);
    d->mOpen.store(d->outGateGain > 0.5f);
    const float blockSec = (float)frameCount / 48000.0f;
    d->mSilent.store(allZero ? d->mSilent.load() + blockSec : 0.0f);
    const uint32_t hp = d->histPos.load(std::memory_order_relaxed);
    d->histIn[hp % AudioEngine::Impl::kHist].store(m.inF0);
    d->histOut[hp % AudioEngine::Impl::kHist].store(m.outF0);
    d->histPos.store(hp + 1, std::memory_order_release);

    if (d->diagActive.load(std::memory_order_acquire)) {
        if (d->diag.frames.size() < d->diag.frames.capacity()) {
            DiagFrame f;
            f.inDb = m.inPeakDb;
            f.outDb = m.outPeakDb;
            f.inF0 = m.inF0;
            f.outF0 = m.outF0;
            f.vad = m.vad;
            f.voiced = m.voiced ? 1 : 0;
            f.gate = m.gateOpen ? 1 : 0;
            d->diag.frames.push_back(f);  // capacity reserved: no allocation
            d->diag.frameLens.push_back((int)frameCount);
        }
        d->diagProgress.store((float)d->diagPos / (float)std::max<size_t>(1, d->diagCap));
        if (d->diagPos >= d->diagCap) {
            d->diagActive.store(false, std::memory_order_release);
            d->diagDone.store(true, std::memory_order_release);
        }
    }

    d->cal.endBlock(d->engine);

    const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    d->cpuAvg += 0.05 * (dt / std::max(1e-6, (double)blockSec) - d->cpuAvg);
    d->mCpu.store((float)d->cpuAvg);
    d->tapBusy.store(false);
}

void playbackCallback(ma_device* dev, void* pOutput, const void*, ma_uint32 frameCount) {
    auto* d = (AudioEngine::Impl*)dev->pUserData;
    float* out = (float*)pOutput;
    if (!d || !out) return;
    const int ch = (int)dev->playback.channels;
    if (dev == &d->mainOut) {
        d->readMain.read(out, (int)frameCount, ch, 1.0f);
    } else {
        const float monVol = d->monVol.load(std::memory_order_relaxed);
        d->readMon.read(out, (int)frameCount, ch, monVol);
        // A/B preview: cross-fade (10 ms each way) between the live monitor and the recorded take.
        // Nothing at all happens while no take is active and the fade-out is over, so live
        // monitoring stays bit-identical.
        if (!d->pvActive.load(std::memory_order_acquire) && d->pvMix_ <= 0.0f) return;
        float buf[kPvBlock];
        const int n = (int)frameCount;
        for (int done = 0; done < n;) {
            const int k = std::min(n - done, (int)kPvBlock);
            std::memset(buf, 0, sizeof(float) * (size_t)k);  // read() may return false without writing
            if (!d->mixer.read(buf, k, monVol)) d->pvActive.store(false, std::memory_order_release);  // take is over
            const bool rising = d->pvActive.load(std::memory_order_acquire);
            float mix = d->pvMix_;
            for (int i = 0; i < k; ++i) {
                mix = rising ? std::min(1.0f, mix + kPvStep) : std::max(0.0f, mix - kPvStep);
                const float live = 1.0f - mix, take = buf[i] * mix;
                float* f = out + (size_t)(done + i) * (size_t)ch;
                for (int c = 0; c < ch; ++c) f[c] = f[c] * live + take;
            }
            d->pvMix_ = mix;
            done += k;
        }
        d->pvAudible.store(d->pvMix_ > 0.0f, std::memory_order_relaxed);
    }
}

// Playback device configuration, shared by the live monitor and the preview-only monitor.
ma_device_config playConfig(AudioEngine::Impl* d, const ma_device_id* id) {
    ma_device_config c = ma_device_config_init(ma_device_type_playback);
    c.playback.pDeviceID = id;
    c.playback.format = ma_format_f32;
    c.playback.channels = 2;
    c.playback.shareMode = ma_share_mode_shared;
    c.sampleRate = 48000;
    c.periodSizeInFrames = (ma_uint32)d->playPeriod;
    c.performanceProfile = ma_performance_profile_low_latency;
    // Keep Windows IAudioClient3 low-latency shared mode active on 44.1 kHz hardware devices
    // (AUTOCONVERTPCM forces WASAPI back to legacy higher-latency buffering).
    c.wasapi.noAutoConvertSRC = MA_TRUE;
    c.dataCallback = playbackCallback;
    c.notificationCallback = onNotification;
    c.pUserData = d;
    c.noPreSilencedOutputBuffer = MA_TRUE;
    return c;
}

}  // namespace

AudioEngine::AudioEngine() : d_(new Impl) {
    d_->outBuf.assign(4096, 0.0f);
    d_->sfxBuf.assign(4096, 0.0f);
    d_->zeros.assign(4096, 0.0f);
    d_->monoIn.assign(1 << 17, 0.0f);
    // The mixer keeps raw pointers into these: reserving the take length (5 s) means a new take
    // or re-render never reallocates underneath the audio thread.
    d_->pvOrig.reserve(kPvSeconds * 48000);
    for (auto& b : d_->pvProc) b.reserve(kPvSeconds * 48000);
}

AudioEngine::~AudioEngine() {
    stop();
    if (d_->ctxOk) ma_context_uninit(&d_->ctx);
}

bool AudioEngine::initContext(std::string& error) {
    if (d_->ctxOk) return true;
    ma_context_config cc = ma_context_config_init();
#ifdef _WIN32
    ma_backend backends[] = {ma_backend_wasapi, ma_backend_dsound, ma_backend_winmm};
    const ma_uint32 nb = 3;
#else
    // Non-Windows builds exist only for automated tests: simulated devices.
    ma_backend backends[] = {ma_backend_null};
    const ma_uint32 nb = 1;
#endif
    if (ma_context_init(backends, nb, &cc, &d_->ctx) != MA_SUCCESS) {
        error = "ma_context_init failed";
        return false;
    }
    d_->ctxOk = true;
    refreshDevices();
    return true;
}

void AudioEngine::refreshDevices() {
    if (!d_->ctxOk) return;
    ma_device_info *pPlay = nullptr, *pCap = nullptr;
    ma_uint32 nPlay = 0, nCap = 0;
    d_->caps.clear();
    d_->plays.clear();
    d_->capInfo.clear();
    d_->playInfo.clear();
    if (ma_context_get_devices(&d_->ctx, &pPlay, &nPlay, &pCap, &nCap) != MA_SUCCESS) return;
    for (ma_uint32 i = 0; i < nCap; ++i) { d_->capInfo.push_back(pCap[i]); d_->caps.push_back(classify(pCap[i], true)); }
    for (ma_uint32 i = 0; i < nPlay; ++i) { d_->playInfo.push_back(pPlay[i]); d_->plays.push_back(classify(pPlay[i], false)); }
}

const std::vector<AudioDeviceInfo>& AudioEngine::captureDevices() const { return d_->caps; }
const std::vector<AudioDeviceInfo>& AudioEngine::playbackDevices() const { return d_->plays; }

std::string AudioEngine::defaultCaptureName() const {
    for (const auto& c : d_->caps) if (c.isDefault && !c.loopbackRisk) return c.name;
    for (const auto& c : d_->caps) if (!c.loopbackRisk) return c.name;
    return "";
}
std::string AudioEngine::defaultPlaybackName() const {
    for (const auto& p : d_->plays) if (p.isDefault) return p.name;
    return "";
}
std::string AudioEngine::firstVirtualCable() const {
    // Prefer VB-CABLE's "CABLE Input", then anything else that looks like a cable.
    for (const auto& p : d_->plays) if (p.virtualCable && lower(p.name).find("cable input") != std::string::npos) return p.name;
    for (const auto& p : d_->plays) if (p.virtualCable) return p.name;
    return "";
}
bool AudioEngine::defaultPlaybackIsVirtual() const {
    for (const auto& p : d_->plays) if (p.isDefault) return p.virtualCable;
    return false;
}
bool AudioEngine::defaultCaptureIsRisky() const {
    for (const auto& c : d_->caps) if (c.isDefault) return c.loopbackRisk;
    return false;
}
std::string AudioEngine::bestRealPlayback() const {
    for (const auto& p : d_->plays) if (!p.virtualCable && p.headphones) return p.name;
    for (const auto& p : d_->plays) if (!p.virtualCable && !p.speakers) return p.name;
    for (const auto& p : d_->plays) if (!p.virtualCable) return p.name;
    return "";
}
std::string AudioEngine::activeInput() const { return d_->actIn; }
std::string AudioEngine::activeOutput() const { return d_->actOut; }
std::string AudioEngine::activeMonitor() const { return d_->actMon; }
bool AudioEngine::monitorFollowsDefault() const { return d_->monFollows; }
bool AudioEngine::consumeRerouted() {
    if (!d_->rerouted.exchange(false)) return false;
    // names of "follow default" streams changed underneath us
    if (d_->capOk) d_->actIn = d_->cap.capture.name;
    if (d_->mainOk) d_->actOut = d_->mainOut.playback.name;
    if (d_->monOk) d_->actMon = d_->mon.playback.name;
    return true;
}

std::string AudioEngine::formatReport() const {
    const Impl& d = *d_;
    auto fmtName = [](ma_format f) {
        switch (f) {
            case ma_format_u8: return "u8";
            case ma_format_s16: return "s16";
            case ma_format_s24: return "s24";
            case ma_format_s32: return "s32";
            case ma_format_f32: return "f32";
            default: return "?";
        }
    };
    std::string r;
    char b[512];
    if (d.capOk) {
        std::snprintf(b, sizeof b, "capture : %s | device %s %u ch %u Hz, period %u x %u | app f32 %u ch 48000 Hz\n", d.cap.capture.name,
                      fmtName(d.cap.capture.internalFormat), d.cap.capture.internalChannels, d.cap.capture.internalSampleRate,
                      d.cap.capture.internalPeriodSizeInFrames, d.cap.capture.internalPeriods, d.cap.capture.channels);
        r += b;
    }
    if (d.mainOk) {
        std::snprintf(b, sizeof b, "output  : %s | device %s %u ch %u Hz, period %u x %u\n", d.mainOut.playback.name,
                      fmtName(d.mainOut.playback.internalFormat), d.mainOut.playback.internalChannels, d.mainOut.playback.internalSampleRate,
                      d.mainOut.playback.internalPeriodSizeInFrames, d.mainOut.playback.internalPeriods);
        r += b;
    }
    if (d.monOk) {
        std::snprintf(b, sizeof b, "monitor : %s%s | device %s %u ch %u Hz, period %u x %u\n", d.mon.playback.name, d.monFollows ? " (follows default)" : "",
                      fmtName(d.mon.playback.internalFormat), d.mon.playback.internalChannels, d.mon.playback.internalSampleRate,
                      d.mon.playback.internalPeriodSizeInFrames, d.mon.playback.internalPeriods);
        r += b;
    }
    std::snprintf(b, sizeof b, "mic channels: %d, using channel %d, ch0/ch1 correlation %.2f\n", d.chCountPub.load(), d.chSelPub.load(), d.chCorrPub.load());
    r += b;
    std::snprintf(b, sizeof b, "periods : capture %d, playback %d, jitter target %d, underruns %u, skips %u\n", d.capPeriod, d.playPeriod,
                  d.readMain.target(), d.readMain.underruns(), d.readMain.skips());
    r += b;
    return r;
}

bool AudioEngine::running() const { return d_->isRunning; }
bool AudioEngine::mainOutputOpen() const { return d_->mainOk; }
bool AudioEngine::monitorFailed() const { return d_->monFailed; }
const AudioConfig& AudioEngine::config() const { return d_->cfg; }
std::string AudioEngine::backendName() const { return d_->ctxOk ? ma_get_backend_name(d_->ctx.backend) : "none"; }

void AudioEngine::stop() {
    Impl& d = *d_;
    // A take must not outlive the devices: end the preview before anything is closed.
    d.pvActive.store(false, std::memory_order_release);
    d.mixer.stop();
    if (d.pvOwnsMon) { d.pvOwnsMon = false; d.actMon.clear(); }
    d.stopping.store(true);
    if (d.capOk) { ma_device_uninit(&d.cap); d.capOk = false; }
    if (d.mainOk) { ma_device_uninit(&d.mainOut); d.mainOk = false; }
    if (d.monOk) { ma_device_uninit(&d.mon); d.monOk = false; }
    d.pvMix_ = 0.0f;  // no callback can run any more: there is nothing left to fade
    d.tapHold.store(false);
    d.pvAudible.store(false, std::memory_order_relaxed);
    d.cal.abandon(d.engine);  // no callback can run now: an unfinished measurement is reported as failed
    d.isRunning = false;
    d.stopping.store(false);
    if (d.diagActive.exchange(false)) d.diagDone.store(true);  // keep what was recorded so far
}

bool AudioEngine::start(const AudioConfig& cfg, std::string& error) {
    stop();
    Impl& d = *d_;
    if (!d.ctxOk) { error = "no audio context"; return false; }
    d.cfg = cfg;
    // "" = follow the Windows default device (miniaudio re-routes automatically when it changes),
    // except when the default is a virtual cable: then a real device is picked explicitly.
    const ma_device_id* inId = findId(d.capInfo, cfg.input);
    if (!inId && defaultCaptureIsRisky()) inId = findId(d.capInfo, defaultCaptureName());
    const ma_device_id* outId = findId(d.playInfo, cfg.output);
    const ma_device_id* monId = monitorDeviceId(*this, d.playInfo, cfg.monitor, d.monFollows);

    // RNNoise wants 10 ms frames; only drop to 5 ms periods when it is off.
    d.capPeriod = (cfg.lowLatency && !cfg.denoise) ? 240 : 480;
    d.playPeriod = cfg.lowLatency ? 240 : 480;
    d.engine.prepare(d.capPeriod, cfg.lowLatency, cfg.denoise);
    {
        std::lock_guard<std::mutex> lk(d.paramMtx);
        VoiceParams p = d.pending;
        p.denoise = cfg.denoise;
        d.engine.setParams(p);
        d.appliedVer = d.paramVer.load();
    }
    d.engine.setUserF0(d.userF0.load());
    d.appliedUserF0 = d.userF0.load();
    d.outGateGain = 1.0f;
    d.ringMain.init(1 << 15);
    d.ringMon.init(1 << 15);
    d.tap.init((double)kPvSeconds);  // last 5 s of microphone input, for the preview
    // Start lean (one period + 3 ms); the reader grows it automatically if the system needs more.
    const int target = std::max(d.capPeriod, d.playPeriod) + 144;
    d.readMain.init(&d.ringMain, target, target + 4800);
    d.readMon.init(&d.ringMon, target, target + 4800);
    d.monVol.store(cfg.monitorVolume);
    d.cpuAvg = 0.0;
    d.deviceLost.store(false);
    d.picker.reset();

    // Without a virtual cable there is no main output at all: 1.0.1 sent the changed voice to the
    // default (usually loudspeaker) device, where the microphone picked it up again. The monitor
    // (headphones) is then the only way to preview it.
    if (cfg.mainOutputEnabled) {
        ma_device_config pc = playConfig(&d, outId);
        if (ma_device_init(&d.ctx, &pc, &d.mainOut) != MA_SUCCESS) { error = "output"; stop(); return false; }
        d.mainOk = true;
    }
    // Monitoring onto the device that already plays the main output would only double it.
    auto playName = [&](const ma_device_id* id) -> std::string {
        if (!id) return defaultPlaybackName();
        for (const auto& i : d.playInfo) if (&i.id == id) return i.name;
        return "";
    };
    const std::string outName = d.mainOk ? playName(outId) : std::string();
    d.monFailed = false;
    if (cfg.monitorOn && !(outName.size() && outName == playName(monId))) {
        ma_device_config mc = playConfig(&d, monId);
        if (ma_device_init(&d.ctx, &mc, &d.mon) == MA_SUCCESS) d.monOk = true;
        else d.monFailed = true;
    }
    ma_device_config cc = ma_device_config_init(ma_device_type_capture);
    cc.capture.pDeviceID = inId;
    cc.capture.format = ma_format_f32;
    cc.capture.channels = 0;  // native channel count; reduced to one channel in the callback
    cc.capture.shareMode = ma_share_mode_shared;
    cc.sampleRate = 48000;
    cc.periodSizeInFrames = (ma_uint32)d.capPeriod;
    cc.performanceProfile = ma_performance_profile_low_latency;
    cc.wasapi.noAutoConvertSRC = MA_TRUE;
    cc.dataCallback = captureCallback;
    cc.notificationCallback = onNotification;
    cc.pUserData = &d;
    if (ma_device_init(&d.ctx, &cc, &d.cap) != MA_SUCCESS) { error = "input"; stop(); return false; }
    d.capOk = true;

    if (d.mainOk && ma_device_start(&d.mainOut) != MA_SUCCESS) { error = "output-start"; stop(); return false; }
    if (d.monOk && ma_device_start(&d.mon) != MA_SUCCESS) {
        // a monitor problem must not take the main path down; report it instead
        d.stopping.store(true);  // this uninit is not a "device lost" event
        ma_device_uninit(&d.mon);
        d.stopping.store(false);
        d.monOk = false;
        d.monFailed = true;
    }
    if (ma_device_start(&d.cap) != MA_SUCCESS) { error = "input-start"; stop(); return false; }
    d.actIn = d.cap.capture.name;
    d.actOut = d.mainOk ? d.mainOut.playback.name : "";
    d.actMon = d.monOk ? d.mon.playback.name : "";
    d.rerouted.store(false);
    d.isRunning = true;
    return true;
}

void AudioEngine::setParams(const VoiceParams& p) {
    std::lock_guard<std::mutex> lk(d_->paramMtx);
    d_->pending = p;
    d_->paramVer.fetch_add(1, std::memory_order_release);
}
void AudioEngine::setUserF0(float hz) { d_->userF0.store(hz); }
void AudioEngine::setMuted(bool m) { d_->muted.store(m); }
bool AudioEngine::muted() const { return d_->muted.load(); }
void AudioEngine::setPttEnabled(bool e) { d_->pttEnabled.store(e); }
void AudioEngine::setPttHeld(bool h) { d_->pttHeld.store(h); }
void AudioEngine::setMonitorVolume(float v) { d_->monVol.store(v); }
Soundboard& AudioEngine::soundboard() { return d_->sb; }
void AudioEngine::setExternalVoice(ExternalVoice* v) { d_->engine.setExternalVoice(v); }

uint32_t AudioEngine::startCalibration(float voicedSeconds) { return d_->cal.start(voicedSeconds); }
void AudioEngine::cancelCalibration() { d_->cal.cancel(); }
bool AudioEngine::calibrationPending(uint32_t gen) const { return d_->cal.pending(gen); }
bool AudioEngine::calibrationResult(uint32_t gen, CalibrationResult& out) const { return d_->cal.result(gen, out); }
float AudioEngine::calibrationProgress() const { return d_->cal.progress(); }
bool AudioEngine::calibrating() const { return d_->cal.measuring(); }

MeterSnapshot AudioEngine::meters() const {
    const Impl& d = *d_;
    MeterSnapshot s;
    s.inDb = d.mIn.load();
    s.outDb = d.mOut.load();
    s.inF0 = d.mInF0.load();
    s.outF0 = d.mOutF0.load();
    s.medianF0 = d.mMed.load();
    s.vad = d.mVad.load();
    s.gateOpen = d.mGate.load();
    s.voiced = d.mVoiced.load();
    s.outputOpen = d.mOpen.load();
    s.cpu = d.mCpu.load();
    s.running = d.isRunning;
    s.silentSeconds = d.mSilent.load();
    // without a main output the monitor is the path that matters
    const DriftReader& r = d.mainOk || !d.monOk ? d.readMain : d.readMon;
    s.underruns = r.underruns();
    s.engineLatencyMs = d.engine.latencyMs();
    s.jitterMs = (float)r.target() / 48.0f;
    // mic period + engine + jitter buffer + output period (+ ~5 ms OS mixing, typical)
    s.latencyMs = (float)(d.capPeriod + d.engine.latencySamples() + r.target() + d.playPeriod) / 48.0f + 5.0f;
    return s;
}

int AudioEngine::pitchHistory(float* in, float* out, int maxN) const {
    const uint32_t end = d_->histPos.load(std::memory_order_acquire);
    const int n = (int)std::min<uint32_t>((uint32_t)std::min(maxN, Impl::kHist), end);
    for (int i = 0; i < n; ++i) {
        const uint32_t k = (end - (uint32_t)n + (uint32_t)i) % Impl::kHist;
        in[i] = d_->histIn[k].load(std::memory_order_relaxed);
        out[i] = d_->histOut[k].load(std::memory_order_relaxed);
    }
    return n;
}

#ifdef QS_UI_PREVIEW
void AudioEngine::setTestInput(const std::vector<float>& x) { d_->testIn = x; d_->testPos = 0; }
#endif

bool AudioEngine::consumeDeviceLost() { return d_->deviceLost.exchange(false); }

bool AudioEngine::takeTap(std::vector<float>& out, double seconds) {
    Impl& d = *d_;
    if (!d.isRunning) return false;
    // Hold the capture thread off the tap for the few microseconds the copy takes; a callback that
    // is already inside must finish first. Bounded: a wedged audio thread must not block the UI.
    d.tapHold.store(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (d.tapBusy.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    const double s = std::min(std::max(0.0, seconds), (double)kPvSeconds);  // the tap never holds more
    out = d.tap.take((std::size_t)(s * 48000.0));
    d.tapHold.store(false);
    return true;
}

bool AudioEngine::startPreview(const std::vector<float>& original, const std::vector<float>& processed) {
    Impl& d = *d_;
    if (!d.ctxOk || original.empty() || processed.size() != original.size()) return false;
    // The audio thread may still be fading the previous take out while reading the buffers below:
    // stop it and give that fade its 10 ms before they are overwritten.
    if (previewActive()) {
        stopPreview();
        for (int i = 0; i < 50 && previewActive(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!d.monOk) {
        // Monitoring is off: open the monitor device just for the take (same choice as start()).
        bool follows = false;
        const ma_device_id* monId = monitorDeviceId(*this, d.playInfo, d.cfg.monitor, follows);
        ma_device_config mc = playConfig(&d, monId);
        if (ma_device_init(&d.ctx, &mc, &d.mon) != MA_SUCCESS) return false;
        // No monitor callback is running, so the jitter buffer can be rebuilt from scratch here:
        // the engine may never have been started, and the monitor ring would be uninitialised.
        d.ringMon.init(1 << 15);
        const int target = std::max(d.capPeriod, d.playPeriod) + 144;
        d.readMon.init(&d.ringMon, target, target + 4800);
        d.monOk = true;
        if (ma_device_start(&d.mon) != MA_SUCCESS) {
            d.stopping.store(true);  // this uninit is not a "device lost" event
            ma_device_uninit(&d.mon);
            d.stopping.store(false);
            d.monOk = false;
            return false;
        }
        d.pvOwnsMon = true;
        d.monFollows = follows;
        d.actMon = d.mon.playback.name;
    }
    d.pvOrig = original;
    d.pvProc[0] = processed;
    d.pvSlot = 1;
    d.mixer.setSources(d.pvOrig.data(), d.pvOrig.size(), d.pvProc[0].data());
    d.mixer.select(0);  // the original goes first
    d.mixer.start(0);
    d.pvActive.store(true, std::memory_order_release);
    return true;
}

void AudioEngine::setPreviewProcessed(const std::vector<float>& processed) {
    Impl& d = *d_;
    if (d.pvOrig.empty() || processed.size() != d.pvOrig.size()) return;
    // Rotate the slots: the audio thread may still be fading the previous B buffer out (10 ms),
    // and a re-render is always at least a few tens of milliseconds away.
    const int slot = d.pvSlot;
    d.pvSlot = (slot + 1) % kPvSlots;
    d.pvProc[slot] = processed;
    d.mixer.setProcessed(d.pvProc[slot].data());
}

void AudioEngine::selectPreviewSource(int which) { d_->mixer.select(which); }

void AudioEngine::stopPreview() {
    d_->pvActive.store(false, std::memory_order_release);  // the monitor callback fades the take out
    d_->mixer.stop();
}

bool AudioEngine::previewPlaying() const { return d_->mixer.playing(); }

bool AudioEngine::previewActive() const {
    return d_->pvActive.load(std::memory_order_acquire) || d_->pvAudible.load(std::memory_order_acquire);
}

float AudioEngine::previewProgress() const {
    const std::size_t n = d_->pvOrig.size();
    if (n == 0) return 0.0f;
    return (float)std::min(d_->mixer.position(), n) / (float)n;
}

void AudioEngine::pollPreview() {
    Impl& d = *d_;
    if (!d.pvOwnsMon || previewActive()) return;
    // The take and its fade-out are over: give the monitor device back.
    d.stopping.store(true);  // closing it is not a "device lost" event
    ma_device_uninit(&d.mon);
    d.stopping.store(false);
    d.monOk = false;
    d.actMon.clear();
    d.pvOwnsMon = false;
}

bool AudioEngine::startDiagnostics(float seconds) {
    Impl& d = *d_;
    if (!d.isRunning || d.diagActive.load()) return false;
    d.diagDone.store(false);
    d.diagCap = (size_t)(std::max(1.0f, seconds) * 48000.0f);
    d.diagPos = 0;
    d.diag.micChannels = d.chCountPub.load() > 1 ? 2 : 1;
    d.diag.mic.assign(d.diagCap * (size_t)d.diag.micChannels, 0.0f);
    d.diag.out.assign(d.diagCap, 0.0f);
    d.diag.frames.clear();
    d.diag.frames.reserve(d.diagCap / 64 + 16);
    d.diag.frameLens.clear();
    d.diag.frameLens.reserve(d.diagCap / 64 + 16);
    d.diagProgress.store(0.0f);
    d.diagActive.store(true, std::memory_order_release);
    return true;
}
bool AudioEngine::diagnosticsRunning() const { return d_->diagActive.load(); }
float AudioEngine::diagnosticsProgress() const { return d_->diagProgress.load(); }
bool AudioEngine::takeDiagnostics(DiagCapture& out) {
    Impl& d = *d_;
    if (d.diagActive.load(std::memory_order_acquire) || !d.diagDone.exchange(false)) return false;
    d.diag.mic.resize(d.diagPos * (size_t)d.diag.micChannels);
    d.diag.out.resize(d.diagPos);
    d.diag.deviceChannels = d.chCountPub.load();
    d.diag.usedChannel = d.chSelPub.load();
    d.diag.channelCorr = d.chCorrPub.load();
    out = std::move(d.diag);
    d.diag = DiagCapture{};
    return true;
}

}  // namespace qs
