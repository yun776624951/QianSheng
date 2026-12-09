// Application log: a few rolling text files next to the settings (or under %APPDATA%), written by
// every thread except the audio callback (which only publishes counters). Portable on purpose, so
// the rotation rules can be unit-tested off Windows.
#pragma once
#include <cstddef>
#include <string>
#include <vector>

namespace qs {

enum class LogLevel { Debug, Info, Warn, Error };

struct LogLimits {
    std::size_t maxFileBytes = 1024 * 1024;  // a line that would push the file past this starts a new file
    int keepFiles = 3;                       // newest log files kept; older ones are deleted
};

// <baseDir>/logs, created when missing; "" when it cannot be created.
std::string logDirectory(const std::string& baseDir);

// Opens a new log file in dir (created when missing) after deleting files beyond limits.keepFiles.
// Later calls are ignored until logStop(). Returns false when logging stays off.
bool logStart(const std::string& dir, const std::string& appVersion, const LogLimits& limits = LogLimits());

// Appends one line. Thread-safe, never throws, does nothing while logging is off.
void logLine(LogLevel level, const char* tag, const std::string& message);
void logStop();

// Names of the qs-*.log files in dir, newest first.
std::vector<std::string> logFiles(const std::string& dir);

// Removes every qs-*.log in dir; with crashDumps also every file in the sibling "crashes" directory.
// Returns how many files were removed.
int cleanLogs(const std::string& dir, bool crashDumps);

}  // namespace qs
