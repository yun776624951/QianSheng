// Link evaluation for the chain bar (microphone -> voice -> virtual cable -> listeners).
// Platform-independent and header-only so the rules can be unit-tested off Windows.
#pragma once
#include <cstddef>
#include <string>
#include <vector>

namespace qs {

enum class LinkLevel { Ok, Warn, Unknown };

struct LinkMicState {
    bool running = false;       // the audio engine is started
    bool deviceSet = false;     // an input device is selected
    bool loopbackRisk = false;  // the input is a virtual line or a stereo mix
    bool silent = false;        // digital silence for seconds
};

struct LinkVoiceState {
    bool on = false;            // voice changing is switched on
    bool muted = false;
    bool pttWaiting = false;    // push-to-talk is armed and the key is up
};

struct LinkCableState {
    bool running = false;
    bool deviceSet = false;
    bool virtualCable = false;  // the output device is a virtual cable
};

struct LinkListenerState {
    bool known = false;         // the session list could be read
    bool endpointFound = false; // the paired capture endpoint exists
    std::vector<std::string> apps;  // programs with an active capture session on it
};

struct LinkNodeStatus {
    LinkLevel level = LinkLevel::Unknown;
    // Stable code the UI turns into text:
    //   microphone: ok | not_running | no_input | loopback | silent
    //   voice:      ok | off | muted | ptt
    //   cable:      ok | not_running | no_output | not_virtual
    //   listeners:  ok | n/a | unknown | no_endpoint | none
    const char* reason = "";
};

// Four nodes in display order: microphone, voice, cable, listeners. The first matching condition
// in each group wins; "not running" is Unknown (nothing to judge), everything else is a warning.
inline std::vector<LinkNodeStatus> evaluateLink(const LinkMicState& mic, const LinkVoiceState& voice, const LinkCableState& cable,
                                                const LinkListenerState& listeners) {
    std::vector<LinkNodeStatus> out(4);
    if (!mic.running) out[0] = {LinkLevel::Unknown, "not_running"};
    else if (!mic.deviceSet) out[0] = {LinkLevel::Warn, "no_input"};
    else if (mic.loopbackRisk) out[0] = {LinkLevel::Warn, "loopback"};
    else if (mic.silent) out[0] = {LinkLevel::Warn, "silent"};
    else out[0] = {LinkLevel::Ok, "ok"};

    if (!voice.on) out[1] = {LinkLevel::Warn, "off"};
    else if (voice.muted) out[1] = {LinkLevel::Warn, "muted"};
    else if (voice.pttWaiting) out[1] = {LinkLevel::Warn, "ptt"};
    else out[1] = {LinkLevel::Ok, "ok"};

    if (!cable.running) out[2] = {LinkLevel::Unknown, "not_running"};
    else if (!cable.deviceSet) out[2] = {LinkLevel::Warn, "no_output"};
    else if (!cable.virtualCable) out[2] = {LinkLevel::Warn, "not_virtual"};
    else out[2] = {LinkLevel::Ok, "ok"};

    if (!cable.running || !cable.deviceSet || !cable.virtualCable) out[3] = {LinkLevel::Unknown, "n/a"};
    else if (!listeners.known) out[3] = {LinkLevel::Unknown, "unknown"};
    else if (!listeners.endpointFound) out[3] = {LinkLevel::Warn, "no_endpoint"};
    else if (listeners.apps.empty()) out[3] = {LinkLevel::Warn, "none"};
    else out[3] = {LinkLevel::Ok, "ok"};
    return out;
}

// The capture endpoint that receives what a playback endpoint plays, "" for an empty name.
// The first whole word "Input" becomes "Output" ("CABLE Input (VB-Audio Virtual Cable)" ->
// "CABLE Output (VB-Audio Virtual Cable)"), else the first whole word "In" becomes "Out"
// ("CABLE In 16ch" -> "CABLE Out 16ch"); a name without either token names both sides
// (Virtual Audio Cable's "Line 1"). The case pattern of the word is kept.
inline std::string pairedCaptureName(const std::string& playbackName) {
    if (playbackName.empty()) return std::string();
    auto isWordChar = [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; };
    struct Rule { const char* from; const char* to; };
    static const Rule kRules[] = {{"input", "output"}, {"in", "out"}};
    for (const Rule& rule : kRules) {
        const std::string from = rule.from, to = rule.to;
        for (size_t i = 0; i + from.size() <= playbackName.size(); ++i) {
            bool match = true;
            for (size_t k = 0; k < from.size() && match; ++k) match = lower(playbackName[i + k]) == from[k];
            if (!match) continue;
            if (i > 0 && isWordChar(playbackName[i - 1])) continue;
            if (i + from.size() < playbackName.size() && isWordChar(playbackName[i + from.size()])) continue;
            bool allUpper = true;
            for (char c : playbackName.substr(i, from.size()))
                if (c >= 'a' && c <= 'z') allUpper = false;
            const bool firstUpper = playbackName[i] >= 'A' && playbackName[i] <= 'Z';
            // The replacement is one character longer than "Input": rebuild instead of overwriting.
            std::string word = to;
            for (size_t k = 0; k < word.size(); ++k)
                if (allUpper || (k == 0 && firstUpper)) word[k] = (char)(word[k] - 'a' + 'A');
            return playbackName.substr(0, i) + word + playbackName.substr(i + from.size());
        }
    }
    return playbackName;
}

}  // namespace qs
