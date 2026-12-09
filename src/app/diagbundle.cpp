// src/app/diagbundle.cpp
#include "diagbundle.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "../../third_party/json.hpp"
#include "platform.h"
#include "zipwriter.h"

using nlohmann::json;

namespace qs {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxTextBytes = 2u << 20;      // per text entry; the tail is kept
constexpr std::size_t kTotalLimitBytes = 20u << 20;  // the whole bundle, uncompressed
constexpr std::size_t kMaxCrashDumps = 3;
constexpr std::size_t kMaxAiLogsPerPrefix = 3;
constexpr std::size_t kMaxNameTries = 1000;
const char* const kTruncationNote = "The 20 MB size limit was reached: some files were left out of this bundle.\n";
const char* const kAiLogPrefixes[] = {"worker-", "doctor-", "train-", "setup-", "import-"};

struct Entry {
    std::string name;
    std::string data;
};

fs::path toPath(const std::string& utf8) {
#ifdef _WIN32
    return fs::path(utf8ToWide(utf8));
#else
    return fs::path(utf8);
#endif
}

std::string fromPath(const fs::path& p) {
#ifdef _WIN32
    return wideToUtf8(p.wstring());
#else
    return p.string();
#endif
}

bool startsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool endsWith(const std::string& s, const char* suffix) {
    const std::size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// Regular files in dir whose name starts with prefix and ends with suffix, newest first. "Newest"
// is by name: every file collected here is stamped YYYYMMDD-HHMMSS, and modification times cannot
// tell apart files written in the same second (or copied around).
std::vector<std::string> listNames(const std::string& dir, const char* prefix, const char* suffix) {
    std::vector<std::string> names;
    std::error_code ec;
    fs::directory_iterator it(toPath(dir), ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (!it->is_regular_file(typeEc) || typeEc) continue;
        const std::string name = fromPath(it->path().filename());
        if (startsWith(name, prefix) && endsWith(name, suffix)) names.push_back(name);
    }
    std::sort(names.begin(), names.end(), std::greater<std::string>());
    return names;
}

// ZipWriter rejects backslashes and control characters in entry names; one in a file name on
// disk (possible on Linux) must not fail the whole bundle.
std::string entryName(const char* folder, const std::string& file) {
    std::string name = file;
    for (char& c : name)
        if (c == '\\' || c == 0x7F || (unsigned char)c < 0x20) c = '_';
    return std::string(folder) + "/" + name;
}

#ifdef _WIN32
// ASCII case-insensitive replaceAll (Windows paths only).
void replaceAllIgnoreCase(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    auto lower = [](std::string v) {
        for (char& c : v)
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        return v;
    };
    const std::string needle = lower(from);
    std::string hay = lower(s);
    const std::string with = lower(to);
    for (size_t pos = 0; (pos = hay.find(needle, pos)) != std::string::npos; pos += with.size()) {
        s.replace(pos, from.size(), to);
        hay.replace(pos, from.size(), with);
    }
}
#endif

void replaceAll(std::string& s, const std::string& from, const std::string& to) {
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

// Cuts an over-long text entry down to kMaxTextBytes and keeps its tail (the newest lines of a
// log) behind a one-line note. The note is part of the limit and its length depends on the number
// of dropped bytes, hence the loop.
std::string limitText(std::string text) {
    if (text.size() <= kMaxTextBytes) return text;
    std::size_t dropped = text.size() - kMaxTextBytes;
    std::string note;
    for (;;) {
        note = "[truncated " + std::to_string(dropped) + " bytes]\n";
        const std::size_t now = text.size() - (kMaxTextBytes - note.size());
        if (now == dropped) break;
        dropped = now;
    }
    return note + text.substr(text.size() - (kMaxTextBytes - note.size()));
}

json* memberOf(json& obj, const char* key) {
    const auto it = obj.find(key);
    return it == obj.end() ? nullptr : &*it;
}

// Parses the settings file and removes what must not leave the PC. Returns false when the text is
// not a JSON object: the raw text is not shipped in that case either.
bool sanitizedSettings(const std::string& text, std::string& out) {
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    j.erase("linkTipsShown");
    j.erase("userPresets");
    if (json* sounds = memberOf(j, "sounds")) {
        if (sounds->is_array())
            for (json& sound : *sounds)
                if (sound.is_object()) sound.erase("path");
    }
    if (json* ai = memberOf(j, "ai")) {
        if (ai->is_object()) ai->erase("root");
    }
    if (json* calibration = memberOf(j, "calibration")) {
        if (calibration->is_object()) {
            calibration->erase("f0");
            calibration->erase("f0High");
            calibration->erase("f0Low");
        }
    }
    out = j.dump(2);
    return true;
}

std::string readmeText(const BundleInput& in) {
    std::string t = "QianSheng diagnostics bundle";
    if (!in.appVersion.empty()) t += " " + in.appVersion;
    t += "\n\n";
    t += "What this is: the information QianSheng needs to analyse a problem on this PC.\n";
    t += "It was generated on this PC; nothing was uploaded anywhere.\n";
    t += "It contains no recordings and no models.\n";
    t += "It does contain device names, program names, settings and logs.\n";
    t += "Your user folder is written as %USERPROFILE% in every text file.\n";
    return limitText(redactUserPaths(t, in.userProfile));
}

// Collects the entries in order. Once the size limit is reached nothing more is added: a full
// bundle is not padded with the small files that happen to follow.
class Collector {
public:
    Collector(std::size_t budget, const std::string& userProfile) : budget_(budget), profile_(userProfile) {}

    // Text entries are redacted first, then cut down to the per-entry limit.
    void addText(const std::string& name, const std::string& text) { add(name, limitText(redactUserPaths(text, profile_))); }
    void addBinary(const std::string& name, std::string data) { add(name, std::move(data)); }
    // A file that cannot be read (locked, vanished, too large for readFile) is left out; the rest
    // of the bundle is still worth having.
    void addTextFile(const std::string& name, const std::string& path) {
        std::string data;
        if (readFile(path, data)) addText(name, data);
    }
    void addBinaryFile(const std::string& name, const std::string& path) {
        std::string data;
        if (readFile(path, data)) addBinary(name, std::move(data));
    }

    const std::vector<Entry>& entries() const { return entries_; }
    std::size_t bytes() const { return bytes_; }
    bool truncated() const { return truncated_; }

private:
    void add(const std::string& name, std::string data) {
        if (truncated_) return;
        if (data.size() > budget_ - bytes_) {
            truncated_ = true;
            return;
        }
        bytes_ += data.size();
        entries_.push_back({name, std::move(data)});
    }

    std::size_t budget_;
    std::string profile_;
    std::size_t bytes_ = 0;
    bool truncated_ = false;
    std::vector<Entry> entries_;
};

std::string localStamp() {
    const std::time_t now = std::time(nullptr);
    std::tm lt{};
#if defined(_MSC_VER)
    const bool ok = localtime_s(&lt, &now) == 0;
#elif defined(_WIN32)
    // MinGW has no localtime_r, and MSVC's localtime_s takes its arguments the other way round.
    const std::tm* t = std::localtime(&now);
    const bool ok = t != nullptr;
    if (t) lt = *t;
#else
    const bool ok = localtime_r(&now, &lt) != nullptr;
#endif
    if (!ok) return "00000000-000000";
    char stamp[32] = {0};
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &lt);
    return stamp;
}

}  // namespace

std::string redactUserPaths(const std::string& text, const std::string& userProfile) {
    // Trailing separators are dropped so "C:\Users\bob\" also covers "C:\Users\bob\file" without
    // eating the separator. A drive root ("C:\") or "/" is not a profile: leave the text alone.
    std::string base = userProfile;
    while (base.size() > 1 && (base.back() == '\\' || base.back() == '/')) base.pop_back();
    if (base.size() < 2 || (base.size() == 2 && base[1] == ':')) return text;
    std::string fwd = base, back = base;
    std::replace(fwd.begin(), fwd.end(), '\\', '/');
    std::replace(back.begin(), back.end(), '/', '\\');
    std::string out = text;
#ifdef _WIN32
    // Windows paths are case-insensitive, and tools write the drive or the folder in either case.
    replaceAllIgnoreCase(out, back, "%USERPROFILE%");
    if (fwd != back) replaceAllIgnoreCase(out, fwd, "%USERPROFILE%");
#else
    replaceAll(out, back, "%USERPROFILE%");
    if (fwd != back) replaceAll(out, fwd, "%USERPROFILE%");
#endif
    return out;
}

BundleResult createDiagnosticsBundle(const BundleInput& in) {
    BundleResult r;
    std::string path;  // kept outside the try: a partial zip is removed when anything throws
    try {
        if (in.baseDir.empty()) {
            r.error = "no configuration directory";
            return r;
        }
        const std::string dir = joinPath(in.baseDir, "diagnostics");
        if (!makeDirectory(dir)) {
            r.error = "cannot create the diagnostics folder";
            return r;
        }

        // The README is the first entry, but its last line only exists once the size limit has
        // been applied: its size (without that line) is taken off the budget up front.
        const std::string readme = readmeText(in);
        Collector c(kTotalLimitBytes - readme.size() - std::strlen(kTruncationNote), in.userProfile);

        if (!in.systemInfo.empty()) c.addText("system.txt", in.systemInfo);
        if (!in.devicesInfo.empty()) c.addText("devices.txt", in.devicesInfo);
        if (!in.linkInfo.empty()) c.addText("link.txt", in.linkInfo);
        if (!in.aiInfo.empty()) c.addText("ai.txt", in.aiInfo);

        std::string settings;
        if (sanitizedSettings(in.settingsJson, settings)) c.addText("settings.json", settings);

        // logs/ and crashes/ only: diagnostics/diag-* holds the user's recordings and is never read.
        const std::string logsDir = joinPath(in.baseDir, "logs");
        for (const std::string& name : listNames(logsDir, "qs-", ".log"))
            c.addTextFile(entryName("logs", name), joinPath(logsDir, name));

        const std::string crashesDir = joinPath(in.baseDir, "crashes");
        const std::vector<std::string> dumps = listNames(crashesDir, "", ".dmp");
        for (std::size_t i = 0; i < dumps.size() && i < kMaxCrashDumps; ++i) {
            c.addBinaryFile(entryName("crashes", dumps[i]), joinPath(crashesDir, dumps[i]));
            const std::string note = dumps[i].substr(0, dumps[i].size() - 4) + ".txt";
            c.addTextFile(entryName("crashes", note), joinPath(crashesDir, note));
        }

        if (!in.aiRoot.empty()) {
            const std::string aiLogs = joinPath(in.aiRoot, "logs");
            for (const char* prefix : kAiLogPrefixes) {
                const std::vector<std::string> names = listNames(aiLogs, prefix, "");
                for (std::size_t i = 0; i < names.size() && i < kMaxAiLogsPerPrefix; ++i)
                    c.addTextFile(entryName("ai-logs", names[i]), joinPath(aiLogs, names[i]));
            }
        }

        // Two bundles within the same second must not overwrite each other.
        const std::string stamp = localStamp();
        for (std::size_t n = 1;; ++n) {
            path = joinPath(dir, "qiansheng-bundle-" + stamp + (n == 1 ? std::string() : "-" + std::to_string(n)) + ".zip");
            std::error_code ec;
            if (!fs::exists(toPath(path), ec)) break;
            if (n >= kMaxNameTries) {
                r.error = "cannot find a free bundle file name";
                return r;
            }
        }

        std::string first = readme;
        if (c.truncated()) first += kTruncationNote;

        ZipWriter zip;
        if (!zip.open(path)) {
            r.error = "cannot create the bundle file";
            return r;
        }
        bool ok = zip.add("README.txt", first);
        for (const Entry& e : c.entries()) ok = zip.add(e.name, e.data) && ok;
        ok = zip.close() && ok;
        ok = zip.ok() && zip.entries() == c.entries().size() + 1 && ok;
        if (!ok) {
            removeFile(path);  // a half-written zip would only confuse whoever opens it
            r.error = "cannot write the bundle file";
            return r;
        }

        r.ok = true;
        r.path = path;
        r.files = (int)c.entries().size() + 1;
        r.bytes = c.bytes() + first.size();
    } catch (const std::exception& e) {
        if (!path.empty()) removeFile(path);
        r = BundleResult();
        r.error = std::string("internal error: ") + e.what();
    } catch (...) {
        if (!path.empty()) removeFile(path);
        r = BundleResult();
        r.error = "internal error";
    }
    return r;
}

}  // namespace qs
