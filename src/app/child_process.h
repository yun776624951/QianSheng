// Child processes of the AI feature (Python worker, trainer, environment setup). Every child runs
// in its own kill-on-close Job Object, so it - and anything it starts - can never outlive
// QianSheng, even after a crash. No console window; only the handles passed here are inherited.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace qs {

struct ChildOptions {
    std::wstring exe;                // full path of the program
    std::vector<std::wstring> args;  // arguments, quoted automatically
    std::wstring cwd;                // working directory, "" = inherit
    std::wstring logFile;            // stdout+stderr are appended here ("" = discarded)
    // Called on a reader thread for every output line (UTF-8, without the line break). When set,
    // the output goes through a pipe and is also appended to logFile.
    std::function<void(const std::string&)> onLine;
    std::vector<std::pair<std::wstring, std::wstring>> env;  // added to / replacing the inherited environment
};

class ChildProcess {
public:
    ChildProcess();
    ~ChildProcess();  // ends a still-running child (and its children)
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool start(const ChildOptions& o, std::string* error);
    bool started() const;
    bool running() const;
    bool wait(unsigned ms);  // true once the process has ended
    int exitCode() const;    // -1 while running or never started
    unsigned long pid() const;
    void* handle() const;    // process HANDLE for WaitForMultipleObjects; null if none
    bool inJob() const;      // false if the Job Object could not be applied (the child may then outlive us)
    bool outputDone() const; // every output line has been delivered to onLine (true without a pipe)
    void terminate();        // ends the whole tree now and waits for the output reader
    void close();            // terminate() + release every handle

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// One argument quoted so that CommandLineToArgvW and the MSVC runtime read it back unchanged.
std::wstring quoteWinArg(const std::wstring& a);

}  // namespace qs
