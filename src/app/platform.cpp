#include "platform.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <filesystem>
#endif

namespace qs {

#ifdef _WIN32

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::string exeDirectory() {
    wchar_t buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, n);
    const size_t k = p.find_last_of(L"\\/");
    if (k != std::wstring::npos) p.resize(k);
    return wideToUtf8(p);
}

static bool dirWritable(const std::wstring& dir) {
    const std::wstring probe = dir + L"\\.qs_write_test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

std::string configDirectory() {
    static std::string cached;
    if (!cached.empty()) return cached;
    const std::wstring exe = utf8ToWide(exeDirectory());
    // Portable mode: keep settings next to the exe unless that folder is read-only
    // (e.g. Program Files) - then use %APPDATA%\QianSheng.
    if (dirWritable(exe)) {
        cached = exeDirectory();
        return cached;
    }
    wchar_t appdata[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
        std::wstring d = std::wstring(appdata) + L"\\QianSheng";
        CreateDirectoryW(d.c_str(), nullptr);
        cached = wideToUtf8(d);
    } else {
        cached = exeDirectory();
    }
    return cached;
}

std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    const char last = a.back();
    return (last == '\\' || last == '/') ? a + b : a + "\\" + b;
}

bool fileExists(const std::string& p) {
    const DWORD a = GetFileAttributesW(utf8ToWide(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool readFile(const std::string& p, std::string& out) {
    HANDLE h = CreateFileW(utf8ToWide(p).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > (64 << 20)) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    const BOOL ok = out.empty() ? TRUE : ReadFile(h, &out[0], (DWORD)out.size(), &got, nullptr);
    CloseHandle(h);
    return ok && got == out.size();
}

bool writeFileAtomic(const std::string& p, const std::string& data) {
    const std::wstring wp = utf8ToWide(p), tmp = wp + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &put, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || put != data.size()) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), wp.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool makeDirectory(const std::string& p) {
    const std::wstring w = utf8ToWide(p);
    if (CreateDirectoryW(w.c_str(), nullptr)) return true;
    const DWORD a = GetFileAttributesW(w.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool renameFile(const std::string& from, const std::string& to) {
    return MoveFileExW(utf8ToWide(from).c_str(), utf8ToWide(to).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool copyFile(const std::string& from, const std::string& to) {
    return CopyFileW(utf8ToWide(from).c_str(), utf8ToWide(to).c_str(), FALSE) != 0;
}

std::vector<std::string> listSubdirectories(const std::string& dir) {
    std::vector<std::string> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((utf8ToWide(dir) + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        out.push_back(wideToUtf8(n));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

static bool removeTreeW(const std::wstring& dir) {
    const DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return true;
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) return RemoveDirectoryW(dir.c_str()) != 0;  // the link, not its target
    bool ok = true;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            const std::wstring p = dir + L"\\" + n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                ok = removeTreeW(p) && ok;
            } else {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                ok = DeleteFileW(p.c_str()) != 0 && ok;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(dir.c_str()) != 0 && ok;
}

bool removeDirectoryTree(const std::string& dir) {
    if (dir.size() < 4) return false;  // never a drive root
    return removeTreeW(utf8ToWide(dir));
}

double ageSeconds(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(utf8ToWide(path).c_str(), GetFileExInfoStandard, &a)) return -1.0;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const auto u64 = [](const FILETIME& f) { return ((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime; };
    const unsigned long long t = u64(a.ftLastWriteTime), n = u64(now);
    return n >= t ? (double)(n - t) / 1e7 : 0.0;
}

std::vector<std::string> listFiles(const std::string& dir) {
    std::vector<std::string> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((utf8ToWide(dir) + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        out.push_back(wideToUtf8(fd.cFileName));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

long long fileSize(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(utf8ToWide(path).c_str(), GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return -1;
    return ((long long)a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

bool removeFile(const std::string& path) { return DeleteFileW(utf8ToWide(path).c_str()) != 0; }

std::string environmentVariable(const char* name) {
    const std::wstring n = utf8ToWide(name);
    const DWORD len = GetEnvironmentVariableW(n.c_str(), nullptr, 0);
    if (len == 0) return std::string();
    std::wstring v((size_t)len, L'\0');
    const DWORD got = GetEnvironmentVariableW(n.c_str(), &v[0], len);
    v.resize(got < len ? got : 0);
    return wideToUtf8(v);
}

static void shellOpenAsync(const std::string& target) {
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;
    if (busy.test_and_set(std::memory_order_acquire)) return;
    try {
        std::thread([target] {
            const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            ShellExecuteW(nullptr, L"open", utf8ToWide(target).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            if (SUCCEEDED(init)) CoUninitialize();
            busy.clear(std::memory_order_release);
        }).detach();
    } catch (...) {
        busy.clear(std::memory_order_release);
    }
}

void openUrl(const std::string& url) { shellOpenAsync(url); }

void openFolder(const std::string& p) { shellOpenAsync(p); }

bool pickAudioFile(void* owner, std::string& out) {
    wchar_t file[MAX_PATH * 4] = {0};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (HWND)owner;
    ofn.lpstrFilter = L"Audio (*.wav;*.mp3;*.flac)\0*.wav;*.mp3;*.flac\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)(sizeof(file) / sizeof(file[0]));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    out = wideToUtf8(file);
    return true;
}

bool pickJsonFile(void* owner, bool save, std::string& out) {
    wchar_t file[MAX_PATH * 4] = {0};
    if (save) wcscpy_s(file, L"preset.json");
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (HWND)owner;
    ofn.lpstrFilter = L"Preset (*.json)\0*.json\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)(sizeof(file) / sizeof(file[0]));
    ofn.lpstrDefExt = L"json";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL ok = save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    if (!ok) return false;
    out = wideToUtf8(file);
    return true;
}

bool pickFolder(void* owner, std::string& out) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool picked = false;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void**)&dlg))) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        if (SUCCEEDED(dlg->Show((HWND)owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    out = wideToUtf8(path);
                    picked = true;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return picked;
}

bool pickModelFile(void* owner, bool index, std::string& out) {
    wchar_t file[MAX_PATH * 4] = {0};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (HWND)owner;
    ofn.lpstrFilter = index ? L"RVC index (*.index)\0*.index\0All files\0*.*\0" : L"RVC model (*.pth)\0*.pth\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)(sizeof(file) / sizeof(file[0]));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    out = wideToUtf8(file);
    return true;
}

static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

bool autostartEnabled() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    const LONG r = RegQueryValueExW(k, L"QianSheng", nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

void setAutostart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t exe[MAX_PATH * 4];
        const DWORD n = GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
        const std::wstring cmd = L"\"" + std::wstring(exe, n) + L"\" --minimized";
        RegSetValueExW(k, L"QianSheng", 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"QianSheng");
    }
    RegCloseKey(k);
}

bool microphonePrivacyBlocked() {
    // HKCU\...\CapabilityAccessManager\ConsentStore\microphone  Value = "Deny"
    // and the "NonPackaged" subkey (desktop apps).
    auto denied = [](const wchar_t* sub) {
        HKEY k;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
        wchar_t v[32] = {0};
        DWORD sz = sizeof(v), type = 0;
        const LONG r = RegQueryValueExW(k, L"Value", nullptr, &type, (LPBYTE)v, &sz);
        RegCloseKey(k);
        return r == ERROR_SUCCESS && type == REG_SZ && lstrcmpiW(v, L"Deny") == 0;
    };
    const wchar_t* base = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone";
    const std::wstring np = std::wstring(base) + L"\\NonPackaged";
    return denied(base) || denied(np.c_str());
}

#else  // ------------------------------------------------------------------ non-Windows stubs

std::wstring utf8ToWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
std::string wideToUtf8(const std::wstring& s) { return std::string(s.begin(), s.end()); }
std::string exeDirectory() { return "."; }
std::string configDirectory() { return "."; }
std::string joinPath(const std::string& a, const std::string& b) { return a.empty() ? b : a + "/" + b; }
bool fileExists(const std::string& p) { std::ifstream f(p); return f.good(); }
bool readFile(const std::string& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}
bool writeFileAtomic(const std::string& p, const std::string& data) {
    std::ofstream f(p + ".tmp", std::ios::binary);
    if (!f) return false;
    f << data;
    f.close();
    return std::rename((p + ".tmp").c_str(), p.c_str()) == 0;
}
bool makeDirectory(const std::string& p) {
    struct stat st;
    return ::mkdir(p.c_str(), 0755) == 0 || (::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
}
bool renameFile(const std::string& from, const std::string& to) { return std::rename(from.c_str(), to.c_str()) == 0; }
bool copyFile(const std::string& from, const std::string& to) {
    std::ifstream in(from, std::ios::binary);
    if (!in) return false;
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    out << in.rdbuf();
    return (bool)out;
}
std::vector<std::string> listSubdirectories(const std::string&) { return {}; }
bool removeDirectoryTree(const std::string& dir) {
    if (dir.size() < 4) return false;  // never a root, as on Windows
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) return false;  // nothing to remove
    std::filesystem::remove_all(dir, ec);
    return !ec;
}
double ageSeconds(const std::string&) { return -1.0; }
std::vector<std::string> listFiles(const std::string&) { return {}; }
long long fileSize(const std::string& p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) ? (long long)st.st_size : -1;
}
bool removeFile(const std::string& p) { return std::remove(p.c_str()) == 0; }
std::string environmentVariable(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}
void openUrl(const std::string&) {}
void openFolder(const std::string&) {}
bool pickAudioFile(void*, std::string&) { return false; }
bool pickJsonFile(void*, bool, std::string&) { return false; }
bool pickFolder(void*, std::string&) { return false; }
bool pickModelFile(void*, bool, std::string&) { return false; }
bool microphonePrivacyBlocked() { return false; }
bool autostartEnabled() { return false; }
void setAutostart(bool) {}

#endif

}  // namespace qs
