// Table-driven rules of the chain bar (microphone -> voice -> virtual cable -> listeners): every
// reason code of every node, the priority inside a node, and the playback -> capture endpoint name
// pairing. link_status.h is platform-independent, so this needs no audio device.
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>
#include "app/link_status.h"
#include "support/check.h"

using namespace qstest;

namespace {

enum Node { kMic = 0, kVoice = 1, kCable = 2, kListeners = 3, kNodes = 4 };

const char* levelName(qs::LinkLevel level) {
    switch (level) {
        case qs::LinkLevel::Ok: return "Ok";
        case qs::LinkLevel::Warn: return "Warn";
        case qs::LinkLevel::Unknown: return "Unknown";
    }
    return "?";
}

// One row = one input combination and the four nodes it must produce, in display order.
struct LinkCase {
    const char* name;
    qs::LinkMicState mic;
    qs::LinkVoiceState voice;
    qs::LinkCableState cable;
    // Listeners are scalars here: a row cannot carry a vector without drowning the table.
    bool known;
    bool endpointFound;
    const char* app;  // one program capturing on the cable, "" = nobody
    qs::LinkNodeStatus expect[kNodes];
};

// The nodes a row does not talk about stay healthy, so a row reads as "this one fault".
const qs::LinkMicState kMicOk{true, true, false, false};
const qs::LinkVoiceState kVoiceOk{true, false, false};
const qs::LinkCableState kCableOk{true, true, true};

const LinkCase kLinkCases[] = {
    // Whole chain healthy.
    {"all green", kMicOk, kVoiceOk, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},

    // Microphone: not_running > no_input > loopback > silent > ok.
    {"mic not running", {false, false, false, false}, kVoiceOk, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Unknown, "not_running"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},
    {"mic not running beats no input, loopback and silence", {false, false, true, true}, kVoiceOk, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Unknown, "not_running"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},
    {"mic no input beats loopback and silence", {true, false, true, true}, kVoiceOk, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Warn, "no_input"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},
    {"mic loopback beats silence", {true, true, true, true}, kVoiceOk, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Warn, "loopback"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},
    {"mic silent", {true, true, false, true}, kVoiceOk, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Warn, "silent"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},

    // Voice: off > muted > ptt > ok.
    {"voice off", kMicOk, {false, false, false}, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "off"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},
    {"voice off beats muted and ptt", kMicOk, {false, true, true}, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "off"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},
    {"voice muted beats ptt", kMicOk, {true, true, true}, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "muted"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},
    {"voice ptt", kMicOk, {true, false, true}, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "ptt"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},

    // Cable: not_running > no_output > not_virtual > ok. Listeners stay healthy in every cable row,
    // so "n/a" is proven to win over a listener verdict that would otherwise be "ok".
    {"cable not running", kMicOk, kVoiceOk, {false, false, false}, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Unknown, "not_running"}, {qs::LinkLevel::Unknown, "n/a"}}},
    {"cable not running beats no output and not virtual", kMicOk, kVoiceOk, {false, true, true}, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Unknown, "not_running"}, {qs::LinkLevel::Unknown, "n/a"}}},
    {"cable no output beats not virtual", kMicOk, kVoiceOk, {true, false, false}, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "no_output"}, {qs::LinkLevel::Unknown, "n/a"}}},
    {"cable not virtual (listeners n/a)", kMicOk, kVoiceOk, {true, true, false}, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "not_virtual"}, {qs::LinkLevel::Unknown, "n/a"}}},

    // Listeners: n/a > unknown > no_endpoint > none > ok.
    {"listeners unknown", kMicOk, kVoiceOk, kCableOk, false, false, "",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Unknown, "unknown"}}},
    {"listeners unknown beats endpoint and apps", kMicOk, kVoiceOk, kCableOk, false, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Unknown, "unknown"}}},
    {"listeners no endpoint", kMicOk, kVoiceOk, kCableOk, true, false, "",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "no_endpoint"}}},
    {"listeners no endpoint beats none", kMicOk, kVoiceOk, kCableOk, true, false, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "no_endpoint"}}},
    {"listeners none", kMicOk, kVoiceOk, kCableOk, true, true, "",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Warn, "none"}}},
    {"listeners ok", kMicOk, kVoiceOk, kCableOk, true, true, "QQ",
     {{qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}, {qs::LinkLevel::Ok, "ok"}}},

    // Nothing started: mic and cable are Unknown (nothing to judge), voice still warns, and the
    // listener verdict is n/a even though the session list is complete.
    {"nothing running", {false, false, false, false}, {false, false, false}, {false, false, false}, true, true, "QQ",
     {{qs::LinkLevel::Unknown, "not_running"}, {qs::LinkLevel::Warn, "off"}, {qs::LinkLevel::Unknown, "not_running"}, {qs::LinkLevel::Unknown, "n/a"}}},
};

// A typo in a reason code would show the wrong text in the UI with no other symptom, so every node
// must answer with one of its documented codes.
const char* const kMicCodes[] = {"ok", "not_running", "no_input", "loopback", "silent"};
const char* const kVoiceCodes[] = {"ok", "off", "muted", "ptt"};
const char* const kCableCodes[] = {"ok", "not_running", "no_output", "not_virtual"};
const char* const kListenerCodes[] = {"ok", "n/a", "unknown", "no_endpoint", "none"};

struct CodeSet {
    const char* const* codes;
    size_t count;
};

const CodeSet kCodeSets[kNodes] = {
    {kMicCodes, sizeof(kMicCodes) / sizeof(kMicCodes[0])},
    {kVoiceCodes, sizeof(kVoiceCodes) / sizeof(kVoiceCodes[0])},
    {kCableCodes, sizeof(kCableCodes) / sizeof(kCableCodes[0])},
    {kListenerCodes, sizeof(kListenerCodes) / sizeof(kListenerCodes[0])},
};

bool inCodeSet(const CodeSet& set, const char* code) {
    for (size_t i = 0; i < set.count; ++i)
        if (std::strcmp(set.codes[i], code) == 0) return true;
    return false;
}

void checkLinkCase(const LinkCase& c) {
    qs::LinkListenerState listeners;
    listeners.known = c.known;
    listeners.endpointFound = c.endpointFound;
    if (c.app[0] != '\0') listeners.apps.push_back(c.app);
    const std::vector<qs::LinkNodeStatus> nodes = qs::evaluateLink(c.mic, c.voice, c.cable, listeners);
    QS_CHECK(nodes.size() == (size_t)kNodes, "%s: %zu nodes, expected %d", c.name, nodes.size(), (int)kNodes);
    if (nodes.size() != (size_t)kNodes) return;
    for (int i = 0; i < kNodes; ++i) {
        const qs::LinkNodeStatus& got = nodes[(size_t)i];
        QS_CHECK(got.reason != nullptr, "%s: node %d has a null reason", c.name, i);
        if (got.reason == nullptr) continue;
        QS_CHECK(inCodeSet(kCodeSets[i], got.reason), "%s: node %d reason \"%s\" is not a documented code", c.name, i, got.reason);
        QS_CHECK(std::strcmp(got.reason, c.expect[i].reason) == 0, "%s: node %d reason \"%s\", expected \"%s\"",
                 c.name, i, got.reason, c.expect[i].reason);
        QS_CHECK(got.level == c.expect[i].level, "%s: node %d level %s, expected %s", c.name, i, levelName(got.level),
                 levelName(c.expect[i].level));
    }
}

struct NameCase {
    const char* playback;
    const char* capture;
};

const NameCase kNameCases[] = {
    // VB-Audio and Voicemeeter name the two sides of the pair by one word.
    {"CABLE Input (VB-Audio Virtual Cable)", "CABLE Output (VB-Audio Virtual Cable)"},
    {"CABLE In 16ch (VB-Audio Virtual Cable)", "CABLE Out 16ch (VB-Audio Virtual Cable)"},
    {"Voicemeeter Input", "Voicemeeter Output"},
    // Virtual Audio Cable names both sides the same, so there is nothing to swap.
    {"Line 1 (Virtual Audio Cable)", "Line 1 (Virtual Audio Cable)"},
    // The case pattern of the word is kept.
    {"INPUT", "OUTPUT"},
    {"cable input", "cable output"},
    // "Input"/"In" must be a whole word: glued to letters or digits it is part of a name.
    {"InputDevice", "InputDevice"},
    {"Intel Input", "Intel Output"},
    {"In2", "In2"},
    {"xIn", "xIn"},
    {"", ""},
    // Only the first whole word is swapped, and "Input" wins over an earlier "In".
    {"In Input", "In Output"},
    {"In In", "Out In"},
};

}  // namespace

int main() {
    for (const LinkCase& c : kLinkCases) checkLinkCase(c);
    QS_INFO("link cases: %zu", sizeof(kLinkCases) / sizeof(kLinkCases[0]));

    for (const NameCase& n : kNameCases) {
        const std::string got = qs::pairedCaptureName(n.playback);
        QS_CHECK(got == n.capture, "pairedCaptureName(\"%s\") is \"%s\", expected \"%s\"", n.playback, got.c_str(), n.capture);
    }
    QS_INFO("name cases: %zu", sizeof(kNameCases) / sizeof(kNameCases[0]));

    // Two programs on the cable are still a healthy chain: the node only asks whether anyone listens.
    {
        qs::LinkListenerState two;
        two.known = true;
        two.endpointFound = true;
        two.apps = {"QQ", "OBS"};
        const std::vector<qs::LinkNodeStatus> nodes = qs::evaluateLink(kMicOk, kVoiceOk, kCableOk, two);
        QS_CHECK(nodes.size() == (size_t)kNodes, "%zu nodes, expected %d", nodes.size(), (int)kNodes);
        if (nodes.size() == (size_t)kNodes) {
            QS_CHECK(nodes[kListeners].level == qs::LinkLevel::Ok, "two listeners gave level %s", levelName(nodes[kListeners].level));
            QS_CHECK(std::strcmp(nodes[kListeners].reason, "ok") == 0, "two listeners gave reason \"%s\"", nodes[kListeners].reason);
        }
    }
    return qsTestResult();
}
