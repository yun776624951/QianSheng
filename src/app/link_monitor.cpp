// Session monitor (Windows): find the capture endpoint that receives the playback device, then read
// its IAudioSessionManager2 session list. Everything is re-enumerated on every poll - one poll takes
// a few milliseconds and no COM object may be cached, because the worker thread and a UI-thread
// pollOnce() can run at the same time.
#include "link_monitor.h"

#include <algorithm>
#include <chrono>

#include "link_status.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>  // after propsys.h: it only uses DEFINE_PROPERTYKEY
#endif

namespace qs {

LinkMonitor::LinkMonitor() = default;

LinkMonitor::~LinkMonitor() { stop(); }

#ifdef _WIN32

namespace {

// COM is entered per poll and left again. The worker thread owns an MTA of its own; the UI thread
// is already in one (miniaudio), where CoInitializeEx returns S_FALSE and must not be undone.
struct ComScope {
    ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComScope() {
        if (hr == S_OK) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    HRESULT hr;
};

// Owns one COM reference so that every early return below releases what it acquired.
template <class T>
struct ComRef {
    ComRef() = default;
    ~ComRef() {
        if (p) p->Release();
    }
    ComRef(const ComRef&) = delete;
    ComRef& operator=(const ComRef&) = delete;
    T** out() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    T* p = nullptr;
};

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::wstring trim(const std::wstring& s) {
    const size_t first = s.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return std::wstring();
    const size_t last = s.find_last_not_of(L" \t\r\n");
    return s.substr(first, last - first + 1);
}

// The two sides of a cable are matched by name, and the names of the same endpoint differ in case
// and padding between the store and the device list: compare them trimmed and case-folded.
bool sameName(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.data(), (int)a.size(), b.data(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

// File name of a process, "" when it cannot be opened (other session, protected process).
std::string processFileName(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return std::string();
    std::wstring path;
    for (DWORD size = 512; size <= 32768; size *= 2) {
        path.assign(size, L'\0');
        DWORD len = size;
        if (QueryFullProcessImageNameW(process, 0, &path[0], &len)) {
            path.resize(len);
            CloseHandle(process);
            const size_t slash = path.find_last_of(L"\\/");
            if (slash != std::wstring::npos) path.erase(0, slash + 1);
            return wideToUtf8(path);
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
    }
    CloseHandle(process);
    return std::string();
}

// Friendly name of an endpoint, "" when its property store cannot be read.
std::wstring deviceName(IMMDevice* device) {
    ComRef<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.out())) || !store) return std::wstring();
    PROPVARIANT var;
    PropVariantInit(&var);
    std::wstring name;
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) name = var.pwszVal;
    PropVariantClear(&var);
    return name;
}

// Session display name. System sessions carry a resource string ("@%SystemRoot%\System32\
// AudioSrv.Dll,-202") instead of a name: those read as empty.
std::string sessionDisplayName(IAudioSessionControl* control) {
    LPWSTR raw = nullptr;
    std::string name;
    if (SUCCEEDED(control->GetDisplayName(&raw)) && raw) {
        const std::wstring w = trim(raw);
        if (!w.empty() && w[0] != L'@') name = wideToUtf8(w);
    }
    if (raw) CoTaskMemFree(raw);
    return name;
}

// ASCII case-insensitive order; bytes above ASCII keep their order (exe names are compared, not
// shown, so a stable total order is all that is needed).
int compareNoCase(const std::string& a, const std::string& b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const unsigned char ca = (unsigned char)a[i], cb = (unsigned char)b[i];
        const unsigned char la = (ca >= 'A' && ca <= 'Z') ? (unsigned char)(ca - 'A' + 'a') : ca;
        const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? (unsigned char)(cb - 'A' + 'a') : cb;
        if (la != lb) return la < lb ? -1 : 1;
    }
    if (a.size() == b.size()) return 0;
    return a.size() < b.size() ? -1 : 1;
}

LinkSnapshot readListeners(const std::string& playback) {
    LinkSnapshot snap;
    if (playback.empty()) return snap;  // nothing is playing anywhere: nothing to watch
    const std::string target = pairedCaptureName(playback);
    snap.endpointName = target;
    // A failure must never look like "nobody is listening": known stays false, the reason is
    // published and the next poll retries.
    auto failed = [&snap, &target](const char* why) {
        snap = LinkSnapshot();
        snap.endpointName = target;
        snap.error = why;
        return snap;
    };

    ComScope com;
    if (FAILED(com.hr)) return failed("COM init failed");

    ComRef<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)enumerator.out())) || !enumerator)
        return failed("device enumerator failed");

    ComRef<IMMDeviceCollection> devices;
    if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, devices.out())) || !devices) return failed("endpoint list failed");
    UINT deviceCount = 0;
    if (FAILED(devices->GetCount(&deviceCount))) return failed("endpoint list failed");

    const std::wstring want = trim(utf8ToWide(target));
    ComRef<IMMDevice> endpoint;
    std::wstring endpointName;
    for (UINT i = 0; i < deviceCount; ++i) {
        ComRef<IMMDevice> device;
        if (FAILED(devices->Item(i, device.out())) || !device) continue;  // one unreadable device must not hide the others
        const std::wstring name = trim(deviceName(device.p));
        if (name.empty() || !sameName(name, want)) continue;
        endpoint.p = device.p;  // keep the reference past this iteration
        device.p = nullptr;
        endpointName = name;
        break;
    }
    if (!endpoint) {
        snap.known = true;  // the endpoint list was read; the paired endpoint is simply not there
        return snap;
    }

    ComRef<IAudioSessionManager2> manager;
    if (FAILED(endpoint->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)manager.out())) || !manager)
        return failed("session manager failed");
    ComRef<IAudioSessionEnumerator> sessions;
    if (FAILED(manager->GetSessionEnumerator(sessions.out())) || !sessions) return failed("session list failed");
    int sessionCount = 0;
    if (FAILED(sessions->GetCount(&sessionCount))) return failed("session list failed");

    const DWORD self = GetCurrentProcessId();
    for (int i = 0; i < sessionCount; ++i) {
        ComRef<IAudioSessionControl> control;
        if (FAILED(sessions->GetSession(i, control.out())) || !control) return failed("session read failed");
        AudioSessionState state = AudioSessionStateInactive;
        if (FAILED(control->GetState(&state))) return failed("session read failed");
        if (state != AudioSessionStateActive) continue;  // a stopped session lingers forever, only live ones count
        ComRef<IAudioSessionControl2> control2;
        if (FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2), (void**)control2.out())) || !control2) return failed("session read failed");
        if (control2->IsSystemSoundsSession() == S_OK) continue;  // S_FALSE for every other session; a failure here is not fatal, pid 0 below catches the same session
        DWORD pid = 0;
        if (FAILED(control2->GetProcessId(&pid))) return failed("session read failed");
        if (pid == 0 || pid == self) continue;
        LinkListener listener;
        listener.pid = pid;
        listener.exe = processFileName(pid);
        listener.display = sessionDisplayName(control.p);
        snap.listeners.push_back(listener);
    }

    std::stable_sort(snap.listeners.begin(), snap.listeners.end(),
                     [](const LinkListener& a, const LinkListener& b) { return compareNoCase(a.exe, b.exe) < 0; });
    snap.known = true;
    snap.endpointFound = true;
    snap.endpointName = wideToUtf8(endpointName);
    snap.error.clear();
    snap.updatedAtMs = GetTickCount64();
    return snap;
}

}  // namespace

void LinkMonitor::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return;
    running_ = true;
    pollNow_ = true;  // the first answer must not wait a full interval
    try {
        thread_ = std::thread(&LinkMonitor::run, this);
    } catch (...) {
        running_ = false;  // no thread: stay a passive snapshot holder instead of throwing into the UI
    }
}

void LinkMonitor::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) return;
        running_ = false;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();  // outside the lock: the thread needs it to see running_
}

void LinkMonitor::setPlaybackDevice(const std::string& name) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (playback_ == name) return;
        playback_ = name;
        snapshot_ = LinkSnapshot();  // the old answer belongs to another device
        ++deviceGen_;
        pollNow_ = true;
    }
    wake_.notify_all();
}

LinkSnapshot LinkMonitor::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

LinkSnapshot LinkMonitor::pollOnce() {
    std::string playback;
    unsigned long long gen = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        playback = playback_;
        gen = deviceGen_;
    }
    LinkSnapshot snap;
    try {
        snap = readListeners(playback);
    } catch (...) {
        snap = LinkSnapshot();
        snap.endpointName = pairedCaptureName(playback);
        snap.error = "unexpected failure";
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (gen == deviceGen_) snapshot_ = snap;  // the device changed while polling: keep the reset snapshot
    return snap;
}

void LinkMonitor::run() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(kPollMs), [this] { return !running_ || pollNow_; });
            if (!running_) return;
            pollNow_ = false;
        }
        pollOnce();
    }
}

#else

void LinkMonitor::start() {}

void LinkMonitor::stop() {}

void LinkMonitor::setPlaybackDevice(const std::string&) {}

LinkSnapshot LinkMonitor::snapshot() const { return snapshot_; }

LinkSnapshot LinkMonitor::pollOnce() { return LinkSnapshot(); }

#endif

}  // namespace qs
