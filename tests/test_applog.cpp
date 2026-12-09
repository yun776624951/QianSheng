// Rolling application log: line format, rotation, pruning at start, thread safety, cleaning.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
#include "support/check.h"
#include "app/applog.h"
#include "app/platform.h"

namespace fs = std::filesystem;

namespace {

fs::path toPath(const std::string& utf8) {
#ifdef _WIN32
    return fs::path(qs::utf8ToWide(utf8));
#else
    return fs::path(utf8);
#endif
}

std::string tempRoot() {
    for (const char* name : {"TEMP", "TMPDIR", "TMP"}) {
        const std::string v = qs::environmentVariable(name);
        if (!v.empty()) return v;
    }
    return fs::exists("/tmp") ? "/tmp" : ".";
}

std::string readAll(const std::string& path) {
    std::ifstream in(toPath(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        out.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

// "2026-12-09 11:38:08.123"
bool hasStamp(const std::string& line) {
    if (line.size() < 23) return false;
    const char* expect = "0000-00-00 00:00:00.000";
    for (size_t i = 0; i < 23; ++i) {
        const char c = line[i];
        if (expect[i] == '0' ? (c < '0' || c > '9') : c != expect[i]) return false;
    }
    return true;
}

std::string join(const std::string& a, const std::string& b) { return a + "/" + b; }

}  // namespace

int main() {
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string base = join(tempRoot(), "qs-applog-test-" + std::to_string(tick));
    const std::string dir = qs::logDirectory(base);
    QS_CHECK(!dir.empty(), "logDirectory(%s) is empty", base.c_str());
    if (dir.empty()) return qsTestResult();

    // 1) format
    QS_CHECK(qs::logStart(dir, "1.4.0-test", qs::LogLimits{4096, 3}), "logStart");
    QS_CHECK(qs::logFiles(dir).size() == 1, "one file after start (%zu)", qs::logFiles(dir).size());
    qs::logLine(qs::LogLevel::Info, "ui", "hello world");
    qs::logLine(qs::LogLevel::Warn, "audio", "underrun +1");
    qs::logLine(qs::LogLevel::Error, "ai", "worker_hung");
    qs::logLine(qs::LogLevel::Debug, "x", "");
    {
        const std::vector<std::string> ls = lines(readAll(join(dir, qs::logFiles(dir)[0])));
        QS_CHECK(ls.size() == 5, "5 lines (%zu)", ls.size());
        if (ls.size() == 5) {
            QS_CHECK(hasStamp(ls[0]) && ls[0].find(" [I] [log] QianSheng 1.4.0-test log started") != std::string::npos, "header: %s", ls[0].c_str());
            QS_CHECK(hasStamp(ls[1]) && ls[1].find(" [I] [ui] hello world") != std::string::npos, "info line: %s", ls[1].c_str());
            QS_CHECK(hasStamp(ls[2]) && ls[2].find(" [W] [audio] underrun +1") != std::string::npos, "warn line: %s", ls[2].c_str());
            QS_CHECK(hasStamp(ls[3]) && ls[3].find(" [E] [ai] worker_hung") != std::string::npos, "error line: %s", ls[3].c_str());
            QS_CHECK(hasStamp(ls[4]) && ls[4].find(" [D] [x] ") != std::string::npos, "debug line: %s", ls[4].c_str());
        }
    }

    // 2) rotation: small files, keep 3
    qs::logStop();
    QS_CHECK(qs::logStart(dir, "v", qs::LogLimits{512, 3}), "logStart small");
    for (int i = 0; i < 200; ++i) qs::logLine(qs::LogLevel::Info, "t", "line " + std::to_string(i) + " " + std::string(40, 'x'));
    {
        const std::vector<std::string> files = qs::logFiles(dir);
        QS_CHECK(files.size() == 3, "3 files kept (%zu)", files.size());
        for (const std::string& f : files) {
            const std::string text = readAll(join(dir, f));
            QS_CHECK(text.size() <= 512 + 160, "%s is %zu bytes", f.c_str(), text.size());
            const std::vector<std::string> ls = lines(text);
            QS_CHECK(!ls.empty() && ls[0].find(" [I] [log] ") != std::string::npos, "%s starts with a header line", f.c_str());
            for (const std::string& l : ls) QS_CHECK(hasStamp(l), "%s has a malformed line: %s", f.c_str(), l.c_str());
        }
        if (!files.empty()) {
            const std::string newest = readAll(join(dir, files[0]));
            QS_CHECK(newest.find("line 199 ") != std::string::npos, "newest file (%s) holds the last line", files[0].c_str());
        }
        QS_INFO("rotation: %zu files, newest %s", files.size(), files.empty() ? "" : files[0].c_str());
    }

    // 3) pruning at start: five old files, keepFiles 2 -> the newest old one plus the new file
    qs::logStop();
    QS_CHECK(qs::cleanLogs(dir, false) > 0 && qs::logFiles(dir).empty(), "logs cleared before the pruning case");
    for (int i = 1; i <= 5; ++i) qs::writeFileAtomic(join(dir, "qs-20200101-00000" + std::to_string(i) + ".log"), "old\n");
    QS_CHECK(qs::logStart(dir, "v", qs::LogLimits{4096, 2}), "logStart keep 2");
    {
        const std::vector<std::string> files = qs::logFiles(dir);
        QS_CHECK(files.size() == 2, "1 old + 1 new (%zu)", files.size());
        if (files.size() == 2) QS_CHECK(files[1] == "qs-20200101-000005.log", "kept the newest old file: %s", files[1].c_str());
    }

    // 4) off / idempotent start
    qs::logStop();
    const size_t before = qs::logFiles(dir).size();
    qs::logLine(qs::LogLevel::Info, "t", "must not appear");
    QS_CHECK(qs::logFiles(dir).size() == before, "logLine while off writes nothing");
    QS_CHECK(qs::logStart(dir, "v", qs::LogLimits{4096, 5}) && qs::logStart(dir, "v", qs::LogLimits{4096, 5}), "logStart twice");
    QS_CHECK(qs::logFiles(dir).size() == before + 1, "second logStart is ignored (%zu -> %zu)", before, qs::logFiles(dir).size());

    // 5) threads: 4 x 500 lines, no interleaving
    qs::logStop();
    QS_CHECK(qs::logStart(dir, "v", qs::LogLimits{1 << 20, 3}), "logStart threads");
    {
        std::vector<std::thread> pool;
        for (int t = 0; t < 4; ++t)
            pool.emplace_back([t] {
                const std::string tag = "t" + std::to_string(t);
                for (int i = 0; i < 500; ++i) qs::logLine(qs::LogLevel::Info, tag.c_str(), "n=" + std::to_string(i));
            });
        for (std::thread& th : pool) th.join();
        qs::logStop();
        std::string all;
        for (const std::string& f : qs::logFiles(dir)) all += readAll(join(dir, f));
        const std::vector<std::string> ls = lines(all);
        int tagged = 0;
        bool clean = true;
        for (const std::string& l : ls) {
            if (!hasStamp(l) || l.size() < 28 || l[24] != '[' || l[26] != ']') clean = false;
            if (l.find(" [I] [t") != std::string::npos && l.find("] n=") != std::string::npos) ++tagged;
        }
        QS_CHECK(tagged == 2000, "2000 tagged lines (%d)", tagged);
        QS_CHECK(clean, "every line is well formed");
        QS_CHECK(all.empty() || all.back() == '\n', "file ends with a newline");
        QS_INFO("threads: %zu lines in total", ls.size());
    }

    // 6) cleaning
    {
        const size_t n = qs::logFiles(dir).size();
        QS_CHECK(n > 0 && qs::cleanLogs(dir, false) == (int)n, "cleanLogs removed %zu logs", n);
        QS_CHECK(qs::logFiles(dir).empty(), "no logs left");
        const std::string crashes = join(base, "crashes");
        qs::makeDirectory(crashes);
        qs::writeFileAtomic(join(crashes, "qs-20260101-000000.dmp"), "MDMP");
        qs::writeFileAtomic(join(crashes, "qs-20260101-000000.txt"), "note");
        QS_CHECK(qs::cleanLogs(dir, true) == 2, "cleanLogs(crashDumps) removed 2 files");
        QS_CHECK(!qs::fileExists(join(crashes, "qs-20260101-000000.dmp")), "dump removed");
    }

    // 7) unusable locations
    {
        const std::string file = join(base, "not-a-directory");
        qs::writeFileAtomic(file, "x");
        QS_CHECK(qs::logDirectory(file).empty(), "logDirectory of a file is empty");
        QS_CHECK(!qs::logStart(file, "v"), "logStart on a file fails");
        QS_CHECK(!qs::logStart("", "v"), "logStart on an empty path fails");
        qs::logLine(qs::LogLevel::Error, "t", "must not throw");
        QS_CHECK(qs::logFiles(join(base, "missing")).empty(), "logFiles of a missing directory is empty");
        qs::logStop();
    }

    std::error_code ec;
    fs::remove_all(toPath(base), ec);
    return qsTestResult();
}
