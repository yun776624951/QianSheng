// AI voice runtime: where the AI environment lives, the voice library, and the Python command-line
// tools (environment check and installation, training, model import) run in the background.
// Contract with the Python side: docs/ai-voice-design.md.
#pragma once
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include "child_process.h"

namespace qs {

struct AiPaths {
    std::string root;        // AI root (UTF-8); may not exist yet
    std::string python;      // <root>\env\Scripts\python.exe
    std::string programDir;  // the ai\ folder shipped next to QianSheng.exe (qs_ai\, rvc\, setup_env.ps1)
    bool envInstalled = false;
    bool programFound = false;
    bool rootAscii = true;   // the Python tools refuse non-ASCII roots
    std::string modelsDir() const;
    std::string logsDir() const;
    std::string assetsDir() const;
};

// Design section 3: QIANSHENG_AI_ROOT, then `settingsRoot`, then %LOCALAPPDATA%\QianSheng\ai, then
// %USERPROFILE%\QianSheng-AI - the first that has env\Scripts\python.exe. If none has, the
// explicit choice (env/settings) or else the first ASCII default is where setup installs.
AiPaths resolveAiPaths(const std::string& settingsRoot);
bool isAsciiPath(const std::string& p);

struct AiModelInfo {
    std::string dir;        // folder name under models\ (the id stored in the settings)
    std::string path;       // full folder path
    std::string name;       // display name (qs_model.json "name", else the folder name)
    std::string created;    // ISO time
    std::string source;     // trained | imported
    double datasetSeconds = 0.0;
    int epochs = 0;
    float medianF0 = 0.0f, f0P10 = 0.0f, f0P90 = 0.0f;  // 0 = unknown (imported models)
    bool hasIndex = false;
    double sizeMb = 0.0;
};
std::vector<AiModelInfo> listAiModels(const AiPaths& p);
// Deletes models\<dir> (never follows links; refuses names with path separators).
bool deleteAiModel(const AiPaths& p, const std::string& dir);
// Voice names become folder names: 1-40 characters, no \ / : * ? " < > | and no leading dot.
bool validAiModelName(const std::string& name);

// Semitones that move a speaker with median pitch userF0 to the model's median pitch (0 if unknown).
float aiAutoPitch(float modelMedianF0, float userF0);

// One "<TAG> {json}" progress line (QS_TRAIN / QS_SETUP / QS_IMPORT).
struct AiStageLine {
    bool valid = false;
    std::string stage, status, message, code;
    float progress = 0.0f;   // of the stage, 0..1
    float overall = -1.0f;   // of the whole job, 0..1 (-1 = not reported)
    int epoch = 0, totalEpochs = 0;
    float etaS = -1.0f;
    std::string name;        // QS_IMPORT: the stored model folder
};

struct AiDoctorReport {
    bool valid = false, ok = false, cuda = false, weightsOk = false;
    std::string gpu, torch, python;
    float vramGb = 0.0f, freeDiskGb = -1.0f;
    std::vector<std::string> errors, warnings;
};

// A background tool run (one at a time per object). Progress lines are parsed on the reader thread;
// the UI polls the getters every frame.
class AiTask {
public:
    enum class Kind { None, Doctor, Setup, Train, Import };
    bool start(Kind kind, ChildOptions o, std::string* error);
    void cancel();              // ends the whole process tree
    bool running() const;
    bool started() const { return kind_ != Kind::None; }
    Kind kind() const { return kind_; }
    int exitCode() const;       // -1 while running
    bool cancelled() const { return cancelled_; }
    AiStageLine lastStage() const;
    AiDoctorReport doctor() const;
    std::vector<std::string> tail(size_t maxLines) const;  // non-progress output lines
    std::string logFile() const { return logFile_; }
    void reset();               // forget a finished run

private:
    void onLine(const std::string& line);
    ChildProcess child_;
    Kind kind_ = Kind::None;
    bool cancelled_ = false;
    std::string logFile_;
    mutable std::mutex mu_;
    AiStageLine stage_;
    AiDoctorReport doctor_;
    std::deque<std::string> lines_;
};

// Command lines (the Python tools run from the shipped ai\ folder; QIANSHENG_AI_ROOT is passed so
// both sides agree on the root). The log goes to <root>\logs\<logName>.
ChildOptions aiPythonCommand(const AiPaths& p, const std::vector<std::wstring>& moduleAndArgs, const std::string& logName);
ChildOptions aiSetupCommand(const AiPaths& p, const std::string& logName);
std::string aiLogStamp();  // YYYYMMDD-HHMMSS
// Keeps the newest `keep` files of each kind (worker-, train-, setup-, doctor-, import-) in logs\.
void pruneAiLogs(const AiPaths& p, size_t keep);

}  // namespace qs
