// End-to-end check of the "who is listening" monitor: a child copy of this program opens a WASAPI
// capture stream on the capture side of a virtual cable, and the monitor must list it within 2 s and
// drop it within 5 s after the stream stops (a stopped session lingers as Inactive, so only ACTIVE
// sessions may be counted). Needs a virtual sound card (VB-CABLE): skipped (77) without one.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>  // after propsys.h: it only uses DEFINE_PROPERTYKEY

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "app/link_monitor.h"
#include "app/link_status.h"
#include "support/check.h"

namespace {

const wchar_t* const kStopEvent = L"Local\\QianShengLinkTestStop";

struct ComScope {
    ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComScope() {
        if (hr == S_OK) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    HRESULT hr;
};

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

std::string lowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

bool containsNoCase(const std::string& haystack, const char* needle) {
    return lowerAscii(haystack).find(lowerAscii(needle)) != std::string::npos;
}

bool sameName(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.data(), (int)a.size(), b.data(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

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

// Friendly names of the ACTIVE endpoints of one direction, in enumeration order.
std::vector<std::string> endpointNames(EDataFlow flow) {
    std::vector<std::string> names;
    ComScope com;
    if (FAILED(com.hr)) return names;
    ComRef<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)enumerator.out())) || !enumerator)
        return names;
    ComRef<IMMDeviceCollection> devices;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, devices.out())) || !devices) return names;
    UINT count = 0;
    if (FAILED(devices->GetCount(&count))) return names;
    for (UINT i = 0; i < count; ++i) {
        ComRef<IMMDevice> device;
        if (FAILED(devices->Item(i, device.out())) || !device) continue;
        const std::wstring name = trim(deviceName(device.p));
        if (!name.empty()) names.push_back(wideToUtf8(name));
    }
    return names;
}

std::string selfPath() {
    wchar_t buf[MAX_PATH * 4] = {0};
    const DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return wideToUtf8(std::wstring(buf, n));
}

std::string fileNameOf(const std::string& path) {
    const size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool listsExe(const qs::LinkSnapshot& snap, const std::string& exe) {
    for (const qs::LinkListener& l : snap.listeners)
        if (!l.exe.empty() && lowerAscii(l.exe) == lowerAscii(exe)) return true;
    return false;
}

bool listsPid(const qs::LinkSnapshot& snap, unsigned long pid) {
    for (const qs::LinkListener& l : snap.listeners)
        if (l.pid == pid) return true;
    return false;
}

void dump(const char* when, const qs::LinkSnapshot& snap) {
    std::printf("  [%s] known=%d endpointFound=%d endpoint='%s' error='%s' listeners=%zu\n", when, (int)snap.known,
                (int)snap.endpointFound, snap.endpointName.c_str(), snap.error.c_str(), snap.listeners.size());
    for (const qs::LinkListener& l : snap.listeners)
        std::printf("    pid %lu  exe '%s'  display '%s'\n", l.pid, l.exe.c_str(), l.display.c_str());
}

// Child mode: hold a shared-mode capture stream on one endpoint until the stop event is set.
int runCaptureChild(const std::string& endpointName) {
    ComScope com;
    if (FAILED(com.hr)) {
        std::printf("child: COM init failed (0x%08lX)\n", (unsigned long)com.hr);
        return 2;
    }
    ComRef<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)enumerator.out())) || !enumerator) {
        std::printf("child: no device enumerator\n");
        return 2;
    }
    ComRef<IMMDeviceCollection> devices;
    if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, devices.out())) || !devices) {
        std::printf("child: no capture endpoint list\n");
        return 2;
    }
    UINT count = 0;
    devices->GetCount(&count);
    ComRef<IMMDevice> device;
    const std::wstring want = trim(utf8ToWide(endpointName));
    for (UINT i = 0; i < count && !device; ++i) {
        ComRef<IMMDevice> candidate;
        if (FAILED(devices->Item(i, candidate.out())) || !candidate) continue;
        if (!sameName(trim(deviceName(candidate.p)), want)) continue;
        device.p = candidate.p;
        candidate.p = nullptr;
    }
    if (!device) {
        std::printf("child: capture endpoint '%s' not found\n", endpointName.c_str());
        return 3;
    }

    ComRef<IAudioClient> client;
    HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.out());
    if (FAILED(hr) || !client) {
        std::printf("child: IAudioClient failed (0x%08lX)\n", (unsigned long)hr);
        return 4;
    }
    WAVEFORMATEX* mix = nullptr;
    hr = client->GetMixFormat(&mix);
    if (FAILED(hr) || !mix) {
        std::printf("child: GetMixFormat failed (0x%08lX)\n", (unsigned long)hr);
        return 5;
    }
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2000000, 0, mix, nullptr);
    CoTaskMemFree(mix);
    if (FAILED(hr)) {
        std::printf("child: Initialize failed (0x%08lX)\n", (unsigned long)hr);
        return 6;
    }
    ComRef<IAudioCaptureClient> capture;
    hr = client->GetService(__uuidof(IAudioCaptureClient), (void**)capture.out());
    if (FAILED(hr) || !capture) {
        std::printf("child: IAudioCaptureClient failed (0x%08lX)\n", (unsigned long)hr);
        return 7;
    }
    hr = client->Start();
    if (FAILED(hr)) {
        std::printf("child: Start failed (0x%08lX)\n", (unsigned long)hr);
        return 8;
    }
    std::printf("child: capturing from '%s' (pid %lu)\n", endpointName.c_str(), GetCurrentProcessId());

    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, kStopEvent);
    const ULONGLONG deadline = GetTickCount64() + 60000;  // never outlive the test by more than a minute
    while (GetTickCount64() < deadline) {
        if (stop ? WaitForSingleObject(stop, 50) == WAIT_OBJECT_0 : (Sleep(50), false)) break;
        UINT32 frames = 0;
        if (FAILED(capture->GetNextPacketSize(&frames))) break;
        while (frames > 0) {
            BYTE* data = nullptr;
            UINT32 available = 0;
            DWORD flags = 0;
            if (FAILED(capture->GetBuffer(&data, &available, &flags, nullptr, nullptr))) break;
            capture->ReleaseBuffer(available);
            if (FAILED(capture->GetNextPacketSize(&frames))) break;
        }
    }
    client->Stop();
    if (stop) CloseHandle(stop);
    std::printf("child: stopped\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--capture") == 0) return runCaptureChild(argv[2]);

    // 1. The virtual cable to watch: the first playback endpoint that says CABLE Input / CABLE In.
    std::string playback;
    for (const std::string& name : endpointNames(eRender)) {
        if (containsNoCase(name, "CABLE Input") || containsNoCase(name, "CABLE In ")) {
            playback = name;
            break;
        }
    }
    if (playback.empty()) {
        std::printf("SKIPPED: no virtual cable playback endpoint (CABLE Input / CABLE In )\n");
        return 77;
    }
    const std::string captureName = qs::pairedCaptureName(playback);
    const std::string selfExe = fileNameOf(selfPath());
    QS_INFO("playback endpoint : %s", playback.c_str());
    QS_INFO("paired capture    : %s", captureName.c_str());
    QS_INFO("this exe          : %s", selfExe.c_str());

    qs::LinkMonitor monitor;
    monitor.setPlaybackDevice(playback);

    // 2. Nothing of ours listens yet: the paired endpoint exists and the monitor excludes itself.
    qs::LinkSnapshot snap = monitor.pollOnce();
    QS_CHECK(snap.known, "the session list could not be read: %s", snap.error.c_str());
    QS_CHECK(snap.endpointFound, "paired capture endpoint '%s' not found", captureName.c_str());
    QS_CHECK(!listsPid(snap, GetCurrentProcessId()), "the monitor lists its own process");
    dump("before", snap);

    // 3. A child copy of this program opens a capture stream on the paired endpoint.
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, kStopEvent);
    QS_CHECK(stopEvent != nullptr, "CreateEventW failed (error %lu)", GetLastError());
    std::wstring command = L"\"" + utf8ToWide(selfPath()) + L"\" --capture \"" + utf8ToWide(captureName) + L"\"";
    STARTUPINFOW startup;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child;
    ZeroMemory(&child, sizeof(child));
    const BOOL created = CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child);
    QS_CHECK(created != FALSE, "CreateProcessW failed (error %lu)", GetLastError());
    if (!created) {
        if (stopEvent) CloseHandle(stopEvent);
        return qsTestResult();
    }

    const ULONGLONG seen0 = GetTickCount64();
    bool seen = false;
    while (GetTickCount64() - seen0 < 2000) {
        snap = monitor.pollOnce();
        if (listsExe(snap, selfExe)) {
            seen = true;
            break;
        }
        Sleep(100);
    }
    QS_CHECK(seen, "the capture stream did not show up within 2 s (error: '%s')", snap.error.c_str());
    if (seen) QS_INFO("listener '%s' seen after %llu ms", selfExe.c_str(), GetTickCount64() - seen0);
    dump("with child", snap);

    if (stopEvent) SetEvent(stopEvent);
    const DWORD exited = WaitForSingleObject(child.hProcess, 10000);
    QS_CHECK(exited == WAIT_OBJECT_0, "the child did not exit within 10 s");
    DWORD exitCode = 1;
    if (exited == WAIT_OBJECT_0) GetExitCodeProcess(child.hProcess, &exitCode);
    else TerminateProcess(child.hProcess, 1);
    QS_CHECK(exited == WAIT_OBJECT_0 && exitCode == 0, "child exit code %lu", exitCode);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    if (stopEvent) CloseHandle(stopEvent);

    const ULONGLONG gone0 = GetTickCount64();
    bool gone = false;
    while (GetTickCount64() - gone0 < 5000) {
        snap = monitor.pollOnce();
        if (!listsExe(snap, selfExe)) {
            gone = true;
            break;
        }
        Sleep(100);
    }
    QS_CHECK(gone, "the listener was still listed 5 s after its stream stopped");
    if (gone) QS_INFO("listener gone after %llu ms", GetTickCount64() - gone0);
    dump("after stop", snap);

    // 4. The worker thread publishes on its own.
    monitor.start();
    monitor.setPlaybackDevice(playback);
    Sleep(3000);
    snap = monitor.snapshot();
    QS_CHECK(snap.known && snap.endpointFound, "the worker thread published nothing (error: '%s')", snap.error.c_str());
    QS_CHECK(!listsExe(snap, selfExe), "the stopped child is still listed by the worker thread");
    QS_INFO("worker thread: known=%d endpointFound=%d listeners=%zu", (int)snap.known, (int)snap.endpointFound, snap.listeners.size());
    monitor.stop();
    return qsTestResult();
}

#else

#include <cstdio>

int main() { std::puts("SKIPPED: Windows-only"); return 77; }

#endif
