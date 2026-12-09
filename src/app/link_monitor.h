// Who is listening: the active capture sessions on the endpoint that receives what the virtual
// cable plays. A worker thread polls WASAPI every kPollMs and publishes an immutable snapshot the
// UI reads without blocking; off Windows every method is an empty stub.
#pragma once
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qs {

struct LinkListener {
    unsigned long pid = 0;
    std::string exe;      // file name of the process, "" when it could not be read
    std::string display;  // session display name (fallback / tooltip)
};

struct LinkSnapshot {
    bool known = false;                    // a session list was read for the current playback device
    bool endpointFound = false;            // the paired capture endpoint exists
    std::string endpointName;              // friendly name of the endpoint that was queried
    std::vector<LinkListener> listeners;   // ACTIVE capture sessions; own process and system sounds excluded
    std::string error;                     // last failure (short, English), "" when none
    unsigned long long updatedAtMs = 0;    // GetTickCount64() of the last successful read
};

class LinkMonitor {
public:
    static constexpr int kPollMs = 1500;
    LinkMonitor();
    ~LinkMonitor();
    LinkMonitor(const LinkMonitor&) = delete;
    LinkMonitor& operator=(const LinkMonitor&) = delete;
    void start();   // start the polling thread (idempotent)
    void stop();    // stop and join (idempotent; the destructor calls it)
    void setPlaybackDevice(const std::string& name);  // friendly name in use, "" = nothing to watch; thread-safe
    LinkSnapshot snapshot() const;                    // last published snapshot; thread-safe
    LinkSnapshot pollOnce();                          // one synchronous poll on the calling thread
private:
    void run();
    mutable std::mutex mutex_;        // guards everything below
    std::condition_variable wake_;    // stop() and setPlaybackDevice() cut the poll interval short
    std::thread thread_;
    std::string playback_;
    LinkSnapshot snapshot_;
    unsigned long long deviceGen_ = 0;  // bumped on every device change: a poll of the old device is dropped
    bool running_ = false;
    bool pollNow_ = false;
};

}  // namespace qs
