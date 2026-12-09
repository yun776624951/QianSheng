#include "ai_bridge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <vector>
#include "../../third_party/json.hpp"
#include "child_process.h"
#include "platform.h"
#include "ring_buffer.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#endif

namespace qs {

const char* aiStateName(AiState s) {
    switch (s) {
        case AiState::Off: return "off";
        case AiState::Starting: return "starting";
        case AiState::Loading: return "loading";
        case AiState::Ready: return "ready";
        case AiState::Error: return "error";
    }
    return "?";
}

#ifdef _WIN32

namespace {

struct PrivateSecurity {
    SECURITY_ATTRIBUTES attrs{};
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ~PrivateSecurity() { if (descriptor) LocalFree(descriptor); }
};

bool createPrivateSecurity(PrivateSecurity& sec) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<BYTE> data(bytes);
    const bool ok = bytes && GetTokenInformation(token, TokenUser, data.data(), bytes, &bytes);
    CloseHandle(token);
    if (!ok) return false;
    const auto* user = reinterpret_cast<const TOKEN_USER*>(data.data());
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sid)) return false;
    const std::wstring dacl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    sec.descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(dacl.c_str(), SDDL_REVISION_1, &sec.descriptor, nullptr)) return false;
    sec.attrs.nLength = sizeof(sec.attrs);
    sec.attrs.lpSecurityDescriptor = sec.descriptor;
    sec.attrs.bInheritHandle = FALSE;
    return true;
}

bool randomNameSuffix(wchar_t out[33]) {
    unsigned char bytes[16];
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return false;
    constexpr wchar_t hex[] = L"0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        out[i * 2] = hex[bytes[i] >> 4];
        out[i * 2 + 1] = hex[bytes[i] & 15];
    }
    out[32] = 0;
    return true;
}

// ---- protocol v1 (keep in sync with ai/qs_ai/worker.py)
constexpr uint32_t kMagic = 0x49415351u;  // "QSAI"
constexpr uint32_t kVersion = 1;
constexpr size_t kHeaderBytes = 4096;
constexpr size_t kMaxFrames = 131072;
constexpr size_t kMapBytes = kHeaderBytes + 2 * kMaxFrames * sizeof(float);
constexpr size_t kInOff = kHeaderBytes;
constexpr size_t kOutOff = kHeaderBytes + kMaxFrames * sizeof(float);
constexpr size_t oMagic = 0, oVersion = 4, oState = 8, oReqSeq = 12, oRespSeq = 16, oFrames = 20, oRate = 24;
constexpr size_t oPitch = 32, oFormant = 36, oIndex = 40, oRms = 44, oGate = 48, oInferMs = 56, oF0 = 64, oHostPid = 68;
constexpr size_t oText = 128, kTextBytes = 512;
constexpr int kStStarting = 1, kStLoading = 2, kStReady = 3, kStError = -1, kStStop = -2;

constexpr int kFs = 48000;
constexpr int kMarginStep = 480;              // +10 ms of output headroom after every underrun
constexpr long long kTrimWindow = 2 * kFs;    // latency trimming looks at 2 s of playback
constexpr long long kTrimMin = 480;           // ... and only removes more than 10 ms
constexpr unsigned kHeartbeatMs = 1000;       // idle heartbeat (the worker gives up after 3 s)
constexpr unsigned long long kStallMs = 2000;  // no answer for this long: the UI shows "waiting"
constexpr unsigned long long kHangMs = 15000;  // fallback until the block is known (see Impl::hangMs)

std::atomic<unsigned> gInstance{0};

struct Header {
    uint8_t* base = nullptr;
    uint32_t u32(size_t o) const { return *reinterpret_cast<volatile const uint32_t*>(base + o); }
    int32_t i32(size_t o) const { return *reinterpret_cast<volatile const int32_t*>(base + o); }
    float f32(size_t o) const { return *reinterpret_cast<volatile const float*>(base + o); }
    void setU32(size_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(base + o) = v; }
    void setI32(size_t o, int32_t v) { *reinterpret_cast<volatile int32_t*>(base + o) = v; }
    void setF32(size_t o, float v) { *reinterpret_cast<volatile float*>(base + o) = v; }
    float* input() { return reinterpret_cast<float*>(base + kInOff); }
    const float* output() const { return reinterpret_cast<const float*>(base + kOutOff); }
    std::string text() const {
        char b[kTextBytes];
        for (size_t i = 0; i < kTextBytes; ++i) b[i] = (char)*reinterpret_cast<volatile const uint8_t*>(base + oText + i);
        b[kTextBytes - 1] = 0;
        return std::string(b, std::strlen(b));
    }
};

void zero(float* p, int n) {
    if (n > 0) std::memset(p, 0, sizeof(float) * (size_t)n);
}

void sanitize(float* p, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(p[i])) p[i] = 0.0f;
}

std::wstring stamp(unsigned n) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    swprintf(b, 64, L"%04u%02u%02u-%02u%02u%02u-%u", (unsigned)t.wYear, (unsigned)t.wMonth, (unsigned)t.wDay, (unsigned)t.wHour, (unsigned)t.wMinute,
             (unsigned)t.wSecond, n);
    return b;
}

std::string codeOf(const std::string& text) {
    const size_t c = text.find(':');
    return c == std::string::npos ? std::string() : text.substr(0, c);
}

// "delay_ms=<number>" in the worker's ready text, < 0 if absent.
double parseDelayMs(const std::string& text) {
    const size_t p = text.find("delay_ms=");
    if (p == std::string::npos) return -1.0;
    char* end = nullptr;
    const double v = std::strtod(text.c_str() + p + 9, &end);
    return (end != text.c_str() + p + 9 && std::isfinite(v) && v >= 0.0 && v < 5000.0) ? v : -1.0;
}

// "block_ms=<int>" at the end of the worker's ready text: the block it settled on, -1 if absent or
// unusable. The worker rejects a request whose frame count differs from its block, so the client
// may only adopt a value that still fits the request it made.
int parseBlockMs(const std::string& text, int maxMs) {
    const size_t p = text.find("block_ms=");
    if (p == std::string::npos) return -1;
    const char* s = text.c_str() + p + 9;
    char* end = nullptr;
    const long v = std::strtol(s, &end, 10);
    if (end == s || *s < '0' || *s > '9') return -1;                  // no plain integer
    if (*end != '\0' && *end != ' ') return -1;                       // ... or something follows it
    if (v < 40 || v > maxMs || v % 10 != 0) return -1;
    return (int)v;
}

}  // namespace

struct AiVoiceClient::Impl {
    // ---- set by start(), constant while running
    AiWorkerConfig cfg;
    // The worker may settle on a smaller block while it loads and says so in its ready text, so the
    // value is shared: the client thread adopts it, the audio thread notices it in process().
    std::atomic<int> block{4800};
    unsigned long long hangMs = kHangMs;  // no answer for this long: the worker is stuck (set at ready)
    int algDelay = 0;  // worker delay beyond the block buffering, samples
    std::wstring logPath;
    unsigned long long startTick = 0;

    ChildProcess child;
    HANDLE map = nullptr, reqEv = nullptr, respEv = nullptr, dataEv = nullptr, stopEv = nullptr;
    Header hdr;
    std::thread thread;

    // ---- audio thread <-> client thread
    SpscRing inRing, outRing;
    std::atomic<bool> active{false}, busy{false};
    std::atomic<uint64_t> dropped{0}, late{0}, trims{0};
    std::atomic<int> marginPub{0}, latencyPub{0};

    // ---- audio thread only
    enum class Play { Waiting, Countdown, Playing };
    Play play = Play::Waiting;
    int blockSeen = 0;  // the block the margin below was derived from
    int margin = 0, countdown = 0;
    long long troughMin = LLONG_MAX, windowLeft = kTrimWindow;

    // ---- client thread only
    uint32_t seq = 0;
    std::array<float, 128> hist{};
    uint64_t histN = 0;
    float inferEma = 0.0f;

    // ---- shared with the UI
    mutable std::mutex mu;  // params + st
    AiParams params;
    AiStatus st;

    void logLine(const std::string& line) {
        if (logPath.empty()) return;
        HANDLE f = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        const std::string s = "[QianSheng] " + line + "\r\n";
        DWORD w = 0;
        WriteFile(f, s.data(), (DWORD)s.size(), &w, nullptr);
        CloseHandle(f);
    }

    void setState(AiState s, const std::string& text) {
        std::lock_guard<std::mutex> lk(mu);
        st.state = s;
        st.text = text;
        st.errorCode = s == AiState::Error ? codeOf(text) : std::string();
        st.stalled = false;  // a new state ends the "waiting for the worker" hint (fail(), start())
    }

    void fail(const std::string& text) {
        active.store(false, std::memory_order_release);
        setState(AiState::Error, text);
        logLine("error: " + text);
        child.terminate();
    }

    void publishLatency() {
        const int infer = (int)std::lround(inferEma * (kFs / 1000.0f));
        latencyPub.store(block.load(std::memory_order_acquire) + marginPub.load(std::memory_order_relaxed) + infer + algDelay,
                         std::memory_order_relaxed);
    }

    void discardInput() { inRing.consume(inRing.available()); }

    // ------------------------------------------------------------ client thread
    enum class Xr { Ok, Stop, Exited, Error, Hung };

    Xr exchange(uint32_t frames) {
        AiParams p;
        {
            std::lock_guard<std::mutex> lk(mu);
            p = params;
        }
        hdr.setF32(oPitch, p.pitch);
        hdr.setF32(oFormant, p.formant);
        hdr.setF32(oIndex, p.indexRate);
        hdr.setF32(oRms, p.rmsMix);
        hdr.setF32(oGate, p.gateDb);
        hdr.setU32(oF0, (uint32_t)std::max(0, p.f0Method));
        hdr.setU32(oFrames, frames);
        if (++seq == 0) seq = 1;
        hdr.setU32(oReqSeq, seq);  // the worker reads everything above after the event
        SetEvent(reqEv);
        const unsigned long long t0 = GetTickCount64();
        HANDLE w3[3] = {respEv, stopEv, (HANDLE)child.handle()};
        // slow = the answer took longer than the block it was asked for (the block in use, which
        // may be smaller than the requested one)
        const unsigned long long slowMs = frames / (kFs / 1000);
        bool slowCounted = false, stalledSet = false;
        for (;;) {
            const DWORD w = WaitForMultipleObjects(3, w3, FALSE, 50);
            if (hdr.u32(oRespSeq) == seq) {
                if (stalledSet) {
                    std::lock_guard<std::mutex> lk(mu);
                    st.stalled = false;
                }
                return Xr::Ok;
            }
            if (w == WAIT_OBJECT_0 + 1) return Xr::Stop;
            if (w == WAIT_OBJECT_0 + 2) return Xr::Exited;
            if (hdr.i32(oState) == kStError) return Xr::Error;
            const unsigned long long waited = GetTickCount64() - t0;
            if (frames && !slowCounted && waited > slowMs) {
                slowCounted = true;
                std::lock_guard<std::mutex> lk(mu);
                ++st.slow;
            }
            if (!stalledSet && waited > kStallMs) {
                stalledSet = true;
                std::lock_guard<std::mutex> lk(mu);
                st.stalled = true;
            }
            if (waited > hangMs) return Xr::Hung;
        }
    }

    void onBlockDone() {
        const float ms = hdr.f32(oInferMs);
        const float v = std::isfinite(ms) && ms >= 0.0f ? ms : 0.0f;
        hist[(size_t)(histN % hist.size())] = v;
        ++histN;
        inferEma = inferEma <= 0.0f ? v : inferEma + 0.05f * (v - inferEma);
        publishLatency();
        std::lock_guard<std::mutex> lk(mu);
        st.inferMs = v;
        st.blocks = histN;
        if ((histN & 15) == 0) {
            std::array<float, 128> s = hist;
            const size_t cnt = (size_t)std::min<uint64_t>(histN, s.size());
            std::sort(s.begin(), s.begin() + (ptrdiff_t)cnt);
            st.inferP95Ms = s[std::min(cnt - 1, (size_t)(0.95 * (double)(cnt - 1) + 0.5))];
        }
    }

    void onReady() {
        const std::string text = hdr.text();
        // The worker may have settled on a smaller block while loading. It refuses a request whose
        // frame count differs from its own, so the choice is adopted here, before the first exchange
        // (the output ring is still empty and playback is waiting).
        const int chosen = parseBlockMs(text, cfg.blockMs);
        if (chosen > 0) block.store(chosen * (kFs / 1000), std::memory_order_release);
        const int blockMsNow = chosen > 0 ? chosen : cfg.blockMs;
        hangMs = std::max<unsigned long long>(5000, 8ull * (unsigned long long)blockMsNow);
        double ms = parseDelayMs(text);
        if (ms < 0.0) ms = cfg.fakeEngine ? blockMsNow : std::min(cfg.crossfadeMs, 40) + 10;
        algDelay = (int)std::lround(ms * (kFs / 1000.0));
        {
            std::lock_guard<std::mutex> lk(mu);
            st.state = AiState::Ready;
            st.text = text;
            st.errorCode.clear();
            st.loadSeconds = (float)(GetTickCount64() - startTick) / 1000.0f;
            if (chosen > 0) st.blockMs = chosen;
        }
        publishLatency();
        logLine("ready: " + text);
    }

    std::string hungText() const {
        return "worker_hung: the AI worker did not answer for " + std::to_string(hangMs / 1000) + " s";
    }

    void workerExited() {
        const int code = child.exitCode();
        const std::string text = hdr.text();
        if (hdr.i32(oState) == kStError && !text.empty()) fail(text);
        else fail("worker_exited: the AI worker ended unexpectedly (exit code " + std::to_string(code) + ")");
    }

    void run() {
        HANDLE waits[3] = {stopEv, dataEv, (HANDLE)child.handle()};
        unsigned long long lastReq = GetTickCount64();
        bool ready = false;
        for (;;) {
            const DWORD w = WaitForMultipleObjects(3, waits, FALSE, 100);
            if (w == WAIT_OBJECT_0) return;
            if (w == WAIT_OBJECT_0 + 2) { workerExited(); return; }
            const int s = hdr.i32(oState);
            if (s == kStError) {
                const std::string text = hdr.text();
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (st.state == AiState::Error && st.text == text) { discardInput(); continue; }
                }
                fail(text.empty() ? "worker_error: unknown error" : text);
                discardInput();
                continue;  // the worker exits by itself; the exit is noticed above
            }
            if (s != kStReady) {
                discardInput();  // nothing to convert yet: the audio thread plays silence
                const std::string text = hdr.text();
                std::lock_guard<std::mutex> lk(mu);
                st.state = s == kStLoading ? AiState::Loading : AiState::Starting;
                if (!text.empty()) st.text = text;
                continue;
            }
            if (!ready) {
                onReady();
                ready = true;
                lastReq = GetTickCount64();
            }
            // One read per round: what is read, exchanged and written back is one and the same block
            // (the worker rejects anything else), even if it were to change meanwhile.
            const int blk = block.load(std::memory_order_acquire);
            while (inRing.available() >= (size_t)blk) {
                const size_t avail = inRing.available();
                if (avail > (size_t)blk * 3) {  // after a stall: only the newest block
                    const size_t skip = avail - (size_t)blk;
                    inRing.consume(skip);
                    dropped.fetch_add(skip, std::memory_order_relaxed);
                }
                inRing.read(hdr.input(), (size_t)blk);
                const Xr r = exchange((uint32_t)blk);
                if (r == Xr::Stop) return;
                if (r == Xr::Exited) { workerExited(); return; }
                if (r == Xr::Error) { fail(hdr.text()); break; }
                if (r == Xr::Hung) {
                    fail(hungText());
                    return;
                }
                if (!active.load(std::memory_order_acquire)) return;
                outRing.write(hdr.output(), (size_t)blk);
                onBlockDone();
                lastReq = GetTickCount64();
            }
            if (GetTickCount64() - lastReq >= kHeartbeatMs) {
                const Xr r = exchange(0);
                if (r == Xr::Stop) return;
                if (r == Xr::Exited) { workerExited(); return; }
                if (r == Xr::Hung) {
                    fail(hungText());
                    return;
                }
                if (!active.load(std::memory_order_acquire)) return;
                lastReq = GetTickCount64();
            }
        }
    }

    // ------------------------------------------------------------ audio thread
    void readPlaying(float* dst, int m) {
        const size_t avail = outRing.available();
        if (avail < (size_t)m) {  // the worker is late: silence, and more headroom from now on
            const size_t got = outRing.read(dst, avail);
            sanitize(dst, (int)got);
            zero(dst + got, m - (int)got);
            late.fetch_add(1, std::memory_order_relaxed);
            margin = std::min(margin + kMarginStep, blockSeen);
            marginPub.store(margin, std::memory_order_relaxed);
            play = Play::Waiting;
            return;
        }
        // Remember the lowest fill after a read: that is the headroom left for the next block. If
        // over 2 s it never got near the target margin (e.g. the first block was slow), drop the
        // surplus with a short cross-fade so the latency does not stay high.
        troughMin = std::min(troughMin, (long long)avail - m);
        windowLeft -= m;
        if (windowLeft <= 0) {
            const long long excess = troughMin - margin;
            windowLeft = kTrimWindow;
            troughMin = LLONG_MAX;
            if (excess > kTrimMin && (long long)avail >= excess + 2LL * m) {
                const size_t k = (size_t)excess;
                for (int i = 0; i < m; ++i) {
                    const float w = (float)(i + 1) / (float)(m + 1);
                    dst[i] = outRing.peek((size_t)i) * (1.0f - w) + outRing.peek(k + (size_t)i) * w;
                }
                outRing.consume(k + (size_t)m);
                sanitize(dst, m);
                trims.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        outRing.read(dst, (size_t)m);
        sanitize(dst, m);
    }

    void render(float* out, int n) {
        int off = 0;
        if (play == Play::Waiting) {
            if (outRing.available() < (size_t)blockSeen) { zero(out, n); return; }
            play = Play::Countdown;  // start one margin late: room for slower blocks
            countdown = margin;
        }
        if (play == Play::Countdown) {
            const int z = std::min(n, countdown);
            zero(out, z);
            countdown -= z;
            off = z;
            if (countdown > 0) return;
            play = Play::Playing;
            troughMin = LLONG_MAX;
            windowLeft = kTrimWindow;
        }
        if (off < n) readPlaying(out + off, n - off);
    }

    // ------------------------------------------------------------ lifecycle
    void closeHandles() {
        if (hdr.base) UnmapViewOfFile(hdr.base);
        hdr.base = nullptr;
        for (HANDLE* h : {&map, &reqEv, &respEv, &dataEv, &stopEv}) {
            if (*h) CloseHandle(*h);
            *h = nullptr;
        }
    }
};

AiVoiceClient::AiVoiceClient() : d_(new Impl) {}
AiVoiceClient::~AiVoiceClient() { stop(); }

bool AiVoiceClient::start(const AiWorkerConfig& cfgIn, std::string* error) {
    stop();
    Impl& d = *d_;
    auto fail = [&](const std::string& e) {
        if (error) *error = e;
        d.child.close();
        d.closeHandles();
        d.setState(AiState::Error, "start_failed: " + e);
        return false;
    };
    AiWorkerConfig cfg = cfgIn;
    if (cfg.blockMs < 40 || cfg.blockMs > 500 || cfg.blockMs % 10 != 0) return fail("block size must be 40..500 ms in steps of 10 ms");
    cfg.crossfadeMs = std::max(10, std::min(cfg.crossfadeMs, 500));
    cfg.extraMs = std::max(0, std::min(cfg.extraMs, 5000));
    if (GetFileAttributesW(cfg.python.c_str()) == INVALID_FILE_ATTRIBUTES) return fail("Python of the AI environment not found: " + wideToUtf8(cfg.python));
    if (GetFileAttributesW((cfg.aiDir + L"\\qs_ai\\worker.py").c_str()) == INVALID_FILE_ATTRIBUTES)
        return fail("AI program files not found: " + wideToUtf8(cfg.aiDir + L"\\qs_ai\\worker.py"));
    if (!cfg.fakeEngine && GetFileAttributesW(cfg.modelPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        return fail("model file not found: " + wideToUtf8(cfg.modelPath));
    d.cfg = cfg;
    // The rings are sized for the requested block: the worker only ever picks a smaller one.
    const int blk = cfg.blockMs * (kFs / 1000);
    d.block.store(blk, std::memory_order_release);
    d.hangMs = std::max<unsigned long long>(5000, 8ull * (unsigned long long)cfg.blockMs);
    d.algDelay = cfg.fakeEngine ? blk : (std::min(cfg.crossfadeMs, 40) + 10) * (kFs / 1000);
    d.inRing.init((size_t)blk * 4 + 16384);
    d.outRing.init((size_t)blk * 4 + 16384);
    d.play = Impl::Play::Waiting;
    d.blockSeen = blk;
    d.margin = std::min(blk, std::max(blk / 2, 960));
    d.marginPub.store(d.margin);
    d.countdown = 0;
    d.dropped.store(0);
    d.late.store(0);
    d.trims.store(0);
    d.seq = 0;
    d.histN = 0;
    d.inferEma = 0.0f;
    d.publishLatency();

    PrivateSecurity security;
    if (!createPrivateSecurity(security)) return fail("cannot restrict shared-memory access (error " + std::to_string(GetLastError()) + ")");
    const unsigned long pid = GetCurrentProcessId();
    const unsigned n = ++gInstance;
    wchar_t random[33];
    if (!randomNameSuffix(random)) return fail("cannot generate a private IPC name");
    const std::wstring base = L"Local\\QianShengAI_" + std::to_wstring(pid) + L"_" + random;
    const std::wstring mapName = base + L"_map", reqName = base + L"_request", respName = base + L"_response";
    d.map = CreateFileMappingW(INVALID_HANDLE_VALUE, &security.attrs, PAGE_READWRITE, 0, (DWORD)kMapBytes, mapName.c_str());
    if (!d.map) return fail("cannot create shared memory (error " + std::to_string(GetLastError()) + ")");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return fail("shared-memory name collision");
    d.hdr.base = (uint8_t*)MapViewOfFile(d.map, FILE_MAP_ALL_ACCESS, 0, 0, kMapBytes);
    if (!d.hdr.base) return fail("cannot map shared memory (error " + std::to_string(GetLastError()) + ")");
    std::memset(d.hdr.base, 0, kHeaderBytes);
    d.hdr.setU32(oMagic, kMagic);
    d.hdr.setU32(oVersion, kVersion);
    d.hdr.setI32(oState, 0);
    d.hdr.setU32(oRate, (uint32_t)kFs);
    d.hdr.setU32(oHostPid, (uint32_t)pid);
    d.reqEv = CreateEventW(&security.attrs, FALSE, FALSE, reqName.c_str());
    if (!d.reqEv) return fail("cannot create the request event (error " + std::to_string(GetLastError()) + ")");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return fail("request-event name collision");
    d.respEv = CreateEventW(&security.attrs, FALSE, FALSE, respName.c_str());
    if (!d.respEv) return fail("cannot create the response event (error " + std::to_string(GetLastError()) + ")");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return fail("response-event name collision");
    d.dataEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    d.stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!d.dataEv || !d.stopEv) return fail("cannot create events");

    makeDirectory(wideToUtf8(cfg.logDir));
    const std::wstring tag = stamp(n);
    const std::wstring cfgPath = cfg.logDir + L"\\worker-" + tag + L".json";
    d.logPath = cfg.logDir + L"\\worker-" + tag + L".log";
    std::string json;
    try {
        nlohmann::json j;
        j["rvc_root"] = wideToUtf8(cfg.aiDir + L"\\rvc");
        j["assets_root"] = wideToUtf8(cfg.assetsDir);
        j["model_path"] = wideToUtf8(cfg.modelPath);
        j["index_path"] = wideToUtf8(cfg.indexPath);
        j["sample_rate"] = kFs;
        j["block_ms"] = cfg.blockMs;
        j["crossfade_ms"] = cfg.crossfadeMs;
        j["extra_ms"] = cfg.extraMs;
        j["heartbeat_s"] = cfg.heartbeatS;
        j["auto_block"] = cfg.autoBlock;
        if (cfg.fakeEngine) {
            j["fake_load_ms"] = cfg.fakeLoadMs;
            j["fake_infer_ms"] = cfg.fakeInferMs;
            // only a value the worker accepts is passed on; anything else means "do not report"
            if (cfg.fakeBlockMs >= 40 && cfg.fakeBlockMs <= 500 && cfg.fakeBlockMs % 10 == 0) j["fake_block_ms"] = cfg.fakeBlockMs;
        }
        json = j.dump(2);
    } catch (...) {
        return fail("cannot write the worker configuration");
    }
    if (!writeFileAtomic(wideToUtf8(cfgPath), json)) return fail("cannot write " + wideToUtf8(cfgPath));

    ChildOptions o;
    o.exe = cfg.python;
    o.args = {L"-E", L"-s", L"-u", L"-X", L"utf8", L"-m", L"qs_ai.worker", L"--map", mapName, L"--request", reqName,
              L"--response", respName, L"--config", cfgPath, L"--parent-pid", std::to_wstring(pid)};
    if (cfg.fakeEngine) o.args.push_back(L"--fake-engine");
    o.cwd = cfg.aiDir;
    o.logFile = d.logPath;
    std::string err;
    if (!d.child.start(o, &err)) return fail("cannot start the AI worker: " + err);
    d.startTick = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(d.mu);
        d.st = AiStatus{};
        d.st.state = AiState::Starting;
        d.st.text = "starting";
        d.st.blockMs = cfg.blockMs;
        d.st.workerPid = d.child.pid();
        d.st.inJob = d.child.inJob();
        d.st.logPath = d.logPath;
    }
    d.active.store(true, std::memory_order_release);
    try {
        d.thread = std::thread([&d] { d.run(); });
    } catch (...) {
        d.active.store(false, std::memory_order_release);
        return fail("cannot create the AI client thread");
    }
    if (error) error->clear();
    return true;
}

void AiVoiceClient::stop() {
    Impl& d = *d_;
    // 1. the audio thread stops touching the rings (it gets silence from now on); a callback that
    //    is already running finishes within a chunk, so the wait is capped
    d.active.store(false);
    const unsigned long long busyT0 = GetTickCount64();
    while (d.busy.load() && GetTickCount64() - busyT0 < 200) std::this_thread::yield();
    // 2. the client thread
    if (d.thread.joinable()) {
        SetEvent(d.stopEv);
        d.thread.join();
    }
    // 3. the worker: polite request, then the Job Object
    if (d.child.started()) {
        if (d.hdr.base) {
            d.hdr.setI32(oState, kStStop);
            SetEvent(d.reqEv);
        }
        if (!d.child.wait(500)) d.logLine("worker did not stop within 0.5 s; terminated");  // the Job Object ends it
        d.child.close();
    }
    d.closeHandles();
    std::lock_guard<std::mutex> lk(d.mu);
    const bool keepError = d.st.state == AiState::Error;
    const AiStatus last = d.st;
    d.st = AiStatus{};
    if (keepError) {  // the reason stays visible after the client was stopped
        d.st.state = AiState::Error;
        d.st.text = last.text;
        d.st.errorCode = last.errorCode;
        d.st.logPath = last.logPath;
    }
}

bool AiVoiceClient::started() const { return d_->thread.joinable(); }

void AiVoiceClient::setParams(const AiParams& p) {
    std::lock_guard<std::mutex> lk(d_->mu);
    d_->params = p;
}

AiStatus AiVoiceClient::status() const {
    const Impl& d = *d_;
    AiStatus s;
    {
        std::lock_guard<std::mutex> lk(d.mu);
        s = d.st;
    }
    s.late = d.late.load(std::memory_order_relaxed);
    s.dropped = d.dropped.load(std::memory_order_relaxed);
    s.latencyMs = (float)d.latencyPub.load(std::memory_order_relaxed) * 1000.0f / (float)kFs;
    return s;
}

void AiVoiceClient::process(const float* in, float* out, int n) noexcept {
    Impl& d = *d_;
    d.busy.store(true);
    if (!d.active.load()) {
        d.busy.store(false);
        zero(out, n);
        return;
    }
    const int b = d.block.load(std::memory_order_acquire);
    if (b != d.blockSeen) {
        // The worker settled on another block while it was loading (before the first exchange, so
        // the output ring is empty and nothing is playing): derive the headroom for it.
        d.blockSeen = b;
        d.margin = std::min(b, std::max(b / 2, 960));
        d.marginPub.store(d.margin, std::memory_order_relaxed);
        d.play = Impl::Play::Waiting;
        d.countdown = 0;
    }
    const size_t lost = d.inRing.write(in, (size_t)n);
    if (lost) d.dropped.fetch_add(lost, std::memory_order_relaxed);
    if (d.inRing.used() >= (size_t)d.blockSeen) SetEvent(d.dataEv);  // wakes the client thread; never blocks
    d.render(out, n);
    if (!d.active.load(std::memory_order_acquire)) zero(out, n);
    d.busy.store(false);
}

int AiVoiceClient::latencySamples() const noexcept { return std::max(0, d_->latencyPub.load(std::memory_order_relaxed)); }

#else  // ------------------------------------------------------------------ non-Windows stub

struct AiVoiceClient::Impl {};
AiVoiceClient::AiVoiceClient() : d_(new Impl) {}
AiVoiceClient::~AiVoiceClient() = default;
bool AiVoiceClient::start(const AiWorkerConfig&, std::string* error) {
    if (error) *error = "the AI voice is only available on Windows";
    return false;
}
void AiVoiceClient::stop() {}
bool AiVoiceClient::started() const { return false; }
void AiVoiceClient::setParams(const AiParams&) {}
AiStatus AiVoiceClient::status() const { return AiStatus{}; }
void AiVoiceClient::process(const float*, float* out, int n) noexcept { std::memset(out, 0, sizeof(float) * (size_t)(n > 0 ? n : 0)); }
int AiVoiceClient::latencySamples() const noexcept { return 0; }

#endif

}  // namespace qs
