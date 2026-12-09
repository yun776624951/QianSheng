#include "child_process.h"

#include <atomic>
#include <cwchar>
#include <map>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace qs {

std::wstring quoteWinArg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
    std::wstring r = L"\"";
    for (size_t i = 0;; ++i) {
        size_t bs = 0;
        while (i < a.size() && a[i] == L'\\') { ++i; ++bs; }
        if (i == a.size()) {  // backslashes before the closing quote are doubled
            r.append(bs * 2, L'\\');
            break;
        }
        if (a[i] == L'"') {
            r.append(bs * 2 + 1, L'\\');
            r.push_back(L'"');
        } else {
            r.append(bs, L'\\');
            r.push_back(a[i]);
        }
    }
    r.push_back(L'"');
    return r;
}

#ifdef _WIN32

namespace {

struct CaseLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const { return _wcsicmp(a.c_str(), b.c_str()) < 0; }
};

// The current environment with `extra` applied, as a sorted CreateProcess block.
std::wstring environmentBlock(const std::vector<std::pair<std::wstring, std::wstring>>& extra) {
    std::map<std::wstring, std::wstring, CaseLess> vars;
    std::vector<std::wstring> drives;  // "=C:=C:\..." entries keep their place at the front
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += std::wcslen(p) + 1) {
            const std::wstring e(p);
            if (e[0] == L'=') { drives.push_back(e); continue; }
            const size_t eq = e.find(L'=');
            if (eq == std::wstring::npos) continue;
            vars[e.substr(0, eq)] = e.substr(eq + 1);
        }
        FreeEnvironmentStringsW(env);
    }
    for (const auto& kv : extra) vars[kv.first] = kv.second;
    std::wstring block;
    for (const auto& d : drives) { block += d; block.push_back(L'\0'); }
    for (const auto& kv : vars) {
        block += kv.first;
        block.push_back(L'=');
        block += kv.second;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

void closeH(HANDLE& h) {
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = nullptr;
}

std::string lastError(const char* what) {
    return std::string(what) + " failed (error " + std::to_string((unsigned long)GetLastError()) + ")";
}

}  // namespace

struct ChildProcess::Impl {
    HANDLE job = nullptr, proc = nullptr, outRead = nullptr, log = nullptr;
    DWORD pid = 0;
    bool inJob = false;
    std::thread reader;
    std::atomic<bool> readerDone{true};
    std::function<void(const std::string&)> onLine;

    void readLoop() {
        std::string line;
        char buf[4096];
        for (;;) {
            DWORD n = 0;
            if (!ReadFile(outRead, buf, sizeof buf, &n, nullptr) || n == 0) break;
            if (log) {
                DWORD w = 0;
                WriteFile(log, buf, n, &w, nullptr);
            }
            for (DWORD i = 0; i < n; ++i) {
                const char c = buf[i];
                if (c == '\n' || line.size() >= 65536) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (onLine) onLine(line);
                    line.clear();
                    if (c == '\n') continue;
                }
                line.push_back(c);
            }
        }
        if (!line.empty() && onLine) {
            if (line.back() == '\r') line.pop_back();
            onLine(line);
        }
        readerDone.store(true);
    }

    void joinReader() {
        if (!reader.joinable()) return;
        // The pipe closes when the last process of the job exits; if something else still holds
        // the write end, abort the blocking read instead of waiting forever.
        for (int i = 0; i < 200 && !readerDone.load(); ++i) Sleep(10);
        if (!readerDone.load()) CancelSynchronousIo((HANDLE)reader.native_handle());
        reader.join();
    }
};

ChildProcess::ChildProcess() : d_(new Impl) {}
ChildProcess::~ChildProcess() { close(); }

bool ChildProcess::start(const ChildOptions& o, std::string* error) {
    close();
    auto fail = [&](const std::string& e) {
        if (error) *error = e;
        close();
        return false;
    };
    Impl& d = *d_;
    SECURITY_ATTRIBUTES inherit = {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};

    HANDLE childIn = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    if (childIn == INVALID_HANDLE_VALUE) childIn = nullptr;
    HANDLE childOut = nullptr;
    if (!o.logFile.empty()) {
        // Shared for reading, so the UI can show the log while it is being written.
        d.log = CreateFileW(o.logFile.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            o.onLine ? nullptr : &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (d.log == INVALID_HANDLE_VALUE) d.log = nullptr;
    }
    if (o.onLine) {
        HANDLE w = nullptr;
        if (!CreatePipe(&d.outRead, &w, &inherit, 0)) { closeH(childIn); return fail(lastError("CreatePipe")); }
        SetHandleInformation(d.outRead, HANDLE_FLAG_INHERIT, 0);
        childOut = w;
    } else {
        childOut = d.log;  // may be null: output discarded
    }

    // Only these handles are inherited (not the app's other files, pipes or devices).
    HANDLE list[2];
    DWORD count = 0;
    if (childIn) list[count++] = childIn;
    if (childOut) list[count++] = childOut;
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<unsigned char> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    const bool listReady = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
    const bool haveList = listReady &&
                        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, count * sizeof(HANDLE), nullptr, nullptr);
    if (count > 0 && !haveList) {
        if (listReady) DeleteProcThreadAttributeList(attrs);
        closeH(childIn);
        if (o.onLine) closeH(childOut);
        return fail(lastError("process handle list"));
    }

    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = childIn;
    si.StartupInfo.hStdOutput = childOut;
    si.StartupInfo.hStdError = childOut;
    if (haveList) si.lpAttributeList = attrs;

    std::wstring cmd = quoteWinArg(o.exe);
    for (const auto& a : o.args) {
        cmd.push_back(L' ');
        cmd += quoteWinArg(a);
    }
    std::wstring envBlock = environmentBlock(o.env);

    auto cleanupStartup = [&]() {
        if (listReady) DeleteProcThreadAttributeList(attrs);
        closeH(childIn);
        if (o.onLine) closeH(childOut);
        else if (d.log) closeH(d.log);
    };

    d.job = CreateJobObjectW(nullptr, nullptr);
    if (!d.job) { cleanupStartup(); return fail(lastError("CreateJobObject")); }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(d.job, JobObjectExtendedLimitInformation, &li, sizeof(li))) {
        cleanupStartup();
        return fail(lastError("SetInformationJobObject"));
    }

    PROCESS_INFORMATION pi = {};
    const DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | (haveList ? EXTENDED_STARTUPINFO_PRESENT : 0);
    const BOOL ok = CreateProcessW(o.exe.c_str(), &cmd[0], nullptr, nullptr, count > 0, flags, &envBlock[0],
                                   o.cwd.empty() ? nullptr : o.cwd.c_str(), &si.StartupInfo, &pi);
    const DWORD createErr = GetLastError();
    cleanupStartup();
    if (!ok) {
        SetLastError(createErr);
        return fail(lastError("CreateProcess"));
    }
    d.proc = pi.hProcess;
    d.pid = pi.dwProcessId;
    if (!AssignProcessToJobObject(d.job, pi.hProcess)) {
        const DWORD jobErr = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        SetLastError(jobErr);
        return fail(lastError("AssignProcessToJobObject"));
    }
    d.inJob = true;
    if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        const DWORD resumeErr = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        SetLastError(resumeErr);
        return fail(lastError("ResumeThread"));
    }
    CloseHandle(pi.hThread);

    if (o.onLine) {
        d.onLine = o.onLine;
        d.readerDone.store(false);
        d.reader = std::thread([&d] { d.readLoop(); });
    }
    if (error) error->clear();
    return true;
}

bool ChildProcess::started() const { return d_->proc != nullptr; }

bool ChildProcess::running() const { return d_->proc && WaitForSingleObject(d_->proc, 0) == WAIT_TIMEOUT; }

bool ChildProcess::wait(unsigned ms) { return !d_->proc || WaitForSingleObject(d_->proc, ms) != WAIT_TIMEOUT; }

int ChildProcess::exitCode() const {
    DWORD code = 0;
    if (!d_->proc || !GetExitCodeProcess(d_->proc, &code) || code == STILL_ACTIVE) return -1;
    return (int)code;
}

unsigned long ChildProcess::pid() const { return d_->pid; }
void* ChildProcess::handle() const { return d_->proc; }
bool ChildProcess::inJob() const { return d_->inJob; }
bool ChildProcess::outputDone() const { return d_->readerDone.load(); }

void ChildProcess::terminate() {
    Impl& d = *d_;
    if (d.job) TerminateJobObject(d.job, 1);
    else if (d.proc && WaitForSingleObject(d.proc, 0) == WAIT_TIMEOUT) TerminateProcess(d.proc, 1);
    if (d.proc) WaitForSingleObject(d.proc, 1000);
    d.joinReader();
}

void ChildProcess::close() {
    Impl& d = *d_;
    if (d.proc || d.job) terminate();
    d.joinReader();
    closeH(d.outRead);
    closeH(d.log);
    closeH(d.proc);
    closeH(d.job);  // kill-on-close: nothing of the tree survives this
    d.pid = 0;
    d.inJob = false;
    d.onLine = nullptr;
}

#else  // ------------------------------------------------------------------ non-Windows stubs

struct ChildProcess::Impl {};
ChildProcess::ChildProcess() : d_(new Impl) {}
ChildProcess::~ChildProcess() = default;
bool ChildProcess::start(const ChildOptions&, std::string* error) {
    if (error) *error = "not supported on this platform";
    return false;
}
bool ChildProcess::started() const { return false; }
bool ChildProcess::running() const { return false; }
bool ChildProcess::wait(unsigned) { return true; }
int ChildProcess::exitCode() const { return -1; }
unsigned long ChildProcess::pid() const { return 0; }
void* ChildProcess::handle() const { return nullptr; }
bool ChildProcess::inJob() const { return false; }
bool ChildProcess::outputDone() const { return true; }
void ChildProcess::terminate() {}
void ChildProcess::close() {}

#endif

}  // namespace qs
