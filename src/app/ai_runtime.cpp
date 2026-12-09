#include "ai_runtime.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <functional>
#include <map>
#include "../../third_party/json.hpp"
#include "platform.h"

namespace qs {

using nlohmann::json;

namespace {

// Non-throwing JSON accessors (the tools are ours, but a log line is still external input).
std::string jStr(const json& j, const char* k) {
    const auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get_ref<const std::string&>() : std::string();
}
double jNum(const json& j, const char* k, double def) {
    const auto it = j.find(k);
    if (it == j.end() || !it->is_number()) return def;
    const double v = it->get<double>();
    return std::isfinite(v) ? v : def;
}
bool jBool(const json& j, const char* k, bool def) {
    const auto it = j.find(k);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : def;
}
std::vector<std::string> jStrList(const json& j, const char* k) {
    std::vector<std::string> out;
    const auto it = j.find(k);
    if (it == j.end() || !it->is_array()) return out;
    for (const auto& e : *it) {
        if (e.is_string()) out.push_back(e.get<std::string>());
        if (out.size() >= 64) break;
    }
    return out;
}

bool hasPython(const std::string& root) { return !root.empty() && fileExists(joinPath(root, "env\\Scripts\\python.exe")); }

}  // namespace

std::string AiPaths::modelsDir() const { return joinPath(root, "models"); }
std::string AiPaths::logsDir() const { return joinPath(root, "logs"); }
std::string AiPaths::assetsDir() const { return joinPath(root, "assets"); }

bool isAsciiPath(const std::string& p) {
    for (unsigned char c : p)
        if (c >= 0x80) return false;
    return true;
}

AiPaths resolveAiPaths(const std::string& settingsRoot) {
    const std::string envRoot = environmentVariable("QIANSHENG_AI_ROOT");
    const std::string local = environmentVariable("LOCALAPPDATA");
    const std::string home = environmentVariable("USERPROFILE");
    std::vector<std::string> cands;
    if (!envRoot.empty()) cands.push_back(envRoot);
    if (!settingsRoot.empty()) cands.push_back(settingsRoot);
    if (!local.empty()) cands.push_back(joinPath(local, "QianSheng\\ai"));
    if (!home.empty()) cands.push_back(joinPath(home, "QianSheng-AI"));

    AiPaths p;
    for (const auto& c : cands)
        if (hasPython(c)) { p.root = c; break; }
    if (p.root.empty()) {
        // where setup will install: an explicit choice wins, else the first ASCII default
        if (!envRoot.empty()) p.root = envRoot;
        else if (!settingsRoot.empty()) p.root = settingsRoot;
        else {
            for (size_t i = 0; i < cands.size() && p.root.empty(); ++i)
                if (isAsciiPath(cands[i])) p.root = cands[i];
            if (p.root.empty()) {
                const std::string drive = environmentVariable("SystemDrive");
                p.root = (drive.empty() ? std::string("C:") : drive) + "\\QianSheng-AI";
            }
        }
    }
    while (p.root.size() > 3 && (p.root.back() == '\\' || p.root.back() == '/')) p.root.pop_back();
    p.python = joinPath(p.root, "env\\Scripts\\python.exe");
    p.envInstalled = fileExists(p.python);
    p.programDir = joinPath(exeDirectory(), "ai");
    p.programFound = fileExists(joinPath(p.programDir, "qs_ai\\worker.py"));
    p.rootAscii = isAsciiPath(p.root);
    return p;
}

std::vector<AiModelInfo> listAiModels(const AiPaths& p) {
    std::vector<AiModelInfo> out;
    const std::string models = p.modelsDir();
    for (const auto& dir : listSubdirectories(models)) {
        if (dir.empty() || dir[0] == '_' || dir[0] == '.') continue;  // temporary folders of the trainer
        AiModelInfo m;
        m.dir = dir;
        m.path = joinPath(models, dir);
        const std::string pth = joinPath(m.path, "model.pth");
        const long long pthSize = fileSize(pth);
        if (pthSize <= 0) continue;
        m.name = dir;
        std::string text;
        if (readFile(joinPath(m.path, "qs_model.json"), text)) {
            const json j = json::parse(text, nullptr, false);
            if (j.is_object()) {
                const std::string n = jStr(j, "name");
                if (!n.empty()) m.name = n;
                m.created = jStr(j, "created");
                m.source = jStr(j, "source");
                m.datasetSeconds = jNum(j, "dataset_seconds", 0.0);
                m.epochs = (int)jNum(j, "epochs", 0.0);
                m.medianF0 = (float)jNum(j, "median_f0", 0.0);
                m.f0P10 = (float)jNum(j, "f0_p10", 0.0);
                m.f0P90 = (float)jNum(j, "f0_p90", 0.0);
            }
        }
        const long long idx = fileSize(joinPath(m.path, "model.index"));
        m.hasIndex = idx > 0;
        m.sizeMb = (double)(pthSize + std::max(0LL, idx)) / (1024.0 * 1024.0);
        out.push_back(m);
    }
    std::sort(out.begin(), out.end(), [](const AiModelInfo& a, const AiModelInfo& b) {
        return a.created != b.created ? a.created > b.created : a.dir < b.dir;  // newest first
    });
    return out;
}

bool validAiModelName(const std::string& name) {
    if (name.empty() || name.size() > 120) return false;
    size_t chars = 0;
    for (unsigned char c : name) {
        if ((c & 0xC0) != 0x80) ++chars;
        if (c < 0x20 || std::string("\\/:*?\"<>|").find((char)c) != std::string::npos) return false;
    }
    if (chars > 40 || name[0] == '.' || name[0] == ' ' || name[0] == '_' || name.back() == '.' || name.back() == ' ') return false;
    std::string base = name.substr(0, name.find('.'));
    std::transform(base.begin(), base.end(), base.begin(), [](unsigned char c) { return (char)std::toupper(c); });
    static const char* const kReserved[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
                                            "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (const char* r : kReserved)
        if (base == r) return false;
    return true;
}

bool deleteAiModel(const AiPaths& p, const std::string& dir) {
    if (dir.empty() || dir == "." || dir == ".." || dir.find_first_of("\\/:") != std::string::npos) return false;
    return removeDirectoryTree(joinPath(p.modelsDir(), dir));
}

float aiAutoPitch(float modelMedianF0, float userF0) {
    if (!(modelMedianF0 > 0.0f) || !(userF0 > 0.0f)) return 0.0f;
    return std::max(-24.0f, std::min(24.0f, 12.0f * std::log2(modelMedianF0 / userF0)));
}

// ---------------------------------------------------------------- tasks

bool AiTask::start(Kind kind, ChildOptions o, std::string* error) {
    if (running()) {
        if (error) *error = "another AI task is still running";
        return false;
    }
    child_.close();
    {
        std::lock_guard<std::mutex> lk(mu_);
        stage_ = AiStageLine{};
        doctor_ = AiDoctorReport{};
        lines_.clear();
    }
    kind_ = kind;
    cancelled_ = false;
    logFile_ = wideToUtf8(o.logFile);
    o.onLine = [this](const std::string& line) { onLine(line); };
    if (!child_.start(o, error)) {
        kind_ = Kind::None;
        return false;
    }
    return true;
}

void AiTask::cancel() {
    if (!child_.started()) return;
    cancelled_ = true;
    child_.terminate();
}

bool AiTask::running() const { return child_.started() && (child_.running() || !child_.outputDone()); }

int AiTask::exitCode() const { return running() ? -1 : child_.exitCode(); }

AiStageLine AiTask::lastStage() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stage_;
}

AiDoctorReport AiTask::doctor() const {
    std::lock_guard<std::mutex> lk(mu_);
    return doctor_;
}

std::vector<std::string> AiTask::tail(size_t maxLines) const {
    std::lock_guard<std::mutex> lk(mu_);
    const size_t n = std::min(maxLines, lines_.size());
    return std::vector<std::string>(lines_.end() - (std::ptrdiff_t)n, lines_.end());
}

void AiTask::reset() {
    child_.close();
    kind_ = Kind::None;
    cancelled_ = false;
    std::lock_guard<std::mutex> lk(mu_);
    stage_ = AiStageLine{};
    doctor_ = AiDoctorReport{};
    lines_.clear();
}

void AiTask::onLine(const std::string& line) {
    static const char* const kTags[] = {"QS_TRAIN ", "QS_SETUP ", "QS_IMPORT ", "QS_DOCTOR "};
    for (const char* tag : kTags) {
        const size_t tl = std::char_traits<char>::length(tag);
        if (line.compare(0, tl, tag) != 0) continue;
        const json j = json::parse(line.begin() + (std::ptrdiff_t)tl, line.end(), nullptr, false);
        if (!j.is_object()) break;  // keep it as a plain line
        std::lock_guard<std::mutex> lk(mu_);
        if (tag[3] == 'D') {
            AiDoctorReport r;
            r.valid = true;
            r.ok = jBool(j, "ok", false);
            r.cuda = jBool(j, "cuda", false);
            r.weightsOk = jBool(j, "weights_ok", false);
            r.gpu = jStr(j, "gpu");
            r.torch = jStr(j, "torch");
            r.python = jStr(j, "python");
            r.vramGb = (float)jNum(j, "vram_gb", 0.0);
            r.freeDiskGb = (float)jNum(j, "free_disk_gb", -1.0);
            r.errors = jStrList(j, "errors");
            r.warnings = jStrList(j, "warnings");
            doctor_ = r;
        } else {
            AiStageLine s;
            s.valid = true;
            s.stage = jStr(j, "stage");
            s.status = jStr(j, "status");
            s.message = jStr(j, "message");
            s.code = jStr(j, "code");
            s.name = jStr(j, "name");
            s.progress = (float)jNum(j, "progress", 0.0);
            s.overall = (float)jNum(j, "overall", -1.0);
            s.epoch = (int)jNum(j, "epoch", 0.0);
            s.totalEpochs = (int)jNum(j, "total_epochs", 0.0);
            s.etaS = (float)jNum(j, "eta_s", -1.0);
            if (tag[3] == 'I') {  // QS_IMPORT reports {"ok": bool, ...}
                const auto it = j.find("ok");
                if (it != j.end() && it->is_boolean()) s.status = it->get<bool>() ? "ok" : "error";
            }
            stage_ = s;
        }
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    lines_.push_back(line.size() > 600 ? line.substr(0, 600) + "..." : line);
    while (lines_.size() > 300) lines_.pop_front();
}

std::string aiLogStamp() {
    char b[32] = "00000000-000000";
    const std::time_t t = std::time(nullptr);
    if (const std::tm* tm = std::localtime(&t))  // UI thread only
        std::snprintf(b, sizeof b, "%04d%02d%02d-%02d%02d%02d", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec);
    return b;
}

ChildOptions aiPythonCommand(const AiPaths& p, const std::vector<std::wstring>& moduleAndArgs, const std::string& logName) {
    ChildOptions o;
    o.exe = utf8ToWide(p.python);
    o.args = {L"-E", L"-s", L"-u", L"-X", L"utf8", L"-m"};
    o.args.insert(o.args.end(), moduleAndArgs.begin(), moduleAndArgs.end());
    o.cwd = utf8ToWide(p.programDir);
    makeDirectory(p.root);
    makeDirectory(p.logsDir());
    o.logFile = utf8ToWide(joinPath(p.logsDir(), logName));
    o.env = {{L"QIANSHENG_AI_ROOT", utf8ToWide(p.root)}};
    return o;
}

ChildOptions aiSetupCommand(const AiPaths& p, const std::string& logName) {
    ChildOptions o;
    std::string sysRoot = environmentVariable("SystemRoot");
    if (sysRoot.empty()) sysRoot = "C:\\Windows";
    o.exe = utf8ToWide(joinPath(sysRoot, "System32\\WindowsPowerShell\\v1.0\\powershell.exe"));
    o.args = {L"-NoLogo", L"-NoProfile", L"-NonInteractive", L"-ExecutionPolicy", L"Bypass",
              L"-File", utf8ToWide(joinPath(p.programDir, "setup_env.ps1")), L"-Root", utf8ToWide(p.root)};
    o.cwd = utf8ToWide(p.programDir);
    makeDirectory(p.root);
    makeDirectory(p.logsDir());
    o.logFile = utf8ToWide(joinPath(p.logsDir(), logName));
    return o;
}

void pruneAiLogs(const AiPaths& p, size_t keep) {
    static const char* const kKinds[] = {"worker-", "train-", "setup-", "doctor-", "import-"};
    const std::string dir = p.logsDir();
    std::map<std::string, std::vector<std::string>> groups;  // prefix + extension -> names
    for (const auto& f : listFiles(dir)) {
        for (const char* k : kKinds) {
            if (f.compare(0, std::char_traits<char>::length(k), k) != 0) continue;
            const size_t dot = f.find_last_of('.');
            groups[std::string(k) + (dot == std::string::npos ? "" : f.substr(dot))].push_back(f);
            break;
        }
    }
    for (auto& g : groups) {
        auto& v = g.second;
        if (v.size() <= keep) continue;
        std::sort(v.begin(), v.end(), std::greater<std::string>());  // names carry the time stamp
        for (size_t i = keep; i < v.size(); ++i) removeFile(joinPath(dir, v[i]));
    }
}

}  // namespace qs
