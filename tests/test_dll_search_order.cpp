// QS-105: an executable linked like QianSheng.exe (/DEPENDENTLOADFLAG:0x800) must load winmm.dll
// from System32 even though a decoy winmm.dll sits next to it (CMake builds the decoy for MSVC).
// If the decoy were used, this program could not even start: the decoy exports no timeGetTime.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#include <cwchar>
#include <cwctype>
#include <string>
#include "support/check.h"

static std::wstring lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)std::towlower(c);
    return s;
}

int main() {
    (void)timeGetTime();  // static import from winmm.dll
    wchar_t loaded[MAX_PATH] = {0}, sys[MAX_PATH] = {0}, self[MAX_PATH] = {0};
    GetModuleFileNameW(GetModuleHandleW(L"winmm.dll"), loaded, MAX_PATH);
    GetSystemDirectoryW(sys, MAX_PATH);
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir(self);
    dir = dir.substr(0, dir.find_last_of(L"\\/"));
    const bool decoyPresent = GetFileAttributesW((dir + L"\\winmm.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    std::printf("winmm.dll loaded from: %ls (decoy next to the exe: %s)\n", loaded, decoyPresent ? "yes" : "no");
    QS_CHECK(lower(loaded).rfind(lower(sys), 0) == 0, "winmm.dll was not loaded from %ls", sys);
    return qsTestResult();
}
#else
int main() { return 0; }
#endif
