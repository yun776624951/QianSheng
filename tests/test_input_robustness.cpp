// QS-101 / QS-102: settings and preset files are untrusted input. Nothing in them may crash the
// app (1.0.1: wrong JSON types threw past main) or poison the audio (1.0.1: 21 of 708 extreme
// values left the output permanently NaN).
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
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

void removeSettingsFiles() {
    const std::string path = qs::settingsPath();
    std::remove(path.c_str());
    std::remove((path + ".bak").c_str());
    std::remove((path + ".tmp").c_str());
}

void testSettingsFiles() {
    const std::string path = qs::settingsPath();
    removeSettingsFiles();
    const char* wrongTypes[] = {R"({"language": 1})", R"({"audio": 5})", R"({"hotkeys":[{"vk":"A","mods":0}]})", R"({"sounds":[{"volume":"loud"}]})",
                                R"({"calibration": {"f0": "x"}})", R"({"windowW": 1e300})", R"({"favorites":[1,2]})", R"({"params": {"eqLowDb": 1e30}})",
                                R"({"userPresets": [{"id": 7, "params": {}}, {"name": "dup", "params": {}}, {"name": "dup", "params": {}}]})"};
    for (const char* t : wrongTypes) {
        removeSettingsFiles();
        qs::writeFileAtomic(path, t);
        qs::AppSettings s;
        try {
            qs::loadSettings(s);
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
    removeSettingsFiles();
    qs::writeFileAtomic(path, "{ this is not json");
    {
        qs::AppSettings s;
        qs::loadSettings(s);
        QS_CHECK(s.loadStatus == qs::ConfigLoadStatus::ResetCorrupt, "garbage: status %d", (int)s.loadStatus);
        QS_CHECK(!s.quarantinedPath.empty() && qs::fileExists(s.quarantinedPath), "garbage file was not kept aside");
        QS_CHECK(!qs::fileExists(path), "garbage file is still in place");
        if (!s.quarantinedPath.empty()) std::remove(s.quarantinedPath.c_str());
    }

    // garbage + a good backup -> restored
    removeSettingsFiles();
    qs::writeFileAtomic(path + ".bak", R"({"language": "en", "windowW": 1234})");
    qs::writeFileAtomic(path, "\x01\x02 garbage");
    {
        qs::AppSettings s;
        qs::loadSettings(s);
        QS_CHECK(s.loadStatus == qs::ConfigLoadStatus::RestoredFromBackup, "backup: status %d", (int)s.loadStatus);
        QS_CHECK(s.language == "en" && s.windowW == 1234, "backup values not used (%s, %d)", s.language.c_str(), s.windowW);
        if (!s.quarantinedPath.empty()) std::remove(s.quarantinedPath.c_str());
    }

    // unknown keys survive a save, and the previous file becomes the backup
    removeSettingsFiles();
    qs::writeFileAtomic(path, R"({"futureKey": {"x": 123}, "language": "en"})");
    {
        qs::AppSettings s;
        qs::loadSettings(s);
        s.windowW = 999;
        QS_CHECK(qs::saveSettings(s), "save failed");
        const std::string text = readText(path);
        QS_CHECK(text.find("futureKey") != std::string::npos, "unknown key was dropped by saveSettings");
        QS_CHECK(text.find("999") != std::string::npos, "new value missing");
        QS_CHECK(readText(path + ".bak").find("futureKey") != std::string::npos, "previous file was not kept as .bak");
    }
    removeSettingsFiles();
}

void testUniqueIds() {
    std::vector<qs::Preset> ups(2);
    ups[0].id = "user:a";
    ups[1].id = "user:a_2";
    QS_CHECK(qs::makeUniquePresetId(ups, "user:a") == "user:a_3", "expected user:a_3, got %s", qs::makeUniquePresetId(ups, "user:a").c_str());
    QS_CHECK(qs::makeUniquePresetId(ups, "user:b") == "user:b", "free id changed");
    QS_CHECK(qs::makeUniquePresetId(ups, "m2f_natural") == "m2f_natural_2", "built-in id not avoided");
}

}  // namespace

int main() {
    testPresetsSurviveSanitize();
    testExtremeParameters();
    testNaNGuard();
    testPresetJson();
    testSettingsFiles();
    testUniqueIds();
    return qsTestResult();
}
