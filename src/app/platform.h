// Small OS helpers (Windows implementation, portable stubs elsewhere).
#pragma once
#include <string>
#include <vector>

namespace qs {

std::wstring utf8ToWide(const std::string& s);
std::string wideToUtf8(const std::wstring& s);

std::string exeDirectory();           // UTF-8, no trailing separator
std::string configDirectory();        // portable (next to exe) if writable, else %APPDATA%\QianSheng
std::string joinPath(const std::string& a, const std::string& b);
bool fileExists(const std::string& utf8Path);
bool readFile(const std::string& utf8Path, std::string& out);
bool writeFileAtomic(const std::string& utf8Path, const std::string& data);
bool makeDirectory(const std::string& utf8Path);  // true if it exists afterwards
bool renameFile(const std::string& from, const std::string& to);  // replaces `to` if it exists
bool copyFile(const std::string& from, const std::string& to);    // replaces `to` if it exists
// Names (not paths) of the direct subdirectories of `dir`; empty if it does not exist.
std::vector<std::string> listSubdirectories(const std::string& dir);
// Deletes a directory tree. Never follows junctions/symlinks (the link itself is removed).
bool removeDirectoryTree(const std::string& dir);
// Seconds since the last modification of a file or directory, < 0 if unknown.
double ageSeconds(const std::string& path);
// Names (not paths) of the regular files in `dir`; empty if it does not exist.
std::vector<std::string> listFiles(const std::string& dir);
long long fileSize(const std::string& path);  // -1 if missing
bool removeFile(const std::string& path);
std::string environmentVariable(const char* name);  // UTF-8, "" if unset

void openUrl(const std::string& url);
void openFolder(const std::string& utf8Path);
// Native "open file" dialog for audio files. Returns false if cancelled.
bool pickAudioFile(void* ownerHwnd, std::string& utf8Path);
// Native "open/save" dialog for preset files (.json).
bool pickJsonFile(void* ownerHwnd, bool save, std::string& utf8Path);
// Native folder picker (training data). Returns false if cancelled.
bool pickFolder(void* ownerHwnd, std::string& utf8Path);
// Native "open" dialog for RVC model files: .pth (index = false) or .index (index = true).
bool pickModelFile(void* ownerHwnd, bool index, std::string& utf8Path);

// Start with Windows (HKCU Run key). The app is started with --minimized.
bool autostartEnabled();
void setAutostart(bool on);

// Windows: is the microphone blocked for desktop apps in Privacy settings? (best effort)
bool microphonePrivacyBlocked();

}  // namespace qs
