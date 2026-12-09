// AiVoiceClient against the real Python worker (python -m qs_ai.worker --fake-engine: a one-block
// echo that needs no GPU, torch or model). Needs a Python 3 interpreter:
//   QS_TEST_PYTHON (else %USERPROFILE%\QianSheng-AI\env\Scripts\python.exe), and the ai\ folder:
//   QS_TEST_AI_DIR (else <source>\ai). Without them the test is skipped (exit code 77).
// Covers: sample-exact round trip and the latency the client reports; silence (never the input)
// while the worker loads; heartbeats keep an idle worker alive; a killed worker -> Error +
// silence without blocking the audio thread; a worker that reports an error; a slow worker;
// stop() leaves no worker process behind.
// Optional endurance run: QS_TEST_STRESS_SECONDS=600 repeats the normal fake-worker checks for
// 10 minutes with 10 ms callbacks, finite/bounded output, latency/drop counters and p95 call time.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include "app/ai_bridge.h"
#include "app/platform.h"
#include "support/check.h"
#include "test_paths.h"  // generated: QS_SOURCE_DIR

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <timeapi.h>

namespace {

using Clock = std::chrono::steady_clock;
constexpr int kChunk = 480;  // 10 ms "audio callbacks"

std::wstring findPython() {
    std::string p = qs::environmentVariable("QS_TEST_PYTHON");
    if (p.empty()) p = qs::joinPath(qs::environmentVariable("USERPROFILE"), "QianSheng-AI\\env\\Scripts\\python.exe");
    return qs::fileExists(p) ? qs::utf8ToWide(p) : std::wstring();
}

std::wstring findAiDir() {
    std::string d = qs::environmentVariable("QS_TEST_AI_DIR");
    if (d.empty()) d = std::string(QS_SOURCE_DIR) + "\\ai";
    return qs::fileExists(qs::joinPath(d, "qs_ai\\worker.py")) ? qs::utf8ToWide(d) : std::wstring();
}

bool waitState(qs::AiVoiceClient& c, qs::AiState want, double seconds) {
    const auto end = Clock::now() + std::chrono::duration<double>(seconds);
    while (Clock::now() < end) {
        const qs::AiStatus s = c.status();
        if (s.state == want) return true;
        if (s.state == qs::AiState::Error && want != qs::AiState::Error) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

bool processAlive(unsigned long pid) {
    if (!pid) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

bool checkPrivateIpc(const qs::AiStatus& status) {
    std::string log;
    if (!qs::readFile(qs::wideToUtf8(status.logPath), log)) { QS_INFO("IPC log read failed: %s", qs::wideToUtf8(status.logPath).c_str()); return false; }
    const size_t at = log.find("map ");
    if (at == std::string::npos) return false;
    const size_t begin = at + 4, end = log.find_first_of(" \r\n", begin);
    std::wstring base = qs::utf8ToWide(log.substr(begin, end - begin));
    if (base.size() < 4 || base.substr(base.size() - 4) != L"_map") return false;
    base.resize(base.size() - 4);

    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) { QS_INFO("IPC token open failed error=%lu", GetLastError()); return false; }
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<BYTE> tokenData(bytes);
    const bool tokenOk = bytes && GetTokenInformation(token, TokenUser, tokenData.data(), bytes, &bytes);
    CloseHandle(token);
    if (!tokenOk) { QS_INFO("IPC token query failed error=%lu", GetLastError()); return false; }
    const auto* user = reinterpret_cast<const TOKEN_USER*>(tokenData.data());

    for (int kind = 0; kind < 3; ++kind) {
        const std::wstring suffix = kind == 0 ? L"_map" : kind == 1 ? L"_request" : L"_response";
        HANDLE object = kind == 0 ? OpenFileMappingW(FILE_MAP_READ | READ_CONTROL, FALSE, (base + suffix).c_str())
                                  : OpenEventW(EVENT_ALL_ACCESS, FALSE, (base + suffix).c_str());
        if (!object) { QS_INFO("IPC open failed kind=%d error=%lu", kind, GetLastError()); return false; }
        PSECURITY_DESCRIPTOR sd = nullptr;
        PACL dacl = nullptr;
        const DWORD securityStatus = GetSecurityInfo(object, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd);
        bool ok = securityStatus == ERROR_SUCCESS;
        if (!ok) QS_INFO("IPC GetSecurityInfo failed kind=%d status=%lu", kind, securityStatus);
        if (ok) {
            ACL_SIZE_INFORMATION size{};
            SECURITY_DESCRIPTOR_CONTROL control = 0;
            DWORD revision = 0;
            ok = GetSecurityDescriptorControl(sd, &control, &revision) &&
                 GetAclInformation(dacl, &size, sizeof(size), AclSizeInformation) &&
                 (size.AceCount == 2) && (control & SE_DACL_PROTECTED);
            if (!ok) QS_INFO("IPC DACL metadata failed kind=%d control=%lu aces=%lu error=%lu", kind, control, size.AceCount, GetLastError());
        }
        for (DWORD i = 0; ok && i < 2; ++i) {
            void* raw = nullptr;
            ok = GetAce(dacl, i, &raw);
            if (!ok) break;
            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
            PSID sid = reinterpret_cast<PSID>(const_cast<DWORD*>(&ace->SidStart));
            ok = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && EqualSid(sid, user->User.Sid);
            if (!ok) {
                LPWSTR text = nullptr;
                if (ConvertSidToStringSidW(sid, &text)) {
                    QS_INFO("IPC ACE kind=%d type=%lu sid=%s", kind, ace->Header.AceType, qs::wideToUtf8(text).c_str());
                    ok = std::wstring(text) == L"S-1-5-18";
                    LocalFree(text);
                }
            }
            if (!ok) QS_INFO("IPC ACE rejected kind=%d index=%lu", kind, i);
        }
        if (sd) LocalFree(sd);
        CloseHandle(object);
        if (!ok) return false;
    }
    return true;
}

// Streams `x` through the client in real time (10 ms chunks); returns the output.
struct StreamResult {
    std::vector<float> y;
    double maxCallMs = 0.0;
};
StreamResult stream(qs::AiVoiceClient& c, const std::vector<float>& x) {
    StreamResult r;
    r.y.assign(x.size(), 0.0f);
    auto next = Clock::now();
    for (size_t off = 0; off < x.size(); off += kChunk) {
        const int n = (int)std::min<size_t>(kChunk, x.size() - off);
        const auto t0 = Clock::now();
        c.process(x.data() + off, r.y.data() + off, n);
        r.maxCallMs = std::max(r.maxCallMs, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        next += std::chrono::microseconds(10000);
        std::this_thread::sleep_until(next);
    }
    return r;
}

std::vector<float> testSignal(size_t n, unsigned seed) {
    std::vector<float> x(n);
    unsigned s = seed;
    for (size_t i = 0; i < n; ++i) {  // noise with a slow envelope: an unambiguous correlation peak
        s = s * 1664525u + 1013904223u;
        const float w = ((float)(s >> 8) / 16777216.0f) * 2.0f - 1.0f;
        x[i] = 0.3f * w * (0.6f + 0.4f * std::sin(6.2831853f * 1.3f * (float)i / 48000.0f));
    }
    return x;
}

// Delay at which y matches x exactly (the fake engine copies the bits), -1 if none.
long exactDelay(const std::vector<float>& x, const std::vector<float>& y, long maxLag) {
    for (long lag = 0; lag <= maxLag; ++lag) {
        bool ok = true;
        size_t checked = 0;
        for (size_t i = 48000; i + (size_t)lag < y.size() && i < x.size() && checked < 48000; i += 7, ++checked)
            if (y[i + (size_t)lag] != x[i]) { ok = false; break; }
        if (ok && checked > 1000) return lag;
    }
    return -1;
}

// The worker configuration the client wrote for this run (same stamp as its log file).
std::string workerConfigJson(const qs::AiStatus& status) {
    std::string path = qs::wideToUtf8(status.logPath);
    const size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) path = path.substr(0, dot) + ".json";
    std::string text;
    return qs::readFile(path, text) ? text : std::string();
}

qs::AiWorkerConfig baseConfig(const std::wstring& py, const std::wstring& aiDir, const std::wstring& logDir) {
    qs::AiWorkerConfig c;
    c.python = py;
    c.aiDir = aiDir;
    c.assetsDir = logDir;
    c.logDir = logDir;
    c.fakeEngine = true;
    c.blockMs = 100;
    return c;
}

}  // namespace

int main() {
    const std::wstring py = findPython(), aiDir = findAiDir();
    if (py.empty() || aiDir.empty()) {
        std::printf("SKIPPED: no Python (QS_TEST_PYTHON) or no ai\\qs_ai\\worker.py (QS_TEST_AI_DIR)\n");
        return 77;
    }
    timeBeginPeriod(1);
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring logDir = std::wstring(tmp) + L"qs_ai_test_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(logDir.c_str(), nullptr);
    QS_INFO("python %s, ai dir %s", qs::wideToUtf8(py).c_str(), qs::wideToUtf8(aiDir).c_str());

    // A. privacy while loading + sample-exact round trip + reported latency
    {
        qs::AiVoiceClient c;
        qs::AiWorkerConfig cfg = baseConfig(py, aiDir, logDir);
        cfg.fakeLoadMs = 1500;
        std::string err;
        const bool started = c.start(cfg, &err);
        QS_CHECK(started, "start: %s", err.c_str());
        // while it loads: the client must play silence although the input is loud
        const std::vector<float> loud = testSignal(48000, 1);
        const StreamResult r0 = stream(c, loud);
        float peak = 0.0f;
        for (float v : r0.y) peak = std::max(peak, std::fabs(v));
        const qs::AiStatus s0 = c.status();
        QS_CHECK(s0.state == qs::AiState::Loading || s0.state == qs::AiState::Starting, "still loading after 1 s (%s)", qs::aiStateName(s0.state));
        QS_CHECK(peak == 0.0f, "silence while loading, peak %.4f", peak);
        QS_CHECK(waitState(c, qs::AiState::Ready, 20.0), "ready (%s: %s)", qs::aiStateName(c.status().state), c.status().text.c_str());
        QS_CHECK(checkPrivateIpc(c.status()), "IPC DACL must be protected and allow only the current user and SYSTEM");

        const std::vector<float> x = testSignal(48000 * 6, 2);
        const StreamResult r = stream(c, x);
        const long lag = exactDelay(x, r.y, 48000);
        const qs::AiStatus s = c.status();
        const long reported = (long)c.latencySamples();
        QS_INFO("round trip: exact delay %ld samples (%.1f ms), reported %ld, blocks %llu, late %llu, dropped %llu, infer %.2f ms, max process() %.3f ms",
                lag, lag / 48.0, reported, (unsigned long long)s.blocks, (unsigned long long)s.late, (unsigned long long)s.dropped, s.inferMs, r.maxCallMs);
        QS_CHECK(lag > 0, "output is the input, bit-exact, delayed");
        QS_CHECK(std::labs(lag - reported) <= kChunk, "reported latency %ld vs measured %ld", reported, lag);
        QS_CHECK(lag <= 4800 * 2 + 2400 + 2 * kChunk, "delay %ld <= echo + block + margin", lag);
        QS_CHECK(s.late == 0 && s.dropped == 0, "no underruns/drops in steady state (late %llu, dropped %llu)", (unsigned long long)s.late,
                 (unsigned long long)s.dropped);
        QS_CHECK(r.maxCallMs < 5.0, "process() never blocks: max %.3f ms", r.maxCallMs);

        // B. idle for 4 s (> the worker's 3 s heartbeat timeout): the client keeps it alive
        std::this_thread::sleep_for(std::chrono::seconds(4));
        QS_CHECK(c.status().state == qs::AiState::Ready, "still ready after 4 s idle (%s: %s)", qs::aiStateName(c.status().state), c.status().text.c_str());

        // C. stop: no worker process left
        const unsigned long pid = c.status().workerPid;
        QS_CHECK(processAlive(pid), "worker %lu alive before stop", pid);
        const auto t0 = Clock::now();
        c.stop();
        const double stopMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        QS_CHECK(!processAlive(pid), "worker %lu gone after stop", pid);
        QS_CHECK(stopMs < 2500.0, "stop took %.0f ms", stopMs);
        QS_INFO("stop: %.0f ms", stopMs);
        float after = 0.0f;
        std::vector<float> y(kChunk);
        c.process(x.data(), y.data(), kChunk);
        for (float v : y) after = std::max(after, std::fabs(v));
        QS_CHECK(after == 0.0f, "silence after stop");
    }

    // D. the worker dies while streaming: Error, silence, the audio thread is not blocked
    {
        qs::AiVoiceClient c;
        std::string err;
        QS_CHECK(c.start(baseConfig(py, aiDir, logDir), &err), "start: %s", err.c_str());
        QS_CHECK(waitState(c, qs::AiState::Ready, 20.0), "ready");
        const std::vector<float> x = testSignal(48000 * 3, 3);
        const StreamResult primed = stream(c, std::vector<float>(x.begin(), x.begin() + 48000));
        QS_CHECK(primed.maxCallMs < 5.0, "priming process() never blocks");
        QS_CHECK(c.status().blocks > 0, "worker produced buffered output before the crash");
        QS_CHECK(c.status().inJob, "worker must be contained in a Job Object");
        const unsigned long pid = c.status().workerPid;
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        QS_CHECK(h != nullptr, "open worker");
        if (h) {
            TerminateProcess(h, 9);
            WaitForSingleObject(h, 2000);
            CloseHandle(h);
        }
        QS_CHECK(waitState(c, qs::AiState::Error, 5.0), "error state after killing the worker");
        const qs::AiStatus s = c.status();
        QS_CHECK(s.state == qs::AiState::Error, "error after the worker died (%s)", qs::aiStateName(s.state));
        QS_CHECK(s.errorCode == "worker_exited", "error code '%s' (%s)", s.errorCode.c_str(), s.text.c_str());
        std::vector<float> immediate(kChunk, 1.0f);
        c.process(x.data(), immediate.data(), kChunk);
        float immediatePeak = 0.0f;
        for (float v : immediate) immediatePeak = std::max(immediatePeak, std::fabs(v));
        QS_CHECK(immediatePeak == 0.0f, "first callback after Error must not drain cached audio, peak %.4f", immediatePeak);
        const StreamResult r = stream(c, std::vector<float>(x.begin() + 48000, x.end()));
        float tailPeak = 0.0f;
        for (float v : r.y) tailPeak = std::max(tailPeak, std::fabs(v));
        QS_CHECK(tailPeak == 0.0f, "all output silent after Error, peak %.4f", tailPeak);
        QS_CHECK(r.maxCallMs < 5.0, "process() never blocks: max %.3f ms", r.maxCallMs);
        QS_INFO("killed worker: %s", s.text.c_str());
    }

    // E. the worker reports an error (real engine, invalid setup): Error with its code, no hang
    {
        qs::AiVoiceClient c;
        qs::AiWorkerConfig cfg = baseConfig(py, aiDir, logDir);
        cfg.fakeEngine = false;
        cfg.modelPath = logDir + L"\\not_a_model.pth";
        {
            FILE* f = _wfopen(cfg.modelPath.c_str(), L"wb");
            if (f) { std::fputs("not a checkpoint", f); std::fclose(f); }
        }
        cfg.assetsDir = logDir + L"\\no_assets";
        std::string err;
        QS_CHECK(c.start(cfg, &err), "start: %s", err.c_str());
        QS_CHECK(waitState(c, qs::AiState::Error, 30.0), "error reported (%s: %s)", qs::aiStateName(c.status().state), c.status().text.c_str());
        const qs::AiStatus s = c.status();
        QS_CHECK(!s.errorCode.empty(), "error code present: '%s'", s.text.c_str());
        QS_INFO("worker error: %s", s.text.c_str());
        c.stop();
    }

    // F. a worker slower than real time: late blocks and gaps, but no hang and no blocking
    {
        qs::AiVoiceClient c;
        qs::AiWorkerConfig cfg = baseConfig(py, aiDir, logDir);
        cfg.fakeInferMs = 150;
        std::string err;
        QS_CHECK(c.start(cfg, &err), "start: %s", err.c_str());
        QS_CHECK(waitState(c, qs::AiState::Ready, 20.0), "ready");
        const StreamResult r = stream(c, testSignal(48000 * 3, 4));
        const qs::AiStatus s = c.status();
        QS_CHECK(s.state == qs::AiState::Ready, "still ready (%s)", qs::aiStateName(s.state));
        QS_CHECK(s.slow > 0 && s.late > 0, "slow %llu, late %llu", (unsigned long long)s.slow, (unsigned long long)s.late);
        QS_CHECK(r.maxCallMs < 5.0, "process() never blocks: max %.3f ms", r.maxCallMs);
        QS_INFO("slow worker: slow %llu late %llu dropped %llu latency %.0f ms", (unsigned long long)s.slow, (unsigned long long)s.late,
                (unsigned long long)s.dropped, s.latencyMs);
    }

    // G. launch problems are reported by start()
    {
        qs::AiVoiceClient c;
        qs::AiWorkerConfig cfg = baseConfig(L"C:\\nonexistent\\python.exe", aiDir, logDir);
        std::string err;
        QS_CHECK(!c.start(cfg, &err) && !err.empty(), "missing python is reported: %s", err.c_str());
        QS_CHECK(c.status().state == qs::AiState::Error, "state error");
        cfg = baseConfig(py, aiDir, logDir);
        cfg.blockMs = 105;
        QS_CHECK(!c.start(cfg, &err), "block size must be a multiple of 10 ms");
    }

    // I. the worker settles on a smaller block (fake engine): the client adopts it everywhere
    {
        qs::AiVoiceClient c;
        qs::AiWorkerConfig cfg = baseConfig(py, aiDir, logDir);
        cfg.blockMs = 100;
        cfg.fakeBlockMs = 80;
        std::string err;
        QS_CHECK(c.start(cfg, &err), "start: %s", err.c_str());
        QS_CHECK(waitState(c, qs::AiState::Ready, 20.0), "ready (%s: %s)", qs::aiStateName(c.status().state), c.status().text.c_str());
        QS_CHECK(c.status().blockMs == 80, "adopted the block the worker chose, got %d ms", c.status().blockMs);
        QS_CHECK(workerConfigJson(c.status()).find("\"fake_block_ms\": 80") != std::string::npos, "fake_block_ms reaches the worker");
        const std::vector<float> x = testSignal(48000 * 3, 8);
        const StreamResult r = stream(c, x);
        const long lag = exactDelay(x, r.y, 48000);
        const qs::AiStatus s = c.status();
        const long reported = (long)c.latencySamples();
        const long block = 80 * 48, margin = std::min(block, std::max(block / 2, 960L));  // as start() derives it
        QS_INFO("adopted block: %d ms, exact delay %ld samples (%.1f ms), reported %ld, blocks %llu, late %llu, dropped %llu, max process() %.3f ms",
                s.blockMs, lag, lag / 48.0, reported, (unsigned long long)s.blocks, (unsigned long long)s.late, (unsigned long long)s.dropped, r.maxCallMs);
        QS_CHECK(lag > 0, "output is the input, bit-exact, delayed");
        QS_CHECK(std::labs(lag - reported) <= kChunk, "reported latency %ld vs measured %ld", reported, lag);
        QS_CHECK(lag <= block * 2 + margin + 2 * kChunk, "delay %ld <= echo + block + margin", lag);
        QS_CHECK(s.state == qs::AiState::Ready, "still ready (%s: %s)", qs::aiStateName(s.state), s.text.c_str());
        QS_CHECK(s.blocks > 0, "blocks converted: %llu", (unsigned long long)s.blocks);
        QS_CHECK(s.late == 0 && s.dropped == 0, "no underruns/drops in steady state (late %llu, dropped %llu)", (unsigned long long)s.late,
                 (unsigned long long)s.dropped);
        c.stop();
    }

    // J. a fake block that is out of range or not a multiple of 10 ms never reaches the worker
    {
        static const int kBadFakeBlocks[] = {700, 255};
        for (int fakeBlockMs : kBadFakeBlocks) {
            qs::AiVoiceClient c;
            qs::AiWorkerConfig cfg = baseConfig(py, aiDir, logDir);
            cfg.blockMs = 100;
            cfg.fakeBlockMs = fakeBlockMs;
            std::string err;
            QS_CHECK(c.start(cfg, &err), "start (fake_block_ms %d): %s", fakeBlockMs, err.c_str());
            QS_CHECK(waitState(c, qs::AiState::Ready, 20.0), "ready (fake_block_ms %d): %s", fakeBlockMs, c.status().text.c_str());
            const qs::AiStatus s = c.status();
            QS_CHECK(s.blockMs == 100, "requested block kept (fake_block_ms %d), got %d ms", fakeBlockMs, s.blockMs);
            QS_CHECK(workerConfigJson(s).find("fake_block_ms") == std::string::npos, "fake_block_ms %d must not be written", fakeBlockMs);
            c.stop();
        }
    }

    // H. optional endurance run with the same non-blocking audio callback contract.
    if (const char* value = std::getenv("QS_TEST_STRESS_SECONDS")) {
        char* end = nullptr;
        const unsigned long seconds = std::strtoul(value, &end, 10);
        QS_CHECK(end && *end == '\0' && seconds >= 1 && seconds <= 600, "QS_TEST_STRESS_SECONDS must be 1..600");
        if (seconds >= 1 && seconds <= 600) {
            qs::AiVoiceClient c;
            std::string err;
            QS_CHECK(c.start(baseConfig(py, aiDir, logDir), &err), "stress start: %s", err.c_str());
            QS_CHECK(waitState(c, qs::AiState::Ready, 20.0), "stress ready");
            const std::vector<float> x = testSignal(kChunk, 7);
            std::vector<float> y(kChunk);
            std::vector<double> calls;
            calls.reserve(seconds * 100);
            double maxCallMs = 0.0, peak = 0.0;
            size_t nonZero = 0, nonFinite = 0, outOfRange = 0;
            auto next = Clock::now();
            for (unsigned long block = 0; block < seconds * 100; ++block) {
                const auto t0 = Clock::now();
                c.process(x.data(), y.data(), kChunk);
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                calls.push_back(ms);
                maxCallMs = std::max(maxCallMs, ms);
                for (float v : y) {
                    if (!std::isfinite(v)) ++nonFinite;
                    else {
                        peak = std::max(peak, std::fabs((double)v));
                        if (std::fabs(v) > 1.000001) ++outOfRange;
                        if (v != 0.0f) ++nonZero;
                    }
                }
                next += std::chrono::microseconds(10000);
                std::this_thread::sleep_until(next);
            }
            std::sort(calls.begin(), calls.end());
            const qs::AiStatus s = c.status();
            QS_INFO("stress: %lu s, blocks %llu, p95 %.3f ms, max process() %.3f ms, peak %.4f, late %llu, dropped %llu",
                    seconds, (unsigned long long)s.blocks, calls[calls.size() * 95 / 100], maxCallMs, peak,
                    (unsigned long long)s.late, (unsigned long long)s.dropped);
            QS_CHECK(s.state == qs::AiState::Ready, "stress state (%s: %s)", qs::aiStateName(s.state), s.text.c_str());
            QS_CHECK(nonFinite == 0 && outOfRange == 0, "stress output must stay finite and bounded");
            QS_CHECK(nonZero > 0 && peak > 0.01, "stress worker must produce the expected signal");
            QS_CHECK(s.late == 0 && s.dropped == 0, "steady-state stress must not underrun or drop");
            QS_CHECK(maxCallMs < 5.0, "stress process() never blocks: max %.3f ms", maxCallMs);
            const unsigned long pid = s.workerPid;
            c.stop();
            QS_CHECK(!processAlive(pid), "stress worker %lu gone after stop", pid);
        }
    }

    qs::removeDirectoryTree(qs::wideToUtf8(logDir));
    timeEndPeriod(1);
    return qsTestResult();
}

#else
int main() {
    std::printf("SKIPPED: the AI worker client is Windows-only\n");
    return 77;
}
#endif
