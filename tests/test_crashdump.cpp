// E4: a child copy of this program crashes on purpose. With the handler installed it must leave a
// minidump (MDMP magic, not empty) and a one-line note and exit quietly with a non-zero code;
// without the handler the same crash must leave nothing behind. The parent then checks
// newestCrashDump() and cleanCrashDumps(). The handler is never installed in this process itself:
// that would kill ctest. Windows-only: skipped (77) elsewhere.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#include "app/crashdump.h"
#include "app/platform.h"
#include "support/check.h"

namespace fs = std::filesystem;

namespace {

std::wstring selfPath() {
    wchar_t buf[MAX_PATH * 4] = {0};
    const DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return std::wstring(buf, n);
}

// Child mode. The error mode only keeps Windows from showing its own crash dialog when the
// filter declines the crash, which is a test failure and must not block the run.
int runCrashChild(const char* dir, bool withHandler) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (withHandler && !qs::installCrashHandler(dir)) {
        std::printf("child: installCrashHandler('%s') failed\n", dir);
        std::fflush(stdout);
        return 3;
    }
    std::printf("child: crashing with the handler %s\n", withHandler ? "installed" : "not installed");
    std::fflush(stdout);
    RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    return 0;  // not reached
}

// Starts this program again with args and waits up to 15 s. Returns the exit code, or -1 when the
// child could not be started; timedOut tells that apart from a normal exit.
int runSelf(const std::wstring& args, bool& timedOut) {
    timedOut = false;
    std::wstring command = L"\"" + selfPath() + L"\" " + args;
    STARTUPINFOW startup;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child;
    ZeroMemory(&child, sizeof(child));
    if (!CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child)) {
        QS_CHECK(false, "CreateProcessW failed (error %lu)", GetLastError());
        return -1;
    }
    DWORD exitCode = 0;
    if (WaitForSingleObject(child.hProcess, 15000) != WAIT_OBJECT_0) {
        timedOut = true;
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 2000);
    } else {
        GetExitCodeProcess(child.hProcess, &exitCode);
    }
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return (int)exitCode;
}

// Regular files in dir whose name ends with suffix.
int countFiles(const std::string& dir, const char* suffix) {
    const size_t suffixLen = std::strlen(suffix);
    int n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(qs::utf8ToWide(dir), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (!it->is_regular_file(typeEc) || typeEc) continue;
        const std::string name = qs::wideToUtf8(it->path().filename().wstring());
        if (name.size() >= suffixLen && name.compare(name.size() - suffixLen, suffixLen, suffix) == 0) ++n;
    }
    return n;
}

// Full path of the first *.dmp in dir, "" when there is none.
std::string firstDump(const std::string& dir) {
    std::error_code ec;
    for (fs::directory_iterator it(qs::utf8ToWide(dir), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (!it->is_regular_file(typeEc) || typeEc) continue;
        const std::string name = qs::wideToUtf8(it->path().filename().wstring());
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".dmp") == 0) return qs::joinPath(dir, name);
    }
    return std::string();
}

std::string fileNameOf(const std::string& path) {
    const size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--crash") == 0) return runCrashChild(argv[2], true);
    if (argc >= 2 && std::strcmp(argv[1], "--crash-nohandler") == 0) return runCrashChild("", false);

    // 1. A private folder in the system temp directory; nothing of an earlier run may be left.
    std::error_code ec;
    const fs::path temp = fs::temp_directory_path(ec);
    if (ec) {
        std::puts("SKIPPED: no system temp directory");
        return 77;
    }
    const fs::path dirPath = temp / ("qs-crashdump-test-" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(dirPath, ec);
    fs::create_directories(dirPath, ec);
    if (ec || !fs::is_directory(dirPath)) {
        std::puts("SKIPPED: cannot create a private temp directory");
        return 77;
    }
    const std::string dir = qs::wideToUtf8(dirPath.wstring());
    QS_INFO("dump directory: %s", dir.c_str());

    // 2. Nothing there yet, and a crash without the handler leaves nothing behind.
    QS_CHECK(qs::newestCrashDump(dir).empty(), "newestCrashDump found a dump in an empty folder");
    bool timedOut = false;
    const int noHandler = runSelf(L"--crash-nohandler", timedOut);
    QS_CHECK(!timedOut, "the child without a handler did not exit within 15 s");
    QS_CHECK(noHandler != 0, "the child without a handler exited with code %d", noHandler);
    QS_CHECK(qs::newestCrashDump(dir).empty(), "a crash without the handler produced a dump");
    QS_CHECK(countFiles(dir, "") == 0, "a crash without the handler left %d file(s) behind", countFiles(dir, ""));

    // 3. The same crash with the handler: a dump and a note, and a quiet non-zero exit.
    const int withHandler = runSelf(L"--crash \"" + qs::utf8ToWide(dir) + L"\"", timedOut);
    QS_CHECK(!timedOut, "the child with the handler did not exit within 15 s");
    QS_CHECK(withHandler != 0, "the child with the handler exited with code %d", withHandler);
    const std::string dump = qs::newestCrashDump(dir);
    QS_CHECK(!dump.empty(), "no dump after a crash with the handler installed");
    QS_CHECK(countFiles(dir, ".dmp") == 1, "expected exactly one dump, found %d", countFiles(dir, ".dmp"));
    QS_CHECK(firstDump(dir) == dump, "newestCrashDump returned '%s', the folder holds '%s'", dump.c_str(), firstDump(dir).c_str());
    std::string note;
    if (!dump.empty()) {
        const std::string name = fileNameOf(dump);
        QS_CHECK(name.size() == 22 && name.compare(0, 3, "qs-") == 0 && name.compare(18, 4, ".dmp") == 0, "unexpected dump name '%s'", name.c_str());
        std::string data;
        QS_CHECK(qs::readFile(dump, data), "cannot read the dump '%s'", dump.c_str());
        QS_CHECK(!data.empty(), "the dump is empty");
        QS_CHECK(data.size() >= 4 && data.compare(0, 4, "MDMP") == 0, "the dump (%zu bytes) does not start with MDMP", data.size());
        QS_INFO("dump: %s (%zu bytes)", dump.c_str(), data.size());
        note = dump.substr(0, dump.size() - 4) + ".txt";
        QS_CHECK(qs::fileExists(note), "the note '%s' is missing", note.c_str());
        std::string noteText;
        QS_CHECK(qs::readFile(note, noteText), "cannot read the note '%s'", note.c_str());
        QS_CHECK(noteText.find("0xC0000005") != std::string::npos, "the note does not name the exception code: %s", noteText.c_str());
        QS_CHECK(noteText.find("exception") != std::string::npos, "the note is not the expected one-liner: %s", noteText.c_str());
        QS_INFO("note: %s", noteText.c_str());
    }

    // 4. Four older dumps (year 2000: older than any clock this test can run on): the two newest
    //    survive cleanCrashDumps(), and the note of the kept dump stays with it.
    for (int i = 1; i <= 4; ++i) {
        char fake[64];
        std::snprintf(fake, sizeof fake, "qs-2000%02d01-000000.dmp", i);
        QS_CHECK(qs::writeFileAtomic(qs::joinPath(dir, fake), "fake dump"), "cannot write %s", fake);
    }
    QS_CHECK(countFiles(dir, ".dmp") == 5, "expected 5 dumps, found %d", countFiles(dir, ".dmp"));
    const int removed = qs::cleanCrashDumps(dir, 2);
    QS_CHECK(removed == 3, "cleanCrashDumps(dir, 2) removed %d files, expected 3", removed);
    QS_CHECK(countFiles(dir, ".dmp") == 2, "expected 2 dumps after the cleanup, found %d", countFiles(dir, ".dmp"));
    QS_CHECK(qs::newestCrashDump(dir) == dump, "the newest dump after the cleanup is '%s', expected '%s'", qs::newestCrashDump(dir).c_str(),
             dump.c_str());
    QS_CHECK(!note.empty() && qs::fileExists(note), "the note of the kept dump was removed");
    QS_CHECK(qs::cleanCrashDumps(dir, 0) == 3, "cleanCrashDumps(dir, 0) did not remove the 2 dumps and the 1 note");
    QS_CHECK(qs::newestCrashDump(dir).empty(), "a dump survived cleanCrashDumps(dir, 0)");

    if (qstest::failures() == 0) {
        fs::remove_all(dirPath, ec);
    } else {
        QS_INFO("evidence kept in %s", dir.c_str());
    }
    return qsTestResult();
}

#else

#include <cstdio>

int main() { std::puts("SKIPPED: Windows-only"); return 77; }

#endif
