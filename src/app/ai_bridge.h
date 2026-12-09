// AI voice client: runs the Python RVC worker (python -m qs_ai.worker) and exchanges audio blocks
// with it through shared memory (protocol v1, docs/ai-voice-design.md section 6).
// The client side of the protocol is adapted from RVC-Project's RVCRealtimeVST WorkerClient
// (MIT License, Copyright (c) 2026 RVC-BOSS).
//
// Threads: the audio thread only calls process() (lock-free rings, never waits); a client thread
// owns the worker conversation (requests, timeouts, heartbeats); the UI calls everything else.
// Privacy: whatever goes wrong - worker loading, crashed, late - process() outputs silence, never
// the user's own voice.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include "../dsp/external_voice.h"

namespace qs {

struct AiWorkerConfig {
    std::wstring python;     // <AIRoot>\env\Scripts\python.exe
    std::wstring aiDir;      // shipped ai\ folder (qs_ai\, rvc\): the worker's working directory
    std::wstring assetsDir;  // <AIRoot>\assets
    std::wstring modelPath;  // ...\model.pth (unused with fakeEngine)
    std::wstring indexPath;  // ...\model.index, "" = no retrieval index
    std::wstring logDir;     // <AIRoot>\logs (worker-*.log and the worker's config file)
    int blockMs = 300;       // 40..500, multiple of 10
    int crossfadeMs = 50;
    int extraMs = 1000;
    bool autoBlock = false;   // the worker benchmarks and may pick a smaller block (ready text)
    // tests: one-block echo without torch, optional simulated load/inference time
    bool fakeEngine = false;
    int fakeLoadMs = 0, fakeInferMs = 0;
    int fakeBlockMs = 0;      // fake engine only: report this block as chosen (0 = not reported)
    int heartbeatS = 3;      // the worker ends itself after this long without a request
};

struct AiParams {
    float pitch = 0.0f;      // semitones
    float formant = 0.0f;    // semitones
    float indexRate = 0.3f;  // 0..1, retrieval index strength
    float rmsMix = 0.5f;     // 0..1, how much of the output loudness envelope is kept
    float gateDb = -60.0f;   // worker-side input gate (-60 = off)
    int f0Method = 0;        // 0 rmvpe, 1 fcpe, 2 pm
};

enum class AiState { Off, Starting, Loading, Ready, Error };

struct AiStatus {
    AiState state = AiState::Off;
    std::string text;         // worker status text "code: message" (UTF-8)
    std::string errorCode;    // code part of the text when state == Error
    float inferMs = 0.0f;     // last block
    float inferP95Ms = 0.0f;  // over the last 128 blocks
    float latencyMs = 0.0f;   // input -> output of the AI path (excluding the audio devices)
    float loadSeconds = 0.0f; // start -> ready
    uint64_t blocks = 0;      // blocks converted
    uint64_t late = 0;        // output underruns (silence inserted)
    uint64_t dropped = 0;     // input samples dropped (worker too slow)
    uint64_t slow = 0;        // responses that took longer than one block
    int blockMs = 0;          // the block in use (the worker's choice once it reported one)
    bool stalled = false;     // a request is unanswered for more than 2 s
    unsigned long workerPid = 0;
    bool inJob = true;
    std::wstring logPath;
};

const char* aiStateName(AiState s);

class AiVoiceClient final : public ExternalVoice {
public:
    AiVoiceClient();
    ~AiVoiceClient() override;  // stop()
    AiVoiceClient(const AiVoiceClient&) = delete;
    AiVoiceClient& operator=(const AiVoiceClient&) = delete;

    // Launches the worker and the client thread. Loading continues in the background (watch
    // status()); false + *error when the worker can not even be launched. Restarts if running.
    bool start(const AiWorkerConfig& cfg, std::string* error);
    // Asks the worker to stop, ends it after 0.5 s at the latest. Safe while the audio thread is
    // still calling process(): from now on it gets silence.
    void stop();
    bool started() const;
    void setParams(const AiParams& p);
    AiStatus status() const;

    // ExternalVoice - audio thread
    void process(const float* in, float* out, int n) noexcept override;
    int latencySamples() const noexcept override;

    struct Impl;

private:
    std::unique_ptr<Impl> d_;
};

}  // namespace qs
