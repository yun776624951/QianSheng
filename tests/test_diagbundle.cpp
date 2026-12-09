// E3: the diagnostics bundle - which entries it holds and in which order, that the sensitive
// settings are gone, that the user folder is replaced by %USERPROFILE%, that recordings never get
// in, and the size-limit and failure cases. Runs on every platform (no Windows-only calls).
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "app/diagbundle.h"
#include "app/platform.h"
#include "support/check.h"
#include "support/zipread.h"

namespace fs = std::filesystem;

namespace {

// Every path below belongs to a user called "bob": a text entry that still contains that name was
// not redacted. The profile is spelled the way the platform spells it.
#ifdef _WIN32
const char* const kProfile = "C:\\Users\\bob";
const char* const kProfileSlash = "C:/Users/bob";
const char* const kBack = "\\";
const char* const kSlash = "/";
#else
const char* const kProfile = "/home/bob";
const char* const kProfileSlash = "/home/bob";
const char* const kBack = "/";
const char* const kSlash = "/";
#endif

std::string inProfile(const char* tail, bool forwardSlashes) {
    return std::string(forwardSlashes ? kProfileSlash : kProfile) + (forwardSlashes ? kSlash : kBack) + tail;
}

std::string inProfileDir(const char* dir, const char* file, bool forwardSlashes) {
    return inProfile(dir, forwardSlashes) + (forwardSlashes ? kSlash : kBack) + file;
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out;
}

// A settings file with every field the bundle must drop, plus one field it must keep.
std::string settingsText() {
    const std::string sfx = jsonEscape(inProfileDir("sfx", "applause.wav", false));
    const std::string aiRoot = jsonEscape(inProfileDir("QianSheng-AI", "models", false));
    const std::string note = jsonEscape(inProfile("notes.txt", true));
    return std::string("{\n") +
           "  \"inputDevice\": \"Microphone\",\n" +
           "  \"linkTipsShown\": [\"obs64.exe\", \"Discord.exe\"],\n" +
           "  \"userPresets\": [{\"name\": \"mine\", \"pitch\": 3}],\n" +
           "  \"sounds\": [{\"name\": \"applause\", \"path\": \"" + sfx + "\", \"gain\": 0.8},\n" +
           "             {\"name\": \"horn\", \"path\": \"D:\\\\horn.wav\"}],\n" +
           "  \"ai\": {\"enabled\": true, \"root\": \"" + aiRoot + "\", \"pitch\": 12},\n" +
           "  \"calibration\": {\"f0\": 123.5, \"f0High\": 210.0, \"f0Low\": 90.0, \"valid\": true},\n" +
           "  \"hotkeys\": {\"toggle\": \"Ctrl+Shift+V\"},\n" +
           "  \"futureField\": {\"note\": \"" + note + "\"}\n" +
           "}";
}

// A minidump stand-in: the magic plus pseudo-random bytes.
std::string fakeDump() {
    std::string s = "MDMP";
    unsigned x = 20261209u;
    for (int i = 0; i < 300; ++i) {
        x = x * 1103515245u + 12345u;
        s.push_back((char)((x >> 16) & 0xFF));
    }
    return s;
}

std::string toUtf8(const fs::path& p) {
#ifdef _WIN32
    return qs::wideToUtf8(p.wstring());
#else
    return p.string();
#endif
}

const qstest::ZipEntry* findEntry(const std::vector<qstest::ZipEntry>& entries, const std::string& name) {
    for (const qstest::ZipEntry& e : entries)
        if (e.name == name) return &e;
    return nullptr;
}

bool endsWith(const std::string& s, const char* suffix) {
    const std::size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

std::string fileNameOf(const std::string& path) {
    const std::size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

const char* const kBundlePrefix = "qiansheng-bundle-";

// qiansheng-bundle-YYYYMMDD-HHMMSS.zip, optionally followed by "-2", "-3", ...
bool looksLikeBundleName(const std::string& name) {
    const std::size_t prefixLen = std::strlen(kBundlePrefix);
    if (name.size() < prefixLen + 15 + 4 || name.compare(0, prefixLen, kBundlePrefix) != 0 || !endsWith(name, ".zip")) return false;
    const std::string stamp = name.substr(prefixLen, 15);
    for (std::size_t i = 0; i < stamp.size(); ++i)
        if (i == 8 ? stamp[i] != '-' : (stamp[i] < '0' || stamp[i] > '9')) return false;
    return true;
}

// The YYYYMMDD-HHMMSS part of a bundle path, "" when there is none.
std::string stampOf(const std::string& path) {
    const std::size_t prefixLen = std::strlen(kBundlePrefix);
    const std::string name = fileNameOf(path);
    if (name.size() < prefixLen + 15 || name.compare(0, prefixLen, kBundlePrefix) != 0) return std::string();
    return name.substr(prefixLen, 15);
}

}  // namespace

int main() {
    // ---- a private base directory in the system temp directory
    std::error_code ec;
    const fs::path temp = fs::temp_directory_path(ec);
    if (ec) {
        std::puts("SKIPPED: no system temp directory");
        return 77;
    }
    const fs::path basePath = temp / ("qs-diagbundle-test-" + std::to_string((long long)std::time(nullptr)));
    fs::remove_all(basePath, ec);
    fs::create_directories(basePath, ec);
    if (ec || !fs::is_directory(basePath)) {
        std::puts("SKIPPED: cannot create a private temp directory");
        return 77;
    }
    const std::string base = toUtf8(basePath);
    QS_INFO("base directory: %s", base.c_str());

    // ---- a config directory as the app leaves it
    const std::string logsDir = qs::joinPath(base, "logs");
    const std::string crashesDir = qs::joinPath(base, "crashes");
    const std::string diagDir = qs::joinPath(base, "diagnostics");
    const std::string recDir = qs::joinPath(diagDir, "diag-20260101-000000");
    const std::string aiRoot = qs::joinPath(base, "ai");
    const std::string aiLogs = qs::joinPath(aiRoot, "logs");
    QS_CHECK(qs::makeDirectory(logsDir) && qs::makeDirectory(crashesDir) && qs::makeDirectory(diagDir) && qs::makeDirectory(recDir) &&
                 qs::makeDirectory(aiRoot) && qs::makeDirectory(aiLogs),
             "cannot create the test folders under '%s'", base.c_str());

    const std::string logOld = "2026-01-01 00:00:00.000 [I] [app] started\n2026-01-01 00:00:01.000 [I] [ai] root " + inProfile("QianSheng-AI", false) + "\n";
    const std::string logNew = "2026-01-02 00:00:00.000 [I] [app] started\n2026-01-02 00:00:01.000 [I] [link] listener " + inProfile("x", true) + "\n";
    const std::string dumpBytes = fakeDump();
    const std::string dumpNote = "exception 0xC0000005 at 0x0 in " + inProfile("QianSheng.exe", false) + "\r\n";
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(logsDir, "qs-20260101-000000.log"), logOld), "cannot write the old log");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(logsDir, "qs-20260102-000000.log"), logNew), "cannot write the new log");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(logsDir, "notes.txt"), "not a log\n"), "cannot write notes.txt");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(crashesDir, "qs-20260101-000000.dmp"), dumpBytes), "cannot write the dump");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(crashesDir, "qs-20260101-000000.txt"), dumpNote), "cannot write the dump note");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(recDir, "mic.wav"), std::string(400, 'x')), "cannot write the recording");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(aiLogs, "worker-20260101-000000.log"), "worker started, root " + inProfile("QianSheng-AI", false) + "\n"),
             "cannot write the worker log");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(aiLogs, "doctor-20260101-000000.log"), "doctor: all good\n"), "cannot write the doctor log");
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(aiLogs, "other-20260101-000000.log"), "not one of the known prefixes\n"), "cannot write other.log");

    qs::BundleInput in;
    in.baseDir = base;
    in.appVersion = "1.4.0";
    in.systemInfo = "Windows 11, user " + std::string(kProfile) + "\n";
    in.devicesInfo = "input: Microphone\noutput: Speakers\n";
    in.linkInfo = "listeners: obs64.exe\n";
    in.aiInfo = "AI root: " + inProfile("QianSheng-AI", false) + "\n";
    in.settingsJson = settingsText();
    in.aiRoot = aiRoot;
    in.userProfile = kProfile;

    // ---- the bundle
    const qs::BundleResult r = qs::createDiagnosticsBundle(in);
    QS_CHECK(r.ok, "createDiagnosticsBundle failed: %s", r.error.c_str());
    QS_CHECK(r.error.empty(), "an error is set although the bundle was written: %s", r.error.c_str());
    QS_CHECK(qs::fileExists(r.path), "the bundle '%s' does not exist", r.path.c_str());
    QS_CHECK(looksLikeBundleName(fileNameOf(r.path)), "unexpected bundle name '%s'", fileNameOf(r.path).c_str());
    QS_CHECK(r.path.compare(0, diagDir.size(), diagDir) == 0, "the bundle is not in <baseDir>/diagnostics: '%s'", r.path.c_str());

    std::vector<qstest::ZipEntry> entries;
    std::string zipError;
    QS_CHECK(qstest::readZipEntries(r.path, entries, &zipError), "cannot read the bundle: %s", zipError.c_str());

    const std::vector<std::string> expected = {
        "README.txt", "system.txt", "devices.txt", "link.txt", "ai.txt", "settings.json",
        "logs/qs-20260102-000000.log", "logs/qs-20260101-000000.log",
        "crashes/qs-20260101-000000.dmp", "crashes/qs-20260101-000000.txt",
        "ai-logs/worker-20260101-000000.log", "ai-logs/doctor-20260101-000000.log",
    };
    QS_CHECK(entries.size() == expected.size(), "the bundle has %zu entries, expected %zu", entries.size(), expected.size());
    for (std::size_t i = 0; i < entries.size() && i < expected.size(); ++i)
        QS_CHECK(entries[i].name == expected[i], "entry %zu is '%s', expected '%s'", i, entries[i].name.c_str(), expected[i].c_str());

    std::size_t bytes = 0;
    int redacted = 0;
    for (const qstest::ZipEntry& e : entries) {
        bytes += e.data.size();
        QS_CHECK(e.name.find("mic.wav") == std::string::npos && e.name.find("diag-") == std::string::npos, "a recording or a diag folder got in: '%s'",
                 e.name.c_str());
        if (endsWith(e.name, ".dmp")) continue;  // the dump is added as it is
        QS_CHECK(e.data.find("bob") == std::string::npos, "'%s' still contains the user name", e.name.c_str());
        if (e.data.find("%USERPROFILE%") != std::string::npos) ++redacted;
    }
    QS_CHECK(redacted >= 5, "only %d text entries were redacted", redacted);
    QS_CHECK(r.files == (int)entries.size(), "files is %d, the bundle holds %zu entries", r.files, entries.size());
    QS_CHECK(r.bytes == bytes, "bytes is %zu, the entries hold %zu bytes", r.bytes, bytes);

    if (const qstest::ZipEntry* readme = findEntry(entries, "README.txt")) {
        const std::string& t = readme->data;
        QS_CHECK(t.find("1.4.0") != std::string::npos, "the README does not name the version");
        for (const char* phrase : {"nothing was uploaded", "no recordings", "no models", "device names", "program names", "settings", "logs"})
            QS_CHECK(t.find(phrase) != std::string::npos, "the README does not mention '%s'", phrase);
    }
    if (const qstest::ZipEntry* settings = findEntry(entries, "settings.json")) {
        const std::string& t = settings->data;
        for (const char* gone : {"linkTipsShown", "userPresets", "\"path\"", "\"root\"", "\"f0\"", "f0High", "f0Low"})
            QS_CHECK(t.find(gone) == std::string::npos, "settings.json still has %s", gone);
        for (const char* kept : {"inputDevice", "hotkeys", "futureField", "applause", "\"gain\"", "\"pitch\"", "\"enabled\"", "\"valid\""})
            QS_CHECK(t.find(kept) != std::string::npos, "settings.json lost %s", kept);
        QS_CHECK(t.find("\n  \"inputDevice\"") != std::string::npos, "settings.json is not indented with two spaces");
    }
    if (const qstest::ZipEntry* dump = findEntry(entries, "crashes/qs-20260101-000000.dmp"))
        QS_CHECK(dump->data == dumpBytes, "the dump entry (%zu bytes) differs from the file (%zu bytes)", dump->data.size(), dumpBytes.size());
    if (const qstest::ZipEntry* note = findEntry(entries, "crashes/qs-20260101-000000.txt"))
        QS_CHECK(note->data == qs::redactUserPaths(dumpNote, kProfile), "the dump note was not redacted: %s", note->data.c_str());

    // ---- invalid settings JSON: no settings.json entry, and the bundle is still fine
    qs::BundleInput bad = in;
    bad.settingsJson = "{ \"inputDevice\": ";
    bad.linkInfo.clear();  // an empty text is skipped
    const qs::BundleResult r2 = qs::createDiagnosticsBundle(bad);
    QS_CHECK(r2.ok, "the bundle with invalid settings failed: %s", r2.error.c_str());
    QS_CHECK(r2.path != r.path, "the second bundle overwrote the first one");
    if (!stampOf(r.path).empty() && stampOf(r.path) == stampOf(r2.path))
        QS_CHECK(endsWith(fileNameOf(r2.path), "-2.zip"), "the second bundle of the same second is named '%s'", fileNameOf(r2.path).c_str());
    std::vector<qstest::ZipEntry> entries2;
    QS_CHECK(qstest::readZipEntries(r2.path, entries2, &zipError), "cannot read the second bundle: %s", zipError.c_str());
    QS_CHECK(findEntry(entries2, "settings.json") == nullptr, "invalid settings JSON ended up in the bundle");
    QS_CHECK(findEntry(entries2, "link.txt") == nullptr, "an empty text was added as link.txt");
    QS_CHECK(findEntry(entries2, "README.txt") != nullptr && findEntry(entries2, "logs/qs-20260102-000000.log") != nullptr,
             "the second bundle lost its other entries");

    // ---- a 3 MB log: the entry keeps the file's tail and stays within 2 MB
    std::string big;
    while (big.size() < (3u << 20)) big += "2026-01-03 00:00:00.000 [I] [app] filler line for the per-entry size limit ........\n";
    QS_CHECK(qs::writeFileAtomic(qs::joinPath(logsDir, "qs-20260103-000000.log"), big), "cannot write the big log");
    qs::BundleInput bigIn = in;
    bigIn.settingsJson.clear();
    const qs::BundleResult r3 = qs::createDiagnosticsBundle(bigIn);
    QS_CHECK(r3.ok, "the bundle with the big log failed: %s", r3.error.c_str());
    std::vector<qstest::ZipEntry> entries3;
    QS_CHECK(qstest::readZipEntries(r3.path, entries3, &zipError), "cannot read the third bundle: %s", zipError.c_str());
    const qstest::ZipEntry* bigEntry = findEntry(entries3, "logs/qs-20260103-000000.log");
    QS_CHECK(bigEntry != nullptr, "the big log is missing from the bundle");
    if (bigEntry) {
        QS_CHECK(bigEntry->data.size() <= (2u << 20), "the big log entry is %zu bytes", bigEntry->data.size());
        QS_CHECK(bigEntry->data.compare(0, 10, "[truncated") == 0, "the big log entry does not start with the truncation note");
        QS_CHECK(bigEntry->data.size() > 20 && bigEntry->data.compare(bigEntry->data.size() - 20, 20, big, big.size() - 20, 20) == 0,
                 "the big log entry does not end with the file's tail");
    }

    // ---- baseDir is an existing file: a clean failure and no bundle
    const std::string notADir = qs::joinPath(base, "not-a-directory");
    QS_CHECK(qs::writeFileAtomic(notADir, "x"), "cannot write the blocking file");
    qs::BundleInput blocked = in;
    blocked.baseDir = notADir;
    const qs::BundleResult r4 = qs::createDiagnosticsBundle(blocked);
    QS_CHECK(!r4.ok, "a base directory that is a file was accepted");
    QS_CHECK(!r4.error.empty(), "no reason is given for the failure");
    QS_CHECK(r4.path.empty(), "a path is reported although nothing was written: '%s'", r4.path.c_str());
    QS_CHECK(r4.files == 0 && r4.bytes == 0, "files/bytes are set although nothing was written");

    // ---- redactUserPaths
    QS_CHECK(qs::redactUserPaths("nothing to replace", "") == "nothing to replace", "an empty profile changed the text");
    const std::string both = qs::redactUserPaths(inProfile("a", false) + " and " + inProfile("b", true), kProfile);
    QS_CHECK(both == "%USERPROFILE%" + std::string(kBack) + "a and %USERPROFILE%" + std::string(kSlash) + "b",
             "both forms must be replaced: '%s'", both.c_str());
    QS_CHECK(both.find("bob") == std::string::npos, "the user name survived: '%s'", both.c_str());
    const std::string trailing = qs::redactUserPaths(inProfile("file", false), std::string(kProfile) + kBack);
    QS_CHECK(trailing == "%USERPROFILE%" + std::string(kBack) + "file", "a trailing separator in the profile ate the one after it: '%s'",
             trailing.c_str());
    QS_CHECK(qs::redactUserPaths("C:\\Windows\\Temp", "C:\\") == "C:\\Windows\\Temp", "a drive root was treated as a profile");

    if (qstest::failures() == 0) {
        fs::remove_all(basePath, ec);
    } else {
        QS_INFO("evidence kept in %s", base.c_str());
    }
    return qsTestResult();
}
