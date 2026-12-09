// One-click A/B preview (v1.5.0): the last 5 s of microphone input, rendered with the built-in DSP
// voice on a worker thread, then played original -> processed through the monitor device. The
// recording lives in memory only (nothing is written to disk) and the AI voice is not part of it.
#include "app.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "../../third_party/imgui/imgui.h"
#include "applog.h"
#include "preview.h"

namespace qs {

namespace {

// Same palette as app.cpp / ai_page.cpp (every translation unit keeps its own copy).
const ImVec4 kWarn(0.961f, 0.620f, 0.043f, 1.0f);
const ImVec4 kAccent(0.545f, 0.361f, 0.965f, 1.0f);

constexpr double kRecordSeconds = 5.0;       // how much microphone input a preview covers
constexpr double kMinRecordSeconds = 1.0;    // shorter is useless: Stop before this aborts instead
constexpr double kParamSettleSeconds = 0.25; // let a slider drag end before re-rendering
constexpr double kRetireSeconds = 0.25;      // how long a replaced buffer stays alive (mixer fade is 10 ms)

// One log line, printf-style. Never called from the audio callback (it does file IO).
void logf(LogLevel level, const char* tag, const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    logLine(level, tag, b);
}

}  // namespace

// ============================================================================ flow

void App::previewParamsChanged() {
    // The re-render is debounced in previewTick: dragging a slider would otherwise queue one
    // render per frame.
    pvParamsDirty_ = true;
    pvParamsChangedAt_ = now_;
}

void App::previewStartRecording() {
    if (!audio.running()) {
        toast(TR("音频未运行，先在「设备」页检查麦克风", "Audio is not running - check the microphone on the Devices page"));
        return;
    }
    audio.stopPreview();  // nothing of an earlier preview may still be playing
    pvState_ = PvState::Recording;
    pvRecordStart_ = now_;
    pvFinishNow_ = false;
}

void App::previewStop() {
    audio.stopPreview();
    pvState_ = PvState::Idle;
    pvFinishNow_ = false;
}

void App::previewRetire(const std::shared_ptr<const std::vector<float>>& buf) {
    if (buf) pvRetired_.emplace_back(now_, buf);
}

void App::previewSubmitRender() {
    if (!pvOrig_) return;
    {
        std::lock_guard<std::mutex> lk(pvMutex_);
        if (pvQuit_) return;
        pvReqInput_ = pvOrig_;
        pvReqParams_ = s.params;
        pvReqF0_ = s.userF0;
        pvReqLowLatency_ = s.lowLatency;
        pvReqDenoise_ = audio.config().denoise;
        pvReqGen_++;  // a result for an older generation is stale and never used
        pvRequest_ = true;
    }
    if (!pvThread_.joinable()) pvThread_ = std::thread(&App::previewRenderLoop, this);
    pvCv_.notify_one();
}

// The worker renders one request at a time; a request that arrives while it renders simply
// replaces the queued one, so the UI always ends up with the newest parameters.
void App::previewRenderLoop() {
    for (;;) {
        std::shared_ptr<const std::vector<float>> in;
        VoiceParams p;
        float f0 = 0.0f;
        bool low = false, denoise = true;
        uint64_t gen = 0;
        {
            std::unique_lock<std::mutex> lk(pvMutex_);
            pvCv_.wait(lk, [this] { return pvQuit_ || pvRequest_; });
            if (pvQuit_) return;
            in = pvReqInput_;
            p = pvReqParams_;
            f0 = pvReqF0_;
            low = pvReqLowLatency_;
            denoise = pvReqDenoise_;
            gen = pvReqGen_;
            pvRequest_ = false;
        }
        if (!in || in->empty()) continue;
        PreviewRender r = renderPreview(*in, p, f0, low, denoise);
        auto out = std::make_shared<const std::vector<float>>(std::move(r.y));
        {
            std::lock_guard<std::mutex> lk(pvMutex_);
            pvResult_ = out;
            pvDoneGen_ = gen;
            pvRenderSeconds_ = r.seconds;
        }
    }
}

void App::previewShutdown() {
    audio.stopPreview();
    pvState_ = PvState::Idle;
    pvFinishNow_ = false;
    {
        std::lock_guard<std::mutex> lk(pvMutex_);
        pvQuit_ = true;
    }
    pvCv_.notify_all();
    if (pvThread_.joinable()) pvThread_.join();  // before the engine and the buffers go away
}

void App::previewTick(double now) {
    // pollPreview() (Playing) hands a monitor device that was opened for the preview alone back to
    // the system, but only once the take and its fade-out are over: keep calling it after the take
    // ended too, or that device would stay open.
    audio.pollPreview();

    // A preset or parameter change re-renders the recording we already have, once it settles.
    if (pvParamsDirty_ && pvHasRecording_ && pvState_ != PvState::Recording && now - pvParamsChangedAt_ >= kParamSettleSeconds) {
        pvParamsDirty_ = false;
        previewSubmitRender();
    }

    if (pvState_ != PvState::Idle && !audio.running()) {
        // The engine stopped (device lost, restart): the buffers it was playing went with it.
        pvState_ = PvState::Idle;
        pvFinishNow_ = false;
    } else if (pvState_ == PvState::Recording) {
        const double elapsed = now - pvRecordStart_;
        if (elapsed >= kRecordSeconds || pvFinishNow_) {
            std::vector<float> orig;
            if (!audio.takeTap(orig, kRecordSeconds) || orig.empty()) {
                toast(TR("没有录到声音：麦克风没有输入，请先在「设备」页检查", "Nothing was recorded: the microphone has no input - check the Devices page"));
                pvState_ = PvState::Idle;
                pvFinishNow_ = false;
            } else {
                // The mixer may still be fading out what it played before: keep those buffers.
                previewRetire(pvOrig_);
                previewRetire(pvProcessed_);
                pvOrig_ = std::make_shared<const std::vector<float>>(std::move(orig));
                pvProcessed_.reset();
                pvHasRecording_ = true;
                pvFinishNow_ = false;
                pvParamsDirty_ = false;  // rendered below with the parameters as they are now
                previewSubmitRender();
                pvState_ = PvState::Rendering;
                logf(LogLevel::Info, "preview", "recorded %zu samples", pvOrig_->size());
            }
        }
    } else if (pvState_ == PvState::Playing) {
        if (!audio.previewPlaying()) {
            if (pvSource_ == 0 && pvOrig_ && pvProcessed_) {
                // The original just ended: the same recording again from the start, this time
                // processed. startPreview() always begins with the original selected, so the
                // source is switched only after it restarted the take.
                if (audio.startPreview(*pvOrig_, *pvProcessed_)) {
                    audio.selectPreviewSource(1);
                    pvSource_ = 1;
                } else {
                    audio.stopPreview();
                    pvState_ = PvState::Idle;
                }
            } else {
                audio.stopPreview();
                pvState_ = PvState::Idle;
            }
        }
    }

    // The newest render, but only when it answers the newest request.
    std::shared_ptr<const std::vector<float>> result;
    double renderSeconds = 0.0;
    {
        std::lock_guard<std::mutex> lk(pvMutex_);
        if (pvResult_ && pvDoneGen_ == pvReqGen_) {
            result = pvResult_;
            pvResult_.reset();
            renderSeconds = pvRenderSeconds_;
        }
    }
    if (result) {
        previewRetire(pvProcessed_);
        pvProcessed_ = result;
        if (pvState_ == PvState::Rendering) {
            if (audio.startPreview(*pvOrig_, *result)) {
                pvState_ = PvState::Playing;
                pvSource_ = 0;  // A first, then B from the start (the Playing branch above)
                logf(LogLevel::Info, "preview", "play %zu samples, rendered in %.0f ms", result->size(), renderSeconds * 1000.0);
            } else {
                toast(TR("无法打开监听设备：请在「设备」页选择耳机作为监听", "Could not open the monitor device: pick headphones as the monitor on the Devices page"));
                pvState_ = PvState::Idle;
            }
        } else if (pvState_ == PvState::Playing) {
            // Parameters changed while playing: swap the B buffer in place and jump to it, so the
            // user hears the new voice without waiting for the current pass to end.
            audio.setPreviewProcessed(*result);
            audio.selectPreviewSource(1);
            pvSource_ = 1;
            logf(LogLevel::Info, "preview", "re-rendered in %.0f ms, switched to the changed voice", renderSeconds * 1000.0);
        }
    }

    // Buffers the mixer may still be fading out must outlive the fade.
    if (!pvRetired_.empty()) {
        std::vector<std::pair<double, std::shared_ptr<const std::vector<float>>>> keep;
        for (auto& r : pvRetired_)
            if (now - r.first < kRetireSeconds) keep.push_back(std::move(r));
        pvRetired_.swap(keep);
    }
}

// ============================================================================ ui

void App::drawPreviewButton() {
    const bool recording = pvState_ == PvState::Recording;
    const bool playing = pvState_ == PvState::Playing;
    const bool busy = recording || playing;
    ImGui::SameLine();
    // Rendering takes a moment: nothing to stop yet, so the button stays out of the way.
    ImGui::BeginDisabled(pvState_ == PvState::Rendering);
    if (busy) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kWarn.x, kWarn.y, kWarn.z, 0.75f));
    if (ImGui::Button(busy ? TR("停止", "Stop") : TR("试听", "Preview"), ImVec2(96 * dpi_, 0))) {
        if (recording) {
            // Under a second there is nothing worth playing: abort and keep the previous recording.
            if (now_ - pvRecordStart_ < kMinRecordSeconds) previewStop();
            else pvFinishNow_ = true;  // taken and rendered on the next tick
        } else if (playing) {
            previewStop();
        } else {
            previewStartRecording();
        }
    }
    if (busy) ImGui::PopStyleColor();
    ImGui::SetItemTooltip("%s", TR("录下最近 5 秒的麦克风声音，先播原声、再播变声，方便对比。录音只在内存里，不写文件；AI 声线不参与。",
                                    "Records the last 5 s of the microphone and plays the original, then the changed voice, so you can compare. The recording stays in memory; the AI voice is not included."));
    ImGui::EndDisabled();
}

// Second line of the top bar while a preview is running: what is happening, how far along it is,
// and the A/B buttons. Kept on its own line: the first line already carries the level meters.
void App::drawPreviewStatus() {
    if (pvState_ == PvState::Idle) return;
    ImGui::AlignTextToFramePadding();
    if (pvState_ == PvState::Recording) {
        const float t = (float)std::max(0.0, std::min(1.0, (now_ - pvRecordStart_) / kRecordSeconds));
        ImGui::TextColored(kAccent, "%s", TR("正在录音…", "Recording..."));
        ImGui::SameLine();
        ImGui::ProgressBar(t, ImVec2(200 * dpi_, 0));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", TR("输入", "In"));
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 5 * dpi_);
        meterBar("##pvin", meterIn_, 120 * dpi_, 8 * dpi_);
    } else if (pvState_ == PvState::Rendering) {
        ImGui::TextDisabled("%s", TR("正在处理录音…", "Processing the recording..."));
    } else {
        ImGui::TextColored(kAccent, "%s", pvSource_ == 0 ? TR("正在播放：原声", "Playing: original") : TR("正在播放：变声", "Playing: changed voice"));
        ImGui::SameLine();
        ImGui::ProgressBar(std::max(0.0f, std::min(1.0f, audio.previewProgress())), ImVec2(200 * dpi_, 0));
        ImGui::SameLine();
        // The source that is playing stays highlighted; the position does not move when switching.
        if (pvSource_ == 0) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.7f));
        if (ImGui::SmallButton(TR("原声", "Original"))) {
            audio.selectPreviewSource(0);
            pvSource_ = 0;
        }
        if (pvSource_ == 0) ImGui::PopStyleColor();
        ImGui::SameLine();
        if (pvSource_ == 1) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.7f));
        if (ImGui::SmallButton(TR("变声", "Changed"))) {
            audio.selectPreviewSource(1);
            pvSource_ = 1;
        }
        if (pvSource_ == 1) ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("重录", "Re-record"))) {
            previewStop();
            previewStartRecording();
        }
    }
    // The preview plays on the monitor device: on loudspeakers the microphone picks it up again.
    const AudioDeviceInfo* mi = playbackInfo(monitorDeviceShown());
    if (mi && mi->speakers) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kWarn, "%s", TR("试听会从扬声器播放，请戴耳机", "The preview plays through the speakers - wear headphones"));
    }
}

}  // namespace qs
