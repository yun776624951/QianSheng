// "AI 声线" page and its glue in App: real-time use of a locally trained RVC voice, the voice
// library, training with the consent step, and the AI environment (check / installation).
// The worker conversation lives in ai_bridge, the tools and the library in ai_runtime.
// Contract with the Python side: docs/ai-voice-design.md.
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <thread>
#include "../../third_party/imgui/imgui.h"
#include "applog.h"
#include "app.h"
#include "platform.h"

namespace qs {

namespace {

const ImVec4 kAccent(0.545f, 0.361f, 0.965f, 1.0f);
const ImVec4 kWarn(0.961f, 0.620f, 0.043f, 1.0f);
const ImVec4 kErr(0.937f, 0.267f, 0.267f, 1.0f);
const ImVec4 kOk(0.133f, 0.773f, 0.369f, 1.0f);
const ImVec4 kDim(0.56f, 0.57f, 0.63f, 1.0f);

struct AsyncFolderPick {
    std::atomic<bool> busy{false};
    std::mutex mutex;
    bool done = false;
    bool picked = false;
    std::string path;
};
AsyncFolderPick g_folderPick;

std::string fmt(const char* f, ...) {
    char b[2048];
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

// Design section 8. The exact sentence the user agreed to is stored in the model's qs_model.json.
const char* consentText() {
    return TR("我确认这些录音是我本人的声音，或我已获得声音主人的明确授权；我不会用它冒充他人或进行欺诈。",
              "I confirm these recordings are my own voice, or I have the explicit permission of the person whose voice it is; I will not use it to impersonate anyone or for fraud.");
}
const char* importConsentText() {
    return TR("我确认我有权使用这个声线模型（是我本人的声音，或已获得声音主人的明确授权）；我不会用它冒充他人或进行欺诈。",
              "I confirm I have the right to use this voice model (it is my own voice, or I have the explicit permission of the person whose voice it is); I will not use it to impersonate anyone or for fraud.");
}

const char* stageName(const std::string& st) {
    static const struct {
        const char* id;
        const char* zh;
        const char* en;
    } k[] = {{"scan", "扫描录音", "Scanning the recordings"},  {"prepare", "准备数据", "Preparing"},
             {"preprocess", "切分与重采样", "Slicing and resampling"}, {"f0", "提取音高", "Extracting pitch"},
             {"features", "提取音色特征", "Extracting voice features"}, {"filelist", "生成训练清单", "Building the file list"},
             {"train", "训练模型", "Training"},                 {"index", "建立检索索引", "Building the index"},
             {"package", "保存模型", "Saving the model"}};
    for (const auto& e : k)
        if (st == e.id) return TR(e.zh, e.en);
    return st.c_str();
}

std::string duration(double s) {
    if (!(s >= 0.0)) return "-";
    const long t = (long)std::lround(s);
    if (t >= 3600) return fmt(TR("%ld 小时 %ld 分", "%ld h %ld min"), t / 3600, (t % 3600) / 60);
    if (t >= 60) return fmt(TR("%ld 分 %ld 秒", "%ld min %ld s"), t / 60, t % 60);
    return fmt(TR("%ld 秒", "%ld s"), t);
}

std::string errorHint(const std::string& code) {
    if (code == "rvc_missing") return TR("AI 程序文件不完整（ai\\rvc）。请使用完整的千声发布包。", "The AI program files are incomplete (ai\\rvc). Use the complete QianSheng package.");
    if (code == "assets_missing") return TR("AI 环境缺少预训练权重：在下面「AI 环境」里点「安装 / 修复」。", "Pretrained weights are missing: use Install / repair under AI environment.");
    if (code == "model_missing" || code == "model_invalid" || code == "model_load_failed")
        return TR("声线模型文件不见了、已损坏或不是 RVC 推理模型。", "The voice model is missing, damaged or not an RVC inference model.");
    if (code == "protocol_mismatch") return TR("千声与 AI 程序版本不一致，请重新解压完整的千声。", "QianSheng and its AI program do not match; unpack the complete package again.");
    if (code == "heartbeat_timeout") return TR("AI 进程长时间没收到数据，已自动退出。", "The AI worker received nothing for too long and stopped.");
    if (code == "worker_exited") return TR("AI 进程意外退出（常见原因：显存不足、显卡驱动问题）。", "The AI worker stopped unexpectedly (often: out of GPU memory or a driver problem).");
    if (code == "worker_hung") return TR("AI 进程没有响应，已被结束。", "The AI worker stopped responding and was ended.");
    if (code == "start_failed" || code == "ipc_failed") return TR("无法启动 AI 进程。", "The AI worker could not be started.");
    if (code.find("oom") != std::string::npos) return TR("显存不足：关闭其他占用显卡的程序，或把块大小调大。", "Out of GPU memory: close other GPU programs or use a larger block.");
    return std::string();
}

const AiModelInfo* findModel(const std::vector<AiModelInfo>& v, const std::string& dir) {
    for (const auto& m : v)
        if (m.dir == dir) return &m;
    return nullptr;
}

std::string baseName(const std::string& path) {
    std::string b = path;
    while (!b.empty() && (b.back() == '\\' || b.back() == '/')) b.pop_back();
    const size_t k = b.find_last_of("\\/");
    if (k != std::string::npos) b = b.substr(k + 1);
    return b;
}

void wrappedColored(const ImVec4& c, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

}  // namespace

// ============================================================================ glue

void App::aiInit() {
    aiRefresh();
    if (!aiPaths_.root.empty()) pruneAiLogs(aiPaths_, 20);
    std::snprintf(aiRootBuf_, sizeof aiRootBuf_, "%s", s.ai.root.c_str());
    aiApply();
}

void App::aiShutdown() {
    // Idempotent: shutdown() and ~App() both get here.
    if (aiAttached_) {
        audio.setExternalVoice(nullptr);
        aiAttached_ = false;
    }
    if (ai_.started()) ai_.stop();
    if (aiTask_.running()) aiTask_.cancel();
    aiTask_.reset();
}

void App::aiRefresh() {
    aiPaths_ = resolveAiPaths(s.ai.root);
    aiModels_ = listAiModels(aiPaths_);
}

const AiModelInfo* App::aiCurrentModel() const { return s.ai.model.empty() ? nullptr : findModel(aiModels_, s.ai.model); }

std::string App::aiBlockedReason() const {
    if (!aiPaths_.programFound)
        return fmt(TR("千声目录里缺少 AI 程序文件（%s）。请使用完整的千声发布包。", "The AI program files are missing (%s). Use the complete QianSheng package."),
                   joinPath(aiPaths_.programDir, "qs_ai").c_str());
    if (!aiPaths_.envInstalled) return TR("AI 环境还没安装：在下面「AI 环境」里一键安装。", "The AI environment is not installed yet: install it under AI environment below.");
    if (s.ai.model.empty()) return TR("还没选择声线：先训练或导入一个，再在「我的声线」里点「使用」。", "No voice selected: train or import one, then press Use under My voices.");
    if (!aiCurrentModel()) return fmt(TR("找不到声线「%s」（可能已被删除）。", "Voice \"%s\" not found (deleted?)."), s.ai.model.c_str());
    return std::string();
}

float App::aiPitch() const {
    const AiModelInfo* m = aiCurrentModel();
    if (s.ai.pitchAuto && m && m->medianF0 > 0.0f && s.userF0 > 0.0f) return aiAutoPitch(m->medianF0, s.userF0);
    return s.ai.pitch;
}

void App::aiPushParams() {
    AiParams p;
    p.pitch = aiPitch();
    p.formant = s.ai.formant;
    p.indexRate = s.ai.indexRate;
    p.rmsMix = s.ai.rmsMix;
    p.gateDb = -60.0f;  // QianSheng's own gate runs before the AI
    p.f0Method = s.ai.f0Method;
    ai_.setParams(p);
    aiPushedPitch_ = p.pitch;
}

void App::aiApply() {
    if (!s.ai.enabled) {
        if (aiAttached_) {
            audio.setExternalVoice(nullptr);
            aiAttached_ = false;
        }
        if (ai_.started()) ai_.stop();
        aiRunningKey_.clear();
        return;
    }
    // Privacy: in AI mode the engine's voice is always the client - silence until the worker is
    // ready, also when it cannot run at all (no model, no environment).
    if (!aiAttached_) {
        audio.setExternalVoice(&ai_);
        aiAttached_ = true;
    }
    const AiModelInfo* m = aiCurrentModel();
    const bool can = m && aiPaths_.envInstalled && aiPaths_.programFound;
    // The block the worker ends up with is a run-time result and stays out of the key; whether it
    // may choose one is a setting, so it belongs here (switching it must restart the worker).
    const std::string key = can ? fmt("%s|%d|%d|%d|%d|%d", m->path.c_str(), s.ai.blockMs, s.ai.crossfadeMs, s.ai.extraMs, (int)m->hasIndex,
                                     (int)s.ai.blockAuto)
                              : std::string();
    if (!key.empty() && key == aiRunningKey_ && ai_.started()) return;
    if (ai_.started()) ai_.stop();
    aiRunningKey_ = key;
    if (!can) return;
    AiWorkerConfig c;
    c.python = utf8ToWide(aiPaths_.python);
    c.aiDir = utf8ToWide(aiPaths_.programDir);
    c.assetsDir = utf8ToWide(aiPaths_.assetsDir());
    c.modelPath = utf8ToWide(joinPath(m->path, "model.pth"));
    c.indexPath = m->hasIndex ? utf8ToWide(joinPath(m->path, "model.index")) : std::wstring();
    c.logDir = utf8ToWide(aiPaths_.logsDir());
    c.blockMs = s.ai.blockMs;
    c.crossfadeMs = s.ai.crossfadeMs;
    c.extraMs = s.ai.extraMs;
    c.autoBlock = s.ai.blockAuto;
    aiPushParams();
    std::string err;
    ai_.start(c, &err);  // failures show up in ai_.status()
}

void App::aiTick() {
    if (aiTask_.started() && !aiTaskHandled_ && !aiTask_.running()) {
        aiTaskHandled_ = true;
        aiOnTaskFinished();
    }
    // the automatic pitch follows a new voice measurement
    if (s.ai.enabled && std::fabs(aiPitch() - aiPushedPitch_) > 1e-4f) aiPushParams();
    // State changes go to the log as codes only: status.text can contain paths.
    const AiStatus st = ai_.status();
    if ((int)st.state != aiLogState_) {
        aiLogState_ = (int)st.state;
        logf(LogLevel::Info, "ai", "state %s block=%dms", aiStateName(st.state), st.blockMs);
    }
    if (st.stalled != aiLogStalled_) {
        aiLogStalled_ = st.stalled;
        logf(st.stalled ? LogLevel::Warn : LogLevel::Info, "ai", st.stalled ? "stalled" : "stalled cleared");
    }
    if (st.errorCode != aiLogError_) {
        aiLogError_ = st.errorCode;
        if (!st.errorCode.empty()) logf(LogLevel::Error, "ai", "error %s", st.errorCode.c_str());
    }
}

void App::aiStartTask(AiTask::Kind kind) {
    const std::string stamp = aiLogStamp();
    ChildOptions o;
    switch (kind) {
        case AiTask::Kind::Doctor: o = aiPythonCommand(aiPaths_, {L"qs_ai.doctor", L"--quick"}, "doctor-" + stamp + ".log"); break;
        case AiTask::Kind::Setup: o = aiSetupCommand(aiPaths_, "setup-" + stamp + ".log"); break;
        case AiTask::Kind::Train: {
            std::vector<std::wstring> a = {L"qs_ai.train", L"--data", utf8ToWide(aiTrainData_), L"--name", utf8ToWide(aiTrainName_),
                                           L"--consent", L"--consent-text", utf8ToWide(consentText())};
            static const int kEpochs[4] = {0, 100, 200, 300};
            if (aiTrainLevel_ > 0 && aiTrainLevel_ < 4) {
                a.push_back(L"--epochs");
                a.push_back(std::to_wstring(kEpochs[aiTrainLevel_]));
            }
            aiTrainedName_ = aiTrainName_;
            o = aiPythonCommand(aiPaths_, a, "train-ui-" + stamp + ".log");
            break;
        }
        case AiTask::Kind::Import: {
            std::vector<std::wstring> a = {L"qs_ai.import_model", L"--pth", utf8ToWide(aiImportPth_), L"--name", utf8ToWide(aiImportName_),
                                           L"--consent", L"--consent-text", utf8ToWide(importConsentText())};
            if (!aiImportIndex_.empty()) {
                a.push_back(L"--index");
                a.push_back(utf8ToWide(aiImportIndex_));
            }
            aiTrainedName_ = aiImportName_;
            o = aiPythonCommand(aiPaths_, a, "import-" + stamp + ".log");
            break;
        }
        default: return;
    }
    std::string err;
    if (!aiTask_.start(kind, o, &err)) {
        aiNotice_ = std::string(TR("无法启动：", "Could not start: ")) + err;
        aiNoticeError_ = true;
        return;
    }
    aiTaskHandled_ = false;
    if (kind != AiTask::Kind::Doctor) aiNotice_.clear();
}

void App::aiOnTaskFinished() {
    const int code = aiTask_.exitCode();
    const AiStageLine st = aiTask_.lastStage();
    const bool cancelled = aiTask_.cancelled();
    auto failText = [&]() {
        std::string t = st.message;
        const std::string hint = errorHint(st.code);
        if (!hint.empty()) t = hint + (t.empty() ? "" : " (" + t + ")");
        if (t.empty()) t = fmt(TR("退出码 %d，详见日志", "exit code %d, see the log"), code);
        return t;
    };
    auto selectNew = [&]() {
        // the trainer/importer may derive the folder from the name: match either
        const AiModelInfo* pick = nullptr;
        for (const auto& m : aiModels_)
            if (m.dir == st.name || m.dir == aiTrainedName_ || m.name == aiTrainedName_) { pick = &m; break; }
        if (!pick && !aiModels_.empty()) pick = &aiModels_.front();
        if (!pick) return;
        const bool same = s.ai.model == pick->dir;
        s.ai.model = pick->dir;
        markDirty();
        if (same) aiRunningKey_.clear();  // retrained in place: reload it
        aiPushedPitch_ = 1e9f;
        aiApply();
    };
    switch (aiTask_.kind()) {
        case AiTask::Kind::Doctor:
            aiDoctor_ = aiTask_.doctor();
            if (!aiDoctor_.valid && !cancelled) {
                aiNotice_ = TR("环境检查没有返回结果，详见日志。", "The environment check returned no result; see the log.");
                aiNoticeError_ = true;
            }
            break;
        case AiTask::Kind::Setup:
            aiRefresh();
            if (code == 0) {
                aiNotice_ = TR("AI 环境安装完成。", "The AI environment is installed.");
                aiNoticeError_ = false;
                aiApply();
                aiStartTask(AiTask::Kind::Doctor);
            } else {
                aiNotice_ = cancelled ? TR("安装已取消。", "Installation cancelled.") : std::string(TR("安装失败：", "Installation failed: ")) + failText();
                aiNoticeError_ = !cancelled;
            }
            break;
        case AiTask::Kind::Train:
            aiRefresh();
            if (code == 0) {
                aiNotice_ = fmt(TR("训练完成：「%s」已加入「我的声线」并选为当前声线。", "Training finished: \"%s\" was added to My voices and selected."), aiTrainedName_.c_str());
                aiNoticeError_ = false;
                selectNew();
                aiTrainConsent_ = false;
            } else if (cancelled || code == 130) {
                aiNotice_ = TR("训练已停止，没有留下半成品模型。", "Training stopped; no partial model was kept.");
                aiNoticeError_ = false;
            } else {
                aiNotice_ = fmt(TR("训练失败（%s）：%s", "Training failed (%s): %s"), stageName(st.stage), failText().c_str());
                aiNoticeError_ = true;
            }
            break;
        case AiTask::Kind::Import:
            aiRefresh();
            if (code == 0 && st.status != "error") {
                aiNotice_ = fmt(TR("已导入「%s」。", "Imported \"%s\"."), aiTrainedName_.c_str());
                aiNoticeError_ = false;
                selectNew();
                aiImportConsent_ = false;
            } else {
                aiNotice_ = std::string(TR("导入失败：", "Import failed: ")) + failText();
                aiNoticeError_ = true;
            }
            break;
        default: break;
    }
}

// ============================================================================ banner

void App::drawAiBanner() {
    if (!s.ai.enabled) return;
    const AiStatus st = ai_.status();
    const std::string reason = aiBlockedReason();
    if (reason.empty() && st.state == AiState::Ready) return;
    if (!reason.empty()) {
        wrappedColored(kWarn, std::string(TR("⚠ AI 声线不可用，对方现在听不到你：", "⚠ The AI voice cannot run, so nobody hears you: ")) + reason);
    } else if (st.state == AiState::Starting || st.state == AiState::Loading) {
        wrappedColored(kAccent, std::string(TR("AI 声线加载中（通常 10–30 秒），对方暂时听不到你…", "The AI voice is loading (usually 10-30 s); nobody hears you yet...")));
    } else if (st.state == AiState::Error) {
        const std::string hint = errorHint(st.errorCode);
        wrappedColored(kErr, std::string(TR("⚠ AI 声线出错，对方现在听不到你：", "⚠ The AI voice failed, so nobody hears you: ")) + (hint.empty() ? st.text : hint));
        if (!hint.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", st.text.c_str());
    } else {
        wrappedColored(kWarn, TR("⚠ AI 声线没有运行，对方现在听不到你。", "⚠ The AI voice is not running, so nobody hears you."));
    }
    if (reason.empty() && (st.state == AiState::Error || st.state == AiState::Off)) {
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("重试##aib", "Retry##aib"))) {
            aiRefresh();
            aiRunningKey_.clear();
            aiApply();
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(TR("切回普通变声##aib", "Back to the normal voices##aib"))) {
        s.ai.enabled = false;
        aiApply();
        markDirty();
    }
    if (!st.logPath.empty() && st.state == AiState::Error) {
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("查看日志##aib", "Log##aib"))) openFolder(wideToUtf8(st.logPath));
    }
}

// ============================================================================ page

void App::drawAiTab() {
    if (!aiTabSeen_) {
        aiTabSeen_ = true;
        aiRefresh();
        if (aiPaths_.envInstalled && aiPaths_.programFound && !aiTask_.running() && !aiDoctor_.valid) aiStartTask(AiTask::Kind::Doctor);
    }
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    ImGui::TextUnformatted(TR("AI 声线", "AI voice"));
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", TR("（测试版 · RVC v2 · 全部在本机运行）", "(beta · RVC v2 · runs entirely on this PC)"));
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextWrapped("%s", TR("用你提供的录音在本机显卡上训练一个声线模型，然后实时把你的声音变成它。比普通变声更像真人，但需要 NVIDIA 显卡，延迟通常约 0.3–0.6 秒，取决于块大小和显卡。",
                                "Train a voice model from recordings on your own GPU, then turn your voice into it in real time. Far more natural than the normal voices, but needs an NVIDIA GPU and typically adds ~0.3-0.6 s of latency, depending on block size and GPU."));
    ImGui::PopStyleColor();
    if (!aiNotice_.empty()) {
        wrappedColored(aiNoticeError_ ? kErr : kOk, aiNotice_);
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("知道了##ain", "OK##ain"))) aiNotice_.clear();
    }

    drawAiLiveCard();
    drawAiLibraryCard();
    drawAiTrainCard();
    drawAiEnvCard();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextWrapped("%s", TR("合规提示：AI 声线只用于娱乐、创作与保护隐私。只用你自己的声音，或已获得声音主人明确授权的声音；不得冒充真实人物，不得用于诈骗或误导他人。",
                                "Use the AI voice for fun, creative work and privacy only. Use your own voice or one you have explicit permission for; never impersonate real people or deceive anyone."));
    ImGui::PopStyleColor();

    // modals live at the tab's ID level
    if (aiOpenPopup_) {
        ImGui::OpenPopup(aiOpenPopup_);
        aiOpenPopup_ = nullptr;
    }
    drawAiImportPopup();
    if (ImGui::BeginPopupModal(TR("删除声线？###aidel", "Delete voice?###aidel"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const AiModelInfo* m = findModel(aiModels_, aiPendingDelete_);
        ImGui::Text(TR("删除「%s」？", "Delete \"%s\"?"), m ? m->name.c_str() : aiPendingDelete_.c_str());
        ImGui::TextDisabled("%s", TR("会删除它的整个文件夹（模型、索引、元数据），无法恢复。", "Its whole folder (model, index, metadata) is deleted. This cannot be undone."));
        if (ImGui::Button(TR("删除", "Delete"), ImVec2(120 * dpi_, 0))) {
            if (aiPendingDelete_ == s.ai.model) {  // stop using it first
                s.ai.model.clear();
                aiApply();
                markDirty();
            }
            if (!deleteAiModel(aiPaths_, aiPendingDelete_)) {
                aiNotice_ = TR("删除失败：文件可能正被占用。", "Delete failed: a file may be in use.");
                aiNoticeError_ = true;
            }
            aiPendingDelete_.clear();
            aiRefresh();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("取消", "Cancel"), ImVec2(120 * dpi_, 0))) {
            aiPendingDelete_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopupModal(TR("停止训练？###aistop", "Stop training?###aistop"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(TR("已经训练的进度会丢失（不会留下半成品模型）。", "The progress so far is lost (no partial model is kept)."));
        if (ImGui::Button(TR("停止训练", "Stop"), ImVec2(120 * dpi_, 0))) {
            aiTask_.cancel();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("继续训练", "Keep training"), ImVec2(120 * dpi_, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopupModal(TR("安装 AI 环境###aisetup", "Install the AI environment###aisetup"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("安装位置：%s", "Location: %s"), aiPaths_.root.c_str());
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
        ImGui::BulletText("%s", TR("需要电脑上已安装 Python 3.10–3.13（python.org）。", "Needs Python 3.10-3.13 installed (python.org)."));
        ImGui::BulletText("%s", TR("将下载约 3 GB：PyTorch CUDA 版（download.pytorch.org）、Python 依赖（PyPI）、RVC 官方预训练权重（huggingface.co，逐个校验 SHA-256）。",
                                   "Downloads about 3 GB: PyTorch with CUDA (download.pytorch.org), Python packages (PyPI) and the official RVC pretrained weights (huggingface.co, each checked by SHA-256)."));
        ImGui::BulletText("%s", TR("占用约 7 GB 磁盘空间；用时取决于网速。之后训练和实时变声都不需要联网。", "Uses about 7 GB of disk; the time depends on your connection. Training and real-time use work offline afterwards."));
        ImGui::PopTextWrapPos();
        if (ImGui::Button(TR("开始安装", "Install"), ImVec2(120 * dpi_, 0))) {
            aiStartTask(AiTask::Kind::Setup);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("取消", "Cancel"), ImVec2(120 * dpi_, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void App::drawAiLiveCard() {
    ImGui::SeparatorText(TR("实时使用", "Real-time use"));
    const std::string reason = aiBlockedReason();
    bool on = s.ai.enabled;
    ImGui::BeginDisabled(!on && !reason.empty());
    if (ImGui::Checkbox(TR("使用 AI 声线（代替普通变声）", "Use the AI voice (instead of the normal voices)"), &on)) {
        s.ai.enabled = on;
        aiApply();
        markDirty();
    }
    ImGui::EndDisabled();
    if (!reason.empty()) wrappedColored(kWarn, reason);

    const AiStatus st = ai_.status();
    switch (st.state) {
        case AiState::Off: ImGui::TextDisabled("%s", TR("● 未运行", "● not running")); break;
        case AiState::Starting:
        case AiState::Loading:
            ImGui::TextColored(kAccent, "%s", TR("● 加载中…", "● loading..."));
            ImGui::SameLine();
            ImGui::TextDisabled("%s", st.text.c_str());
            break;
        case AiState::Ready:
            if (st.stalled) ImGui::TextColored(kWarn, "%s", TR("● 等待 AI 进程响应…", "● waiting for the AI process to respond..."));
            else ImGui::TextColored(kOk, "%s", TR("● 就绪", "● ready"));
            ImGui::SameLine();
            ImGui::TextDisabled(TR("推理 %.0f ms（p95 %.0f）· AI 延迟约 %.0f ms · 块 %d ms · 迟到 %llu", "inference %.0f ms (p95 %.0f) · AI latency ~%.0f ms · block %d ms · late %llu"),
                                st.inferMs, st.inferP95Ms, st.latencyMs, st.blockMs, (unsigned long long)st.late);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s %.1f s", st.text.c_str(), TR("加载用时", "load time"), st.loadSeconds);
            break;
        case AiState::Error: {
            const std::string hint = errorHint(st.errorCode);
            wrappedColored(kErr, std::string(TR("● 出错：", "● error: ")) + (hint.empty() ? st.text : hint));
            if (!hint.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", st.text.c_str());
            break;
        }
    }

    // voice
    const AiModelInfo* cur = aiCurrentModel();
    const float labelW = 128.0f * dpi_;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("声线", "Voice"));
    ImGui::SameLine(labelW);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##aimodel", cur ? cur->name.c_str() : TR("（未选择）", "(none)"))) {
        for (const auto& m : aiModels_) {
            std::string label = m.name;
            if (m.source == "imported") label += TR("  [导入]", "  [imported]");
            label += "##" + m.dir;
            if (ImGui::Selectable(label.c_str(), m.dir == s.ai.model)) {
                s.ai.model = m.dir;
                aiPushedPitch_ = 1e9f;
                aiApply();
                markDirty();
            }
        }
        if (aiModels_.empty()) ImGui::TextDisabled("%s", TR("还没有声线", "No voices yet"));
        ImGui::EndCombo();
    }

    bool ch = false;
    bool autoP = s.ai.pitchAuto;
    if (checkRow("aiauto", TR("自动音高", "Automatic pitch"), &autoP,
                 TR("按你测量过的说话音高和声线的平均音高，自动算出升降几个半音。", "Computes the shift from your measured speaking pitch and the voice's average pitch."))) {
        s.ai.pitchAuto = autoP;
        ch = true;
    }
    const bool autoWorks = s.ai.pitchAuto && cur && cur->medianF0 > 0.0f && s.userF0 > 0.0f;
    if (s.ai.pitchAuto) {
        ImGui::SameLine();
        if (autoWorks) {
            ImGui::TextDisabled(TR("你 %.0f Hz → 声线 %.0f Hz：%+.1f 半音", "you %.0f Hz -> voice %.0f Hz: %+.1f semitones"), s.userF0, cur->medianF0, aiPitch());
        } else if (s.userF0 <= 0.0f) {
            ImGui::TextColored(kWarn, "%s", TR("需要先测量你的说话音高", "measure your speaking pitch first"));
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("测量（约 10 秒）##ai", "Measure (~10 s)##ai"))) startCalibration();
        } else if (cur) {
            ImGui::TextColored(kWarn, "%s", TR("这个声线没有音高信息（导入的模型）：请手动设置", "this voice has no pitch information (imported): set it manually"));
        }
    }
    if (!autoWorks)
        ch |= sliderRow("##aipitch", TR("音高", "Pitch"), &s.ai.pitch, -24.0f, 24.0f, TR("%+.1f 半音", "%+.1f semitones"), 0.0f,
                        TR("男声 → 女声一般 +8 到 +12，女声 → 男声一般 -8 到 -12。", "Male to female is usually +8 to +12, female to male -8 to -12."));
    ch |= sliderRow("##aiformant", TR("共振峰", "Formant"), &s.ai.formant, -12.0f, 12.0f, TR("%+.1f 半音", "%+.1f semitones"), 0.0f,
                    TR("微调音色的“声道长度”。通常保持 0；声线听起来太尖或太闷时再少量调整。", "Fine-tunes the vocal tract length. Usually 0; adjust a little if the voice sounds too thin or too dull."));
    float ir = s.ai.indexRate * 100.0f;
    if (sliderRow("##aiindex", TR("检索强度", "Index strength"), &ir, 0.0f, 100.0f, "%.0f%%", 30.0f,
                  TR("越高越接近训练录音的音色，但咬字可能变含糊；0 = 不用检索索引。", "Higher sounds more like the training recordings but can blur articulation; 0 = no index."))) {
        s.ai.indexRate = ir / 100.0f;
        ch = true;
    }
    float rm = s.ai.rmsMix * 100.0f;
    if (sliderRow("##airms", TR("响度包络", "Loudness envelope"), &rm, 0.0f, 100.0f, "%.0f%%", 50.0f,
                  TR("0% = 音量起伏完全跟随你说话；100% = 用模型自己的音量。", "0% = loudness follows your speech; 100% = the model's own loudness."))) {
        s.ai.rmsMix = rm / 100.0f;
        ch = true;
    }
    if (ch) {
        s.ai.sanitize();
        aiPushParams();
        markDirty();
    }

    if (ImGui::CollapsingHeader(TR("延迟与稳定性", "Latency and stability"))) {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("%s", TR("块越小延迟越低，但显卡负担越重；状态里“迟到”在增加时把块调大。改动后 AI 会重新加载（几秒内对方听不到你）。",
                                    "Smaller blocks mean less latency but more GPU load; use a larger block when \"late\" keeps growing. Changes reload the AI (silent for a few seconds)."));
        ImGui::PopStyleColor();
        static const int kBlocks[] = {60, 80, 100, 130, 160, 200, 250, 300};
        static const int kFades[] = {20, 30, 50, 80};
        static const int kExtras[] = {500, 1000, 2000};
        auto intCombo = [&](const char* id, const char* label, int* v, const int* opts, int n, const char* unit, const char* preview = nullptr) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            ImGui::SameLine(labelW);
            ImGui::SetNextItemWidth(160 * dpi_);
            bool changed = false;
            if (ImGui::BeginCombo(id, preview ? preview : fmt("%d %s", *v, unit).c_str())) {
                for (int i = 0; i < n; ++i)
                    if (ImGui::Selectable(fmt("%d %s", opts[i], unit).c_str(), *v == opts[i])) {
                        *v = opts[i];
                        changed = true;
                    }
                ImGui::EndCombo();
            }
            return changed;
        };
        bool restart = false;
        bool blockAuto = s.ai.blockAuto;
        if (checkRow("aiblockauto", TR("自动选择块大小", "Automatic block size"), &blockAuto,
                     TR("启动时实测推理速度，选出延迟最低且稳定的块。",
                        "Measures the inference speed at start-up and picks the block with the lowest latency that stays stable."))) {
            s.ai.blockAuto = blockAuto;
            restart = true;
        }
        // In automatic mode the worker picks a block no larger than the requested one while it
        // loads, so the drop-down only shows what it settled on.
        const std::string autoPreview = fmt(TR("自动（当前 %d ms）", "automatic (now %d ms)"), st.blockMs > 0 ? st.blockMs : s.ai.blockMs);
        ImGui::BeginDisabled(s.ai.blockAuto);
        const bool blockPicked = intCombo("##aiblock", TR("块大小", "Block size"), &s.ai.blockMs, kBlocks, 8, "ms",
                                          s.ai.blockAuto ? autoPreview.c_str() : nullptr);
        ImGui::EndDisabled();
        if (blockPicked) {
            s.ai.blockAuto = false;  // a manual choice takes over from the automatic one
            restart = true;
        }
        restart |= intCombo("##aifade", TR("交叉淡化", "Cross-fade"), &s.ai.crossfadeMs, kFades, 4, "ms");
        restart |= intCombo("##aiextra", TR("上下文长度", "Context"), &s.ai.extraMs, kExtras, 3, "ms");
        if (restart) {
            s.ai.sanitize();
            aiApply();
            markDirty();
        }
        if (st.state == AiState::Ready)
            ImGui::TextDisabled(TR("迟到 %llu 次 · 丢弃输入 %llu 个采样 · 慢于实时 %llu 块", "late %llu · input dropped %llu samples · slower than real time %llu blocks"),
                                (unsigned long long)st.late, (unsigned long long)st.dropped, (unsigned long long)st.slow);
        // Advice from the measured load (p95 over the last 128 blocks, refreshed every 16): a block
        // needs clear headroom over the inference time. p95 grows with the block, so treating it as
        // constant when suggesting a smaller block is the safe direction.
        if (st.state == AiState::Ready && st.blocks >= 32 && st.inferP95Ms > 0.0f) {
            if (st.inferP95Ms > 0.8f * (float)st.blockMs) {
                ImGui::TextColored(kWarn, TR("推理 p95 %.0f ms 已接近块大小（%d ms），迟到 %llu 次：建议把块调大。",
                                             "Inference p95 %.0f ms is close to the block size (%d ms), %llu late: use a larger block."),
                                   st.inferP95Ms, st.blockMs, (unsigned long long)st.late);
            } else if (st.late == 0 && !s.ai.blockAuto) {  // in automatic mode the worker already picked the smallest one
                int suggest = 0;
                for (int b : kBlocks)
                    if ((float)b >= 2.5f * st.inferP95Ms) suggest = b;
                if (suggest > 0 && suggest < s.ai.blockMs)
                    ImGui::TextColored(kOk, TR("这台显卡推理 p95 %.0f ms，块大小可以降到 %d ms，延迟更低。",
                                               "This GPU infers at p95 %.0f ms: the block can go down to %d ms for less latency."),
                                       st.inferP95Ms, suggest);
            }
        }
    }
}

void App::drawAiLibraryCard() {
    ImGui::SeparatorText(TR("我的声线", "My voices"));
    if (aiModels_.empty()) {
        ImGui::TextDisabled("%s", TR("还没有声线：在下面训练一个，或导入已有的 RVC 模型（.pth）。", "No voices yet: train one below or import an existing RVC model (.pth)."));
    } else if (ImGui::BeginTable("##aimodels", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(TR("名称", "Name"), ImGuiTableColumnFlags_WidthStretch, 2.2f);
        ImGui::TableSetupColumn(TR("录音", "Data"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn(TR("轮数", "Epochs"), ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn(TR("平均音高", "Pitch"), ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn(TR("大小", "Size"), ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn("##act", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableHeadersRow();
        for (const auto& m : aiModels_) {
            ImGui::PushID(m.dir.c_str());
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const bool inUse = m.dir == s.ai.model;
            if (inUse) ImGui::TextColored(kAccent, "%s", m.name.c_str());
            else ImGui::TextUnformatted(m.name.c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s\n%s %s\n%s %s%s", m.path.c_str(), TR("创建：", "created:"), m.created.c_str(), TR("来源：", "source:"),
                                  m.source == "imported" ? TR("导入", "imported") : TR("本机训练", "trained here"), m.hasIndex ? "" : TR("\n（没有检索索引）", "\n(no index)"));
            ImGui::TableSetColumnIndex(1);
            if (m.datasetSeconds > 0) ImGui::TextUnformatted(duration(m.datasetSeconds).c_str());
            else ImGui::TextDisabled("-");
            ImGui::TableSetColumnIndex(2);
            if (m.epochs > 0) ImGui::Text("%d", m.epochs);
            else ImGui::TextDisabled("-");
            ImGui::TableSetColumnIndex(3);
            if (m.medianF0 > 0) ImGui::Text("%.0f Hz", m.medianF0);
            else ImGui::TextDisabled("-");
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%.0f MB", m.sizeMb);
            ImGui::TableSetColumnIndex(5);
            if (inUse) {
                ImGui::TextColored(kOk, "%s", TR("使用中", "in use"));
            } else if (ImGui::SmallButton(TR("使用", "Use"))) {
                s.ai.model = m.dir;
                aiPushedPitch_ = 1e9f;
                aiApply();
                markDirty();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("文件夹", "Folder"))) openFolder(m.path);
            ImGui::SameLine();
            ImGui::BeginDisabled(aiTask_.running());
            if (ImGui::SmallButton(TR("删除", "Delete"))) {
                aiPendingDelete_ = m.dir;
                aiOpenPopup_ = "###aidel";
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::SmallButton(TR("刷新##aim", "Refresh##aim"))) aiRefresh();
    ImGui::SameLine();
    if (ImGui::SmallButton(TR("打开声线文件夹", "Open the voices folder"))) {
        makeDirectory(aiPaths_.root);
        makeDirectory(aiPaths_.modelsDir());
        openFolder(aiPaths_.modelsDir());
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(aiTask_.running() || !aiPaths_.envInstalled || !aiPaths_.programFound);
    if (ImGui::SmallButton(TR("导入 RVC 模型…", "Import an RVC model..."))) {
        aiImportPth_.clear();
        aiImportIndex_.clear();
        aiImportName_[0] = 0;
        aiImportConsent_ = false;
        aiOpenPopup_ = "###aiimport";
    }
    ImGui::EndDisabled();
}

void App::drawAiImportPopup() {
    if (!ImGui::BeginPopupModal(TR("导入 RVC 模型###aiimport", "Import an RVC model###aiimport"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
    ImGui::TextDisabled("%s", TR("支持 RVC v1/v2 带音高（F0）的推理模型 .pth（几十 MB 的那个，不是训练中间文件 G_*.pth）。导入时会安全地检查文件，不会执行其中的代码。",
                                 "RVC v1/v2 inference models with pitch (F0), the .pth of a few dozen MB (not the G_*.pth training checkpoints). The file is checked safely; no code in it runs."));
    if (ImGui::Button(TR("选择模型 .pth…", "Choose the .pth..."))) {
        std::string p;
        if (pickModelFile(hwnd_, false, p)) {
            aiImportPth_ = p;
            if (!aiImportName_[0]) {
                std::string stem = baseName(p);
                const size_t dot = stem.find_last_of('.');
                if (dot != std::string::npos) stem.resize(dot);
                std::snprintf(aiImportName_, sizeof aiImportName_, "%s", stem.c_str());
            }
        }
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(aiImportPth_.empty() ? TR("（未选择）", "(none)") : aiImportPth_.c_str());
    if (ImGui::Button(TR("选择检索索引 .index（可选）…", "Choose the .index (optional)..."))) {
        std::string p;
        if (pickModelFile(hwnd_, true, p)) aiImportIndex_ = p;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(aiImportIndex_.empty() ? TR("（不用）", "(none)") : aiImportIndex_.c_str());
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("名称", "Name"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(260 * dpi_);
    ImGui::InputText("##ainame", aiImportName_, sizeof aiImportName_);
    const bool nameOk = validAiModelName(aiImportName_);
    if (aiImportName_[0] && !nameOk) ImGui::TextColored(kWarn, "%s", TR("名称不能含 \\ / : * ? \" < > |，也不能以点开头", "The name cannot contain \\ / : * ? \" < > | or start with a dot"));
    if (nameOk && findModel(aiModels_, aiImportName_)) ImGui::TextColored(kWarn, "%s", TR("已有同名声线：导入会替换它。", "A voice with this name exists: it will be replaced."));
    ImGui::Checkbox("##aiimpconsent", &aiImportConsent_);
    ImGui::SameLine();
    ImGui::TextWrapped("%s", importConsentText());
    ImGui::PopTextWrapPos();
    const bool ok = !aiImportPth_.empty() && nameOk && aiImportConsent_ && !aiTask_.running();
    ImGui::BeginDisabled(!ok);
    if (ImGui::Button(TR("导入", "Import"), ImVec2(120 * dpi_, 0))) {
        aiStartTask(AiTask::Kind::Import);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(TR("取消", "Cancel"), ImVec2(120 * dpi_, 0))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void App::drawAiTrainCard() {
    ImGui::SeparatorText(TR("训练新声线", "Train a new voice"));
    const bool training = aiTask_.running() && aiTask_.kind() == AiTask::Kind::Train;
    const bool importing = aiTask_.running() && aiTask_.kind() == AiTask::Kind::Import;
    if (importing) {
        const AiStageLine st = aiTask_.lastStage();
        ImGui::TextColored(kAccent, "%s", TR("正在导入模型…", "Importing the model..."));
        if (!st.message.empty()) ImGui::TextDisabled("%s", st.message.c_str());
        return;
    }
    if (training) {
        const AiStageLine st = aiTask_.lastStage();
        const float overall = st.overall >= 0.0f ? st.overall : st.progress;
        std::string label = st.valid ? stageName(st.stage) : TR("启动中…", "Starting...");
        if (st.stage == "train" && st.totalEpochs > 0) label += fmt(TR(" · 第 %d / %d 轮", " · epoch %d / %d"), st.epoch, st.totalEpochs);
        if (st.etaS >= 0.0f) label += fmt(TR(" · 剩余约 %s", " · about %s left"), duration(st.etaS).c_str());
        ImGui::TextColored(kAccent, TR("正在训练「%s」", "Training \"%s\""), aiTrainedName_.c_str());
        ImGui::ProgressBar(std::max(0.0f, std::min(1.0f, overall)), ImVec2(-FLT_MIN, 0), fmt("%.0f%%", overall * 100.0f).c_str());
        ImGui::TextUnformatted(label.c_str());
        if (!st.message.empty()) ImGui::TextDisabled("%s", st.message.c_str());
        if (ImGui::Button(TR("停止训练", "Stop training"))) aiOpenPopup_ = "###aistop";
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("打开日志", "Open the log"))) openFolder(aiTask_.logFile());
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("%s", TR("训练时显卡会满载。可以关闭窗口（千声会在托盘里继续训练），但退出千声会停止训练。", "The GPU is fully loaded while training. You may close the window (QianSheng keeps training in the tray); exiting QianSheng stops it."));
        ImGui::PopStyleColor();
        const std::vector<std::string> tail = aiTask_.tail(8);
        if (!tail.empty()) {
            ImGui::BeginChild("##aitrainlog", ImVec2(0, 8.5f * ImGui::GetTextLineHeightWithSpacing()), ImGuiChildFlags_Borders);
            ImGui::PushStyleColor(ImGuiCol_Text, kDim);
            for (const auto& l : tail) ImGui::TextUnformatted(l.c_str());
            ImGui::PopStyleColor();
            ImGui::EndChild();
        }
        return;
    }

    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextWrapped("%s", TR("准备 10–30 分钟干净的目标声音录音（一个人说话或清唱，没有背景音乐、混响和多人对话），放进一个文件夹；支持 wav / flac / mp3 / ogg / m4a 等。训练全部在本机进行，不上传任何数据。RTX 4090 笔记本上，15 分钟录音训练 200 轮大约需要 30–60 分钟。",
                                "Prepare 10-30 minutes of clean recordings of the target voice (one person speaking or singing, no music, reverb or crosstalk) in one folder; wav / flac / mp3 / ogg / m4a and more work. Everything runs on this PC; nothing is uploaded."));
    ImGui::PopStyleColor();
    const float labelW = 128.0f * dpi_;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("录音文件夹", "Recordings"));
    ImGui::SameLine(labelW);
    if (ImGui::Button(TR("选择文件夹…", "Choose a folder..."))) {
        if (!g_folderPick.busy.exchange(true, std::memory_order_acq_rel)) {
            {
                std::lock_guard<std::mutex> lock(g_folderPick.mutex);
                g_folderPick.done = false;
                g_folderPick.picked = false;
                g_folderPick.path.clear();
            }
            try {
                std::thread([owner = hwnd_] {
                    std::string path;
                    const bool picked = pickFolder(owner, path);
                    {
                        std::lock_guard<std::mutex> lock(g_folderPick.mutex);
                        g_folderPick.path = std::move(path);
                        g_folderPick.picked = picked;
                        g_folderPick.done = true;
                    }
                }).detach();
            } catch (...) {
                g_folderPick.busy.store(false, std::memory_order_release);
            }
        }
    }
    if (g_folderPick.busy.load(std::memory_order_acquire)) {
        std::string pickedPath;
        bool picked = false;
        bool completed = false;
        {
            std::lock_guard<std::mutex> lock(g_folderPick.mutex);
            completed = g_folderPick.done;
            if (completed) {
                pickedPath = g_folderPick.path;
                picked = g_folderPick.picked;
                g_folderPick.done = false;
            }
        }
        if (picked) {
            aiTrainData_ = std::move(pickedPath);
            if (!aiTrainName_[0]) std::snprintf(aiTrainName_, sizeof aiTrainName_, "%s", baseName(aiTrainData_).c_str());
        }
        if (completed) g_folderPick.busy.store(false, std::memory_order_release);
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(aiTrainData_.empty() ? TR("（未选择）", "(none)") : aiTrainData_.c_str());
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("声线名称", "Voice name"));
    ImGui::SameLine(labelW);
    ImGui::SetNextItemWidth(260 * dpi_);
    ImGui::InputText("##aitrainname", aiTrainName_, sizeof aiTrainName_);
    const bool nameOk = validAiModelName(aiTrainName_);
    if (aiTrainName_[0] && !nameOk) {
        ImGui::SameLine();
        ImGui::TextColored(kWarn, "%s", TR("不能含 \\ / : * ? \" < > |，不能以点开头", "no \\ / : * ? \" < > |, no leading dot"));
    } else if (nameOk && findModel(aiModels_, aiTrainName_)) {
        ImGui::SameLine();
        ImGui::TextColored(kWarn, "%s", TR("已有同名声线：训练成功后会替换它", "exists: it is replaced when training succeeds"));
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("训练强度", "Training"));
    ImGui::SameLine(labelW);
    ImGui::SetNextItemWidth(260 * dpi_);
    const char* levels[4] = {TR("自动（按录音时长）", "Automatic (by length)"), TR("快速（100 轮）", "Quick (100 epochs)"), TR("标准（200 轮）", "Standard (200 epochs)"),
                             TR("精细（300 轮）", "Fine (300 epochs)")};
    ImGui::Combo("##aitrainlevel", &aiTrainLevel_, levels, 4);
    ImGui::Checkbox("##aiconsent", &aiTrainConsent_);
    ImGui::SameLine();
    ImGui::TextWrapped("%s", consentText());

    std::string why;
    if (!aiPaths_.programFound || !aiPaths_.envInstalled) why = TR("先安装 AI 环境（见下面）", "install the AI environment first (below)");
    else if (aiTask_.running()) why = TR("请等当前任务完成", "wait for the current task");
    else if (aiTrainData_.empty()) why = TR("选择录音文件夹", "choose the recordings folder");
    else if (!nameOk) why = TR("填写有效的声线名称", "enter a valid name");
    else if (!aiTrainConsent_) why = TR("勾选上面的授权确认", "tick the consent box");
    ImGui::BeginDisabled(!why.empty());
    if (ImGui::Button(TR("开始训练", "Start training"), ImVec2(160 * dpi_, 0))) aiStartTask(AiTask::Kind::Train);
    ImGui::EndDisabled();
    if (!why.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", why.c_str());
    } else if (s.ai.enabled && ai_.status().state == AiState::Ready) {
        ImGui::SameLine();
        ImGui::TextColored(kWarn, "%s", TR("训练时实时 AI 声线可能卡顿", "the real-time AI voice may stutter while training"));
    }
}

void App::drawAiEnvCard() {
    ImGui::SeparatorText(TR("AI 环境", "AI environment"));
    ImGui::Text(TR("位置：%s", "Location: %s"), aiPaths_.root.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton(TR("打开##aienv", "Open##aienv"))) {
        makeDirectory(aiPaths_.root);
        openFolder(aiPaths_.root);
    }
    if (!aiPaths_.programFound)
        wrappedColored(kErr, fmt(TR("缺少 AI 程序文件：%s（请使用完整的千声发布包）", "AI program files missing: %s (use the complete QianSheng package)"),
                                 joinPath(aiPaths_.programDir, "qs_ai").c_str()));
    if (!aiPaths_.rootAscii)
        wrappedColored(kWarn, TR("这个路径含中文或特殊字符，AI 工具无法使用：请在下面换一个纯英文路径（例如 C:\\QianSheng-AI）。",
                                 "This path has non-English characters, which the AI tools cannot use: choose a plain path below (e.g. C:\\QianSheng-AI)."));
    if (aiPaths_.envInstalled) ImGui::TextColored(kOk, "%s", TR("● 已安装", "● installed"));
    else ImGui::TextColored(kWarn, "%s", TR("● 未安装", "● not installed"));

    const bool checking = aiTask_.running() && aiTask_.kind() == AiTask::Kind::Doctor;
    if (checking) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", TR("正在检查…", "checking..."));
    } else if (aiDoctor_.valid) {
        ImGui::SameLine();
        if (aiDoctor_.cuda && !aiDoctor_.gpu.empty())
            ImGui::TextDisabled(TR("显卡 %s（%.0f GB）· PyTorch %s · Python %s", "GPU %s (%.0f GB) · PyTorch %s · Python %s"), aiDoctor_.gpu.c_str(), aiDoctor_.vramGb,
                                aiDoctor_.torch.c_str(), aiDoctor_.python.c_str());
        else
            ImGui::TextColored(kWarn, "%s", TR("没有可用的 NVIDIA 显卡（CUDA）：只能用 CPU，训练和实时都会非常慢。", "No usable NVIDIA GPU (CUDA): CPU only, training and real time will be very slow."));
        if (!aiDoctor_.weightsOk) wrappedColored(kWarn, TR("预训练权重缺失或损坏：点「安装 / 修复」重新下载。", "Pretrained weights missing or damaged: use Install / repair."));
        if (aiDoctor_.freeDiskGb >= 0.0f && aiDoctor_.freeDiskGb < 10.0f)
            wrappedColored(kWarn, fmt(TR("磁盘剩余 %.0f GB：训练需要几 GB 临时空间。", "%.0f GB free: training needs several GB of temporary space."), aiDoctor_.freeDiskGb));
        for (const auto& e : aiDoctor_.errors) ImGui::TextColored(kErr, "· %s", e.c_str());
    }

    const bool settingUp = aiTask_.running() && aiTask_.kind() == AiTask::Kind::Setup;
    if (settingUp) {
        const AiStageLine st = aiTask_.lastStage();
        ImGui::TextColored(kAccent, TR("正在安装：%s %s", "Installing: %s %s"), st.stage.c_str(), st.message.c_str());
        if (ImGui::SmallButton(TR("取消安装", "Cancel"))) aiTask_.cancel();
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("打开日志##setup", "Log##setup"))) openFolder(aiTask_.logFile());
        const std::vector<std::string> tail = aiTask_.tail(6);
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        for (const auto& l : tail) ImGui::TextUnformatted(l.c_str());
        ImGui::PopStyleColor();
    } else {
        ImGui::BeginDisabled(aiTask_.running() || !aiPaths_.envInstalled || !aiPaths_.programFound);
        if (ImGui::SmallButton(TR("检查环境", "Check"))) aiStartTask(AiTask::Kind::Doctor);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(aiTask_.running() || !aiPaths_.programFound || !aiPaths_.rootAscii);
        if (ImGui::SmallButton(aiPaths_.envInstalled ? TR("修复 / 更新…", "Repair / update...") : TR("一键安装（下载约 3 GB）…", "Install (about 3 GB download)..."))) aiOpenPopup_ = "###aisetup";
        ImGui::EndDisabled();
    }

    if (ImGui::TreeNode(TR("更改 AI 目录", "Change the AI folder"))) {
        ImGui::SetNextItemWidth(360 * dpi_);
        ImGui::InputText("##airoot", aiRootBuf_, sizeof aiRootBuf_);
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("应用##root", "Apply##root"))) {
            s.ai.root = aiRootBuf_;
            markDirty();
            aiRefresh();
            aiRunningKey_.clear();
            aiApply();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("自动##root", "Automatic##root"))) {
            aiRootBuf_[0] = 0;
            s.ai.root.clear();
            markDirty();
            aiRefresh();
            aiRunningKey_.clear();
            aiApply();
        }
        ImGui::TextDisabled("%s", TR("留空 = 自动（%LOCALAPPDATA%\\QianSheng\\ai 或 %USERPROFILE%\\QianSheng-AI 中已安装的那个）。路径必须是纯英文。",
                                     "Empty = automatic (whichever of %LOCALAPPDATA%\\QianSheng\\ai or %USERPROFILE%\\QianSheng-AI is installed). Plain ASCII paths only."));
        ImGui::TreePop();
    }
}

}  // namespace qs
