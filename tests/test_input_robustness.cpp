// QS-101 / QS-102: settings and preset files are untrusted input. Nothing in them may crash the
// app (1.0.1: wrong JSON types threw past main) or poison the audio (1.0.1: 21 of 708 extreme
// values left the output permanently NaN).
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>
#include "app/config.h"
#include "app/platform.h"
#include "dsp/presets.h"
#include "support/check.h"
#include "support/signals.h"

using namespace qstest;

namespace {

bool sameParams(const qs::VoiceParams& a, const qs::VoiceParams& b) {
    bool eq = true;
#define QS_SAME(type, name, def, lo, hi) \
    if (!(a.name == b.name)) eq = false;
    QS_VOICE_PARAMS(QS_SAME)
#undef QS_SAME
    return eq;
}

bool allFinite(const std::vector<float>& v) {
    for (float s : v)
        if (!std::isfinite(s)) return false;
    return true;
}

void testPresetsSurviveSanitize() {
    for (const qs::Preset& p : qs::builtinPresets()) {
        qs::VoiceParams s = p.params;
        qs::sanitize(s);
        QS_CHECK(sameParams(s, p.params), "built-in preset %s is changed by sanitize()", p.id.c_str());
    }
    qs::VoiceParams d;
    qs::VoiceParams s = d;
    qs::sanitize(s);
    QS_CHECK(sameParams(s, d), "defaults are changed by sanitize()");
}

void testExtremeParameters() {
    const Signal voice = makeVoice(120.0f, 1.0, 7);
    const qs::VoiceParams base = qs::findBuiltinPreset("m2f_natural")->params;
    const double inf = std::numeric_limits<double>::infinity();
    const double vals[] = {-1e30, -1e6, -1e4, -100.0, -1.0, 0.0, 1e-6, 1.0, 100.0, 1e4, 1e6, 1e30, inf, -inf, std::nan("")};
    int nParams = 0;
    {
        qs::VoiceParams probe;
        qs::forEachParam(probe, [&](const char*, auto&) { ++nParams; });
    }
    qs::VoiceEngine eng;
    eng.setParams(base);
    eng.prepare(480, false, true);
    eng.setUserF0(124.0f);
    std::vector<float> out(voice.x.size());
    int runs = 0, bad = 0;
    for (int idx = 0; idx < nParams; ++idx)
        for (double v : vals) {
            qs::VoiceParams p = base;
            std::string pname;
            bool applicable = true;
            int k = 0;
            qs::forEachParam(p, [&](const char* name, auto& m) {
                if (k++ != idx) return;
                pname = name;
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, bool>) m = v != 0.0;
                else if constexpr (std::is_same_v<T, int>) {
                    if (!std::isfinite(v)) applicable = false;
                    else m = (int)std::max(-1e9, std::min(1e9, v));
                } else m = std::isfinite(v) ? (float)std::max(-3.0e38, std::min(3.0e38, v)) : (float)v;  // inf/NaN injected as-is
            });
            if (!applicable) continue;
            for (int path = 0; path < 2; ++path) {  // setParams alone, and setParams + reset (as after a device restart)
                ++runs;
                eng.setParams(p);
                if (path) eng.reset();
                for (size_t i = 0; i + 480 <= voice.x.size(); i += 480) eng.process(&voice.x[i], &out[i], 480);
                const bool okExtreme = allFinite(out);
                eng.setParams(base);
                for (size_t i = 0; i + 480 <= voice.x.size(); i += 480) eng.process(&voice.x[i], &out[i], 480);
                const bool okAfter = allFinite(out);
                if (!okExtreme || !okAfter) {
                    ++bad;
                    QS_CHECK(false, "%s=%g (path %d): finite with value %d, finite after restoring %d", pname.c_str(), v, path, okExtreme, okAfter);
                }
            }
        }
    QS_INFO("extreme parameters: %d runs, %d with non-finite output", runs, bad);
}

void testNaNGuard() {
    // Even if something upstream produced a NaN, the chain must recover within one chunk.
    const Signal voice = makeVoice(120.0f, 1.0, 9);
    qs::VoiceEngine eng;
    eng.setParams(qs::findBuiltinPreset("robot")->params);
    eng.prepare(480, false, false);
    std::vector<float> in(voice.x), out(in.size());
    in[1000] = std::nanf("");
    for (size_t i = 0; i + 480 <= in.size(); i += 480) eng.process(&in[i], &out[i], 480);
    bool tailFinite = true;
    for (size_t i = 4800; i < out.size(); ++i)
        if (!std::isfinite(out[i])) tailFinite = false;
    QS_CHECK(allFinite(out), "a NaN sample in the input produced non-finite output");
    QS_CHECK(tailFinite, "output did not recover after a NaN input sample");
}

void testPresetJson() {
    const char* samples[] = {R"({"params":{}, "name": 5})", R"({"params":{}, "id": 7})", R"({"params":{"pitch":"high"}})", R"({"params":[]})",
                             R"([1,2,3])", R"("text")", R"(null)", R"({"params":{"crushDown": 1e300, "eqLowDb": -1e300, "autotuneKey": 1e300}})",
                             R"({"params":{"pitch": 1e999}})", R"({)", "", R"({"params":{"pitch":12}, "name":"ok"})"};
    for (const char* t : samples) {
        qs::Preset p;
        try {
            const bool ok = qs::presetFromJson(t, p);
            if (ok) {
                qs::VoiceParams s = p.params;
                qs::sanitize(s);
                QS_CHECK(sameParams(s, p.params), "imported preset %s was not sanitized", t);
            }
        } catch (const std::exception& e) {
            QS_CHECK(false, "presetFromJson threw for %s: %s", t, e.what());
        }
    }
    qs::Preset ok;
    QS_CHECK(qs::presetFromJson(R"({"params":{"pitch":12}, "name":"ok"})", ok) && ok.params.pitch == 12.0f, "valid preset rejected");
}

std::string readText(const std::string& path) {
    std::string t;
    qs::readFile(path, t);
    return t;
}

void removeSettingsFiles(const std::string& path) {
    qs::removeFile(path);
    qs::removeFile(path + ".bak");
    qs::removeFile(path + ".tmp");
}

void testSettingsFiles() {
    std::string temp = qs::environmentVariable("TEMP");
    if (temp.empty()) temp = qs::environmentVariable("TMP");
    if (temp.empty()) temp = ".";
    const std::string dir = qs::joinPath(temp, "qs_config_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    QS_CHECK(qs::makeDirectory(dir), "create isolated settings test directory");
    const std::string path = qs::joinPath(dir, "QianSheng.json");
    removeSettingsFiles(path);
    const char* wrongTypes[] = {R"({"language": 1})", R"({"audio": 5})", R"({"hotkeys":[{"vk":"A","mods":0}]})", R"({"sounds":[{"volume":"loud"}]})",
                                R"({"calibration": {"f0": "x"}})", R"({"windowW": 1e300})", R"({"favorites":[1,2]})", R"({"params": {"eqLowDb": 1e30}})",
                                R"({"userPresets": [{"id": 7, "params": {}}, {"name": "dup", "params": {}}, {"name": "dup", "params": {}}]})"};
    for (const char* t : wrongTypes) {
        removeSettingsFiles(path);
        qs::writeFileAtomic(path, t);
        qs::AppSettings s;
        try {
            qs::loadSettings(s, path);
            QS_CHECK(s.loadStatus == qs::ConfigLoadStatus::Ok, "%s: status %d, expected Ok (wrong types are not corruption)", t, (int)s.loadStatus);
            QS_CHECK(s.windowW >= 0 && s.windowW <= 20000, "%s: windowW %d", t, s.windowW);
            for (size_t i = 0; i < s.userPresets.size(); ++i)
                for (size_t j = i + 1; j < s.userPresets.size(); ++j)
                    QS_CHECK(s.userPresets[i].id != s.userPresets[j].id, "duplicate preset id %s after load", s.userPresets[i].id.c_str());
        } catch (const std::exception& e) {
            QS_CHECK(false, "loadSettings threw for %s: %s", t, e.what());
        }
    }

    // garbage, no backup -> defaults + quarantine
    removeSettingsFiles(path);
    qs::writeFileAtomic(path, "{ this is not json");
    {
        qs::AppSettings s;
        qs::loadSettings(s, path);
        QS_CHECK(s.loadStatus == qs::ConfigLoadStatus::ResetCorrupt, "garbage: status %d", (int)s.loadStatus);
        QS_CHECK(!s.quarantinedPath.empty() && qs::fileExists(s.quarantinedPath), "garbage file was not kept aside");
        QS_CHECK(!qs::fileExists(path), "garbage file is still in place");
        if (!s.quarantinedPath.empty()) qs::removeFile(s.quarantinedPath);
    }

    // garbage + a good backup -> restored
    removeSettingsFiles(path);
    qs::writeFileAtomic(path + ".bak", R"({"language": "en", "windowW": 1234})");
    qs::writeFileAtomic(path, "\x01\x02 garbage");
    {
        qs::AppSettings s;
        qs::loadSettings(s, path);
        QS_CHECK(s.loadStatus == qs::ConfigLoadStatus::RestoredFromBackup, "backup: status %d", (int)s.loadStatus);
        QS_CHECK(s.language == "en" && s.windowW == 1234, "backup values not used (%s, %d)", s.language.c_str(), s.windowW);
        if (!s.quarantinedPath.empty()) qs::removeFile(s.quarantinedPath);
    }

    // unknown keys survive a save, and the previous file becomes the backup
    removeSettingsFiles(path);
    qs::writeFileAtomic(path, R"({"futureKey": {"x": 123}, "audio": {"futureAudio": true},
                                  "ai": {"futureAi": 7}, "sounds": [{"futureSlot": "keep"}], "language": "en"})");
    {
        qs::AppSettings s;
        qs::loadSettings(s, path);
        s.windowW = 999;
        QS_CHECK(qs::saveSettings(s, path), "save failed");
        const std::string text = readText(path);
        QS_CHECK(text.find("futureKey") != std::string::npos, "unknown key was dropped by saveSettings");
        QS_CHECK(text.find("futureAudio") != std::string::npos && text.find("futureAi") != std::string::npos &&
                     text.find("futureSlot") != std::string::npos,
                 "unknown nested fields were dropped by saveSettings: %s", text.c_str());
        QS_CHECK(text.find("999") != std::string::npos, "new value missing");
        QS_CHECK(readText(path + ".bak").find("futureKey") != std::string::npos, "previous file was not kept as .bak");
    }
    // A directory at the settings path simulates a destination that cannot be replaced.
    removeSettingsFiles(path);
    QS_CHECK(qs::makeDirectory(path), "create unwritable settings destination");
    {
        qs::AppSettings s;
        QS_CHECK(!qs::saveSettings(s, path), "save must fail when the destination is a directory");
        QS_CHECK(qs::removeDirectoryTree(path), "remove settings destination directory");
    }

    // An older build must not downgrade a newer file and discard its meaning, including versions
    // outside the old parser's clamp range.
    const char* futureVersions[] = {
        R"({"version": 999, "futureKey": {"x": 123}})",
        R"({"version": 1000001, "futureKey": {"x": 123}})",
        R"({"version": 1e300, "futureKey": {"x": 123}})",
    };
    for (const char* text : futureVersions) {
        removeSettingsFiles(path);
        QS_CHECK(qs::writeFileAtomic(path, text), "write future settings fixture");
        qs::AppSettings s;
        QS_CHECK(qs::loadSettings(s, path) && s.configVersion > qs::kConfigVersion,
                 "future settings version was not loaded read-only: %s", text);
        QS_CHECK(!qs::saveSettings(s, path), "older build must refuse to overwrite a newer settings version: %s", text);
        QS_CHECK(readText(path) == text, "newer settings file was changed: %s", readText(path).c_str());
    }
    const char* unreadable = R"({"version": 999, "futureKey":)";
    removeSettingsFiles(path);
    QS_CHECK(qs::writeFileAtomic(path, unreadable), "write unparseable settings fixture");
    {
        qs::AppSettings s;
        QS_CHECK(!qs::saveSettings(s, path), "save must fail closed when an existing settings file cannot be parsed");
        QS_CHECK(readText(path) == unreadable, "unparseable settings file was overwritten");
    }
    removeSettingsFiles(path);
    QS_CHECK(qs::writeFileAtomic(path, unreadable), "write recoverable settings fixture");
    {
        qs::AppSettings s;
        QS_CHECK(!qs::loadSettings(s, path) && s.loadStatus == qs::ConfigLoadStatus::ResetCorrupt,
                 "corrupt settings did not reset to defaults");
        QS_CHECK(!s.quarantinedPath.empty() && readText(s.quarantinedPath) == unreadable,
                 "corrupt settings were not preserved for inspection");
        QS_CHECK(qs::saveSettings(s, path), "save after corrupt recovery should create a valid settings file");
        QS_CHECK(readText(s.quarantinedPath) == unreadable, "save after recovery modified the quarantined file");
    }
    removeSettingsFiles(path);
    QS_CHECK(qs::removeDirectoryTree(dir), "remove isolated settings test directory");
}

void testUniqueIds() {
    std::vector<qs::Preset> ups(2);
    ups[0].id = "user:a";
    ups[1].id = "user:a_2";
    QS_CHECK(qs::makeUniquePresetId(ups, "user:a") == "user:a_3", "expected user:a_3, got %s", qs::makeUniquePresetId(ups, "user:a").c_str());
    QS_CHECK(qs::makeUniquePresetId(ups, "user:b") == "user:b", "free id changed");
    QS_CHECK(qs::makeUniquePresetId(ups, "m2f_natural") == "m2f_natural_2", "built-in id not avoided");
}

void testDenoiseNaNRecovery() {
    qs::VoiceEngine e;
    e.prepare(480, false, true);
    qs::VoiceParams p = qstest::neutralParams();
    p.denoise = true;
    p.denoiseMix = 1.0f;
    e.setParams(p);

    std::vector<float> bad(480, 0.0f), out(480, 0.0f);
    bad[10] = std::numeric_limits<float>::quiet_NaN();
    bad[20] = std::numeric_limits<float>::infinity();
    e.process(bad.data(), out.data(), 480);
    for (float v : out) QS_CHECK(std::isfinite(v), "non-finite output with denoise=true on NaN input");

    // Subsequent clean voiced signal must recover (RNNoise must not be permanently poisoned).
    const qstest::Signal sig = qstest::makeVoice(140.0f, 1.5, 9);
    float peak = 0.0f;
    for (size_t off = 0; off + 480 <= sig.x.size(); off += 480) {
        e.process(&sig.x[off], out.data(), 480);
        for (float v : out) {
            QS_CHECK(std::isfinite(v), "non-finite output during denoise recovery");
            peak = std::max(peak, std::fabs(v));
        }
    }
    QS_CHECK(peak > 0.02f, "denoiser stayed silenced after NaN input (peak %.5f)", peak);
}

void testSaveLockCrossThreadRelease() {
    std::string temp = qs::environmentVariable("TEMP");
    if (temp.empty()) temp = qs::environmentVariable("TMP");
    if (temp.empty()) temp = ".";
    const std::string dir = qs::joinPath(temp, "qs_savelock_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    QS_CHECK(qs::makeDirectory(dir), "create save-lock test directory");
    const std::string path = qs::joinPath(dir, "QianSheng.json");
    qs::AppSettings s;
    bool ok1 = false, ok2 = false;
    std::thread th1([&] { ok1 = qs::saveSettings(s, path); });
    th1.join();
    // Keep th2 alive briefly after saving; without ReleaseMutex the next thread stalls 5 s.
    std::atomic<bool> doneSave{false};
    std::atomic<bool> allowExit{false};
    std::thread th2([&] {
        ok2 = qs::saveSettings(s, path);
        doneSave.store(true);
        while (!allowExit.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    });
    while (!doneSave.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto tBefore3 = std::chrono::steady_clock::now();
    const bool ok3 = qs::saveSettings(s, path);
    const double waitMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tBefore3).count();
    allowExit.store(true);
    th2.join();
    QS_CHECK(ok1 && ok2 && ok3, "cross-thread saveSettings failed (%d/%d/%d)", (int)ok1, (int)ok2, (int)ok3);
    QS_CHECK(waitMs < 1500.0, "saveSettings stalled %.1f ms (mutex leak?)", waitMs);
    removeSettingsFiles(path);
    QS_CHECK(qs::removeDirectoryTree(dir), "remove save-lock test directory");
}

}  // namespace

int main() {
    testPresetsSurviveSanitize();
    testExtremeParameters();
    testNaNGuard();
    testDenoiseNaNRecovery();
    testPresetJson();
    testSettingsFiles();
    testSaveLockCrossThreadRelease();
    testUniqueIds();
    return qsTestResult();
}
