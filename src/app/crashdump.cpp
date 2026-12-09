// src/app/crashdump.cpp
#include "crashdump.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

#include "platform.h"

namespace qs {

namespace {

namespace fs = std::filesystem;

// The filter can run on any thread while the heap or the loader lock is already broken, so it
// uses nothing but these buffers, its own stack and Win32: the directory was copied here by
// installCrashHandler(), the file names are built on the stack.
constexpr size_t kMaxDirChars = 960;  // leaves room for "\qs-YYYYMMDD-HHMMSS.dmp" inside wsprintfW's 1024-character limit
constexpr size_t kMaxPathChars = 1024;
wchar_t g_dumpDir[kMaxDirChars] = {0};  // "" until installCrashHandler() succeeded

fs::path toPath(const std::string& utf8) { return fs::path(utf8ToWide(utf8)); }

std::string fromPath(const fs::path& p) { return wideToUtf8(p.wstring()); }

bool endsWith(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// Names of the *.dmp files in dir, newest first. "Newest" is by name: the filter stamps them
// YYYYMMDD-HHMMSS, and modification times cannot tell apart dumps written in the same second.
std::vector<std::string> dumpNames(const std::string& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    fs::directory_iterator it(toPath(dir), ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (!it->is_regular_file(typeEc) || typeEc) continue;
        const std::string name = fromPath(it->path().filename());
        if (endsWith(name, ".dmp")) names.push_back(name);
    }
    std::sort(names.begin(), names.end(), std::greater<std::string>());
    return names;
}

LONG WINAPI crashFilter(EXCEPTION_POINTERS* info) {
    if (g_dumpDir[0] == 0 || !info || !info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[32];
    if (wsprintfW(name, L"qs-%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond) < 0)
        return EXCEPTION_CONTINUE_SEARCH;
    wchar_t dmpPath[kMaxPathChars], notePath[kMaxPathChars];
    if (wsprintfW(dmpPath, L"%s\\%s.dmp", g_dumpDir, name) < 0) return EXCEPTION_CONTINUE_SEARCH;
    if (wsprintfW(notePath, L"%s\\%s.txt", g_dumpDir, name) < 0) return EXCEPTION_CONTINUE_SEARCH;

    // CREATE_NEW: an earlier dump is never overwritten.
    HANDLE dump = CreateFileW(dmpPath, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dump == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
    MINIDUMP_EXCEPTION_INFORMATION mei = {GetCurrentThreadId(), info, TRUE};
    const BOOL dumped = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), dump,
                                           (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                                           &mei, nullptr, nullptr);
    CloseHandle(dump);
    if (!dumped) {
        DeleteFileW(dmpPath);  // a half-written dump must not be reported as a crash on the next start
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // One line next to the dump: what happened, without opening the dump.
    const EXCEPTION_RECORD* rec = info->ExceptionRecord;
    wchar_t modulePath[MAX_PATH] = {0};
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(rec->ExceptionAddress), &module) &&
        module)
        GetModuleFileNameW(module, modulePath, (DWORD)(sizeof(modulePath) / sizeof(modulePath[0])));
    if (!modulePath[0]) lstrcpyW(modulePath, L"(unknown module)");

    wchar_t line[kMaxPathChars];
    const int lineChars = wsprintfW(line, L"exception 0x%08lX at 0x%p in %s\r\n", (unsigned long)rec->ExceptionCode, rec->ExceptionAddress,
                                    modulePath);
    if (lineChars <= 0) return EXCEPTION_CONTINUE_SEARCH;
    char note[3 * kMaxPathChars];
    const int noteBytes = WideCharToMultiByte(CP_UTF8, 0, line, lineChars, note, (int)sizeof(note), nullptr, nullptr);
    if (noteBytes <= 0) return EXCEPTION_CONTINUE_SEARCH;
    HANDLE noteFile = CreateFileW(notePath, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (noteFile == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
    DWORD put = 0;
    const BOOL wrote = WriteFile(noteFile, note, (DWORD)noteBytes, &put, nullptr);
    CloseHandle(noteFile);
    if (!wrote || put != (DWORD)noteBytes) return EXCEPTION_CONTINUE_SEARCH;

    // Quiet exit: no "program has stopped working" dialog, nothing reported to Microsoft.
    TerminateProcess(GetCurrentProcess(), 1);
    return EXCEPTION_CONTINUE_SEARCH;  // only reached when TerminateProcess itself failed
}

}  // namespace

bool installCrashHandler(const std::string& dir) {
    if (dir.empty() || !makeDirectory(dir)) return false;
    std::wstring w = utf8ToWide(dir);
    while (w.size() > 1 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    if (w.empty() || w.size() >= kMaxDirChars) return false;
    std::copy(w.begin(), w.end(), g_dumpDir);
    g_dumpDir[w.size()] = 0;
    SetUnhandledExceptionFilter(&crashFilter);
    return true;
}

std::string newestCrashDump(const std::string& dir) {
    const std::vector<std::string> names = dumpNames(dir);
    return names.empty() ? std::string() : joinPath(dir, names.front());
}

int cleanCrashDumps(const std::string& dir, int keepNewest) {
    const std::vector<std::string> names = dumpNames(dir);
    const size_t keep = keepNewest > 0 ? (size_t)keepNewest : 0;
    int removed = 0;
    for (size_t i = keep; i < names.size(); ++i) {
        if (removeFile(joinPath(dir, names[i]))) ++removed;
        const std::string note = names[i].substr(0, names[i].size() - 4) + ".txt";
        if (removeFile(joinPath(dir, note))) ++removed;
    }
    return removed;
}

}  // namespace qs

#else  // ------------------------------------------------------------------ non-Windows stubs

namespace qs {

bool installCrashHandler(const std::string&) { return false; }
std::string newestCrashDump(const std::string&) { return std::string(); }
int cleanCrashDumps(const std::string&, int) { return 0; }

}  // namespace qs

#endif
