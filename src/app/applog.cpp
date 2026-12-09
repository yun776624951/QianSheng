#include "applog.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>
#include "platform.h"

namespace qs {

namespace {

namespace fs = std::filesystem;

// std::filesystem takes wide paths on Windows, where a narrow string would be read in the ANSI code
// page; everything in the app is UTF-8.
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

struct Stamp {
    char line[24];  // "YYYY-MM-DD HH:MM:SS.mmm"
    char file[16];  // "YYYYMMDD-HHMMSS"
};

Stamp stampNow() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const std::time_t t = system_clock::to_time_t(now);
    const int ms = (int)duration_cast<milliseconds>(now - time_point_cast<seconds>(now)).count();
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    Stamp s{};
    std::snprintf(s.line, sizeof s.line, "%04d-%02d-%02d %02d:%02d:%02d.%03d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                  tm.tm_min, tm.tm_sec, ms);
    std::snprintf(s.file, sizeof s.file, "%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                  tm.tm_sec);
    return s;
}

bool isLogName(const std::string& n) {
    return n.size() > 7 && n.compare(0, 3, "qs-") == 0 && n.compare(n.size() - 4, 4, ".log") == 0;
}

// "qs-YYYYMMDD-HHMMSS.log" (sequence 1) or "qs-YYYYMMDD-HHMMSS-2.log": the time part is always 15
// characters, whatever follows a dash is the sequence within that second.
struct LogName {
    std::string base;
    int seq = 1;
};

LogName parseLogName(const std::string& name) {
    const std::string stem = name.substr(3, name.size() - 7);
    if (stem.size() > 16 && stem[15] == '-') {
        bool digits = true;
        for (size_t i = 16; i < stem.size(); ++i)
            if (stem[i] < '0' || stem[i] > '9') digits = false;
        if (digits) return {stem.substr(0, 15), std::stoi(stem.substr(16))};
    }
    return {stem, 1};
}

bool newerFirst(const std::string& a, const std::string& b) {
    const LogName x = parseLogName(a), y = parseLogName(b);
    if (x.base != y.base) return x.base > y.base;
    return x.seq > y.seq;
}

std::vector<std::string> listLogNames(const fs::path& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (!it->is_regular_file(typeEc) || typeEc) continue;
        const std::string name = fromPath(it->path().filename());
        if (isLogName(name)) names.push_back(name);
    }
    std::sort(names.begin(), names.end(), newerFirst);
    return names;
}

int removeFiles(const fs::path& dir, const std::vector<std::string>& names, size_t from) {
    int removed = 0;
    for (size_t i = from; i < names.size(); ++i) {
        std::error_code ec;
        if (fs::remove(dir / toPath(names[i]), ec) && !ec) ++removed;
    }
    return removed;
}

struct State {
    std::mutex mu;
    std::ofstream file;
    fs::path dir;
    LogLimits limits;
    std::size_t size = 0;
    bool on = false;
};

State& state() {
    static State s;
    return s;
}

bool openNewLocked(State& s, const std::string& header) {
    const Stamp st = stampNow();
    // Files opened within the same second are numbered -2, -3, ... The number must only grow:
    // pruning deletes the oldest files of that second, and reusing their numbers would make the
    // newest file sort before the ones that are still there.
    int seq = 1;
    for (const std::string& n : listLogNames(s.dir)) {
        const LogName ln = parseLogName(n);
        if (ln.base == st.file) seq = std::max(seq, ln.seq + 1);
    }
    const std::string name = std::string("qs-") + st.file + (seq > 1 ? "-" + std::to_string(seq) : "") + ".log";
    s.file.open(s.dir / toPath(name), std::ios::binary | std::ios::trunc);
    if (!s.file.is_open()) {
        s.file.clear();
        return false;
    }
    const std::string line = std::string(st.line) + " [I] [log] " + header + "\n";
    s.file.write(line.data(), (std::streamsize)line.size());
    s.file.flush();
    s.size = line.size();
    return s.file.good();
}

}  // namespace

std::string logDirectory(const std::string& baseDir) {
    try {
        if (baseDir.empty()) return std::string();
        const fs::path p = toPath(baseDir) / "logs";
        std::error_code ec;
        fs::create_directories(p, ec);
        if (ec || !fs::is_directory(p, ec)) return std::string();
        return fromPath(p);
    } catch (...) {
        return std::string();
    }
}

bool logStart(const std::string& dir, const std::string& appVersion, const LogLimits& limits) {
    try {
        State& s = state();
        std::lock_guard<std::mutex> lk(s.mu);
        if (s.on) return true;
        if (dir.empty()) return false;
        s.dir = toPath(dir);
        std::error_code ec;
        fs::create_directories(s.dir, ec);
        if (ec || !fs::is_directory(s.dir, ec)) return false;
        s.limits.maxFileBytes = std::max<std::size_t>(256, limits.maxFileBytes);
        s.limits.keepFiles = std::max(1, limits.keepFiles);
        removeFiles(s.dir, listLogNames(s.dir), (size_t)std::max(0, s.limits.keepFiles - 1));  // room for the new file
        if (!openNewLocked(s, "QianSheng " + appVersion + " log started")) return false;
        s.on = true;
        return true;
    } catch (...) {
        return false;
    }
}

void logLine(LogLevel level, const char* tag, const std::string& message) {
    try {
        State& s = state();
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.on) return;
        const char letter = level == LogLevel::Debug ? 'D' : level == LogLevel::Info ? 'I' : level == LogLevel::Warn ? 'W' : 'E';
        std::string line = stampNow().line;
        line += " [";
        line += letter;
        line += "] [";
        line += tag ? tag : "";
        line += "] ";
        line += message;
        line += '\n';
        if (s.size + line.size() > s.limits.maxFileBytes) {
            s.file.close();
            removeFiles(s.dir, listLogNames(s.dir), (size_t)std::max(0, s.limits.keepFiles - 1));
            if (!openNewLocked(s, "log rotated")) {
                s.on = false;
                return;
            }
        }
        s.file.write(line.data(), (std::streamsize)line.size());
        s.file.flush();  // a crash must not cost the lines before it
        s.size += line.size();
        if (!s.file.good()) {  // disk full, folder gone: stay quiet instead of throwing on the caller's thread
            s.file.close();
            s.on = false;
        }
    } catch (...) {
    }
}

void logStop() {
    try {
        State& s = state();
        std::lock_guard<std::mutex> lk(s.mu);
        if (s.file.is_open()) s.file.close();
        s.on = false;
        s.size = 0;
    } catch (...) {
    }
}

std::vector<std::string> logFiles(const std::string& dir) {
    try {
        return listLogNames(toPath(dir));
    } catch (...) {
        return {};
    }
}

int cleanLogs(const std::string& dir, bool crashDumps) {
    try {
        const fs::path d = toPath(dir);
        int removed = removeFiles(d, listLogNames(d), 0);
        if (crashDumps) {
            const fs::path c = d.parent_path() / "crashes";
            std::vector<std::string> names;
            std::error_code ec;
            for (fs::directory_iterator it(c, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code typeEc;
                if (it->is_regular_file(typeEc) && !typeEc) names.push_back(fromPath(it->path().filename()));
            }
            removed += removeFiles(c, names, 0);
        }
        return removed;
    } catch (...) {
        return 0;
    }
}

}  // namespace qs
