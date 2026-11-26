#include "diagnostics.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include "platform.h"

namespace qs {

namespace {

void put16(std::string& s, unsigned v) { s.push_back((char)(v & 0xff)); s.push_back((char)((v >> 8) & 0xff)); }
void put32(std::string& s, unsigned v) { put16(s, v & 0xffff); put16(s, (v >> 16) & 0xffff); }

std::string wav16(const std::vector<float>& x, int channels = 1) {
    std::string s;
    const unsigned bytes = (unsigned)x.size() * 2u;
    s.reserve(44 + bytes);
    s += "RIFF";
    put32(s, 36 + bytes);
    s += "WAVEfmt ";
    put32(s, 16);
    put16(s, 1);  // PCM
    put16(s, (unsigned)channels);
    put32(s, 48000);
    put32(s, 48000u * 2u * (unsigned)channels);
    put16(s, (unsigned)(2 * channels));
    put16(s, 16);
    s += "data";
    put32(s, bytes);
    for (float v : x) {
        const int q = (int)std::lround(std::max(-1.0f, std::min(1.0f, v)) * 32767.0f);
        put16(s, (unsigned)(q & 0xffff));
    }
    return s;
}

float median(std::vector<float> v) {
    if (v.empty()) return 0.0f;
    std::nth_element(v.begin(), v.begin() + (long)(v.size() / 2), v.end());
    return v[v.size() / 2];
}

}  // namespace

DiagSummary saveDiagnostics(const DiagCapture& cap, const std::string& baseDir, const std::string& headerText, bool zh) {
    DiagSummary r;
    r.seconds = (float)cap.out.size() / 48000.0f;
    const size_t nf = cap.frames.size();
    std::vector<float> peaks, inF0, outF0;
    size_t talking = 0, voiced = 0;
    for (const DiagFrame& f : cap.frames) {
        if (!f.gate) continue;
        ++talking;
        peaks.push_back(f.inDb);
        if (f.voiced && f.inF0 > 0.0f) {
            ++voiced;
            inF0.push_back(f.inF0);
            if (f.outF0 > 0.0f) outF0.push_back(f.outF0);
        }
    }
    r.speechShare = nf ? (float)talking / (float)nf : 0.0f;
    r.speechPeakDb = peaks.empty() ? -120.0f : median(peaks);
    r.voicedShare = talking ? (float)voiced / (float)talking : 0.0f;
    if (inF0.size() >= 20) {
        CalibrationResult a = robustPitchStats(inF0);
        r.inF0 = a.valid ? a.medianF0 : 0.0f;
    }
    if (outF0.size() >= 20) {
        CalibrationResult b = robustPitchStats(outF0);
        r.outF0 = b.valid ? b.medianF0 : 0.0f;
    }
    if (r.inF0 > 0.0f && r.outF0 > 0.0f) r.shiftSt = 12.0f * std::log2(r.outF0 / r.inF0);
    r.ok = true;

    // ---- human summary
    char b[512];
    std::string t;
    std::snprintf(b, sizeof b, zh ? "录了 %.1f 秒，其中说话约占 %.0f%%。\n" : "Recorded %.1f s; talking about %.0f%% of it.\n", r.seconds,
                  r.speechShare * 100.0f);
    t += b;
    if (cap.deviceChannels > 1) {
        std::snprintf(b, sizeof b, zh ? "麦克风是 %d 声道（阵列），正在使用第 %d 声道%s。\n" : "The microphone has %d channels (array); using channel %d%s.\n",
                      cap.deviceChannels, cap.usedChannel + 1,
                      cap.channelCorr < -0.5f ? (zh ? "（检测到声道相位相反，普通混音会把人声抵消，已自动避开）" : " (channels are in anti-phase; a plain mix would cancel the voice - avoided)")
                                              : "");
        t += b;
    }
    if (talking < 50) {
        t += zh ? "⚠ 几乎没有检测到说话声：请确认选对了麦克风，录制时一直说话。\n"
                : "⚠ Hardly any speech detected: check the microphone and keep talking while recording.\n";
    } else {
        const char* lv = r.speechPeakDb < -35.0f ? (zh ? "偏小：在 Windows 声音设置里把麦克风音量调到 80% 以上，或在「降噪」页提高输入增益"
                                                       : "low: raise the microphone volume in Windows to 80%+ or add input gain")
                         : r.speechPeakDb > -3.0f ? (zh ? "偏大，可能爆音" : "high, may clip")
                                                  : (zh ? "正常" : "fine");
        std::snprintf(b, sizeof b, zh ? "麦克风电平（说话时）：%.0f dB，%s。\n" : "Microphone level while talking: %.0f dB, %s.\n", r.speechPeakDb, lv);
        t += b;
        const char* vs = r.voicedShare < 0.5f ? (zh ? "偏低：声音太小、离麦克风太远或噪音大时，变声会时有时无" : "low: quiet/distant/noisy speech makes the effect come and go")
                                              : (zh ? "正常" : "fine");
        std::snprintf(b, sizeof b, zh ? "说话时检测到音高的比例：%.0f%%，%s。\n" : "Pitch detected while talking: %.0f%%, %s.\n", r.voicedShare * 100.0f, vs);
        t += b;
        if (r.inF0 > 0.0f) {
            if (r.outF0 > 0.0f)
                std::snprintf(b, sizeof b, zh ? "你的音高约 %.0f Hz → 变声后约 %.0f Hz（%+.1f 半音）。\n" : "Your pitch ~%.0f Hz -> output ~%.0f Hz (%+.1f semitones).\n",
                              r.inF0, r.outF0, r.shiftSt);
            else
                std::snprintf(b, sizeof b, zh ? "你的音高约 %.0f Hz。\n" : "Your pitch ~%.0f Hz.\n", r.inF0);
            t += b;
        }
    }

    // ---- files
    char stamp[32] = "diag";
    const std::time_t now = std::time(nullptr);
    if (const std::tm* lt = std::localtime(&now)) std::strftime(stamp, sizeof stamp, "diag-%Y%m%d-%H%M%S", lt);
    const std::string root = joinPath(baseDir, "diagnostics");
    const std::string dir = joinPath(root, stamp);
    if (makeDirectory(root) && makeDirectory(dir)) {
        bool ok = writeFileAtomic(joinPath(dir, "mic.wav"), wav16(cap.mic, cap.micChannels));
        ok = writeFileAtomic(joinPath(dir, "output.wav"), wav16(cap.out)) && ok;
        std::string rep = headerText;
        rep += "\n== summary\n" + t;
        std::snprintf(b, sizeof b, "frames %zu talking %zu voiced %zu inF0 %.1f outF0 %.1f shift %.2f st peak %.1f dB\n", nf, talking, voiced, r.inF0,
                      r.outF0, r.shiftSt, r.speechPeakDb);
        rep += b;
        rep += "\n== frames: t_s len inPeakDb outPeakDb vad gate voiced inF0 outF0\n";
        double tt = 0.0;
        for (size_t i = 0; i < nf; ++i) {
            const DiagFrame& f = cap.frames[i];
            const int len = i < cap.frameLens.size() ? cap.frameLens[i] : 480;
            std::snprintf(b, sizeof b, "%.3f %d %.1f %.1f %.2f %d %d %.1f %.1f\n", tt, len, f.inDb, f.outDb, f.vad, (int)f.gate, (int)f.voiced, f.inF0, f.outF0);
            rep += b;
            tt += len / 48000.0;
        }
        ok = writeFileAtomic(joinPath(dir, "report.txt"), rep) && ok;
        if (ok) r.folder = dir;
    }
    if (!r.folder.empty()) t += (zh ? "文件已保存：" : "Saved to: ") + r.folder + "\n";
    else t += zh ? "⚠ 无法写入诊断文件（文件夹可能只读）。\n" : "⚠ Could not write the diagnostics files.\n";
    r.summary = t;
    return r;
}

namespace {
// "diag-" + 8 digits + "-" + 6 digits, exactly what saveDiagnostics() creates.
bool isDiagFolderName(const std::string& n) {
    if (n.size() != 20 || n.compare(0, 5, "diag-") != 0 || n[13] != '-') return false;
    for (size_t i = 5; i < n.size(); ++i)
        if (i != 13 && (n[i] < '0' || n[i] > '9')) return false;
    return true;
}
}  // namespace

int cleanDiagnostics(const std::string& baseDir, double maxAgeSeconds) {
    if (baseDir.empty()) return 0;
    const std::string root = joinPath(baseDir, "diagnostics");
    int removed = 0;
    for (const std::string& name : listSubdirectories(root)) {
        if (!isDiagFolderName(name)) continue;
        const std::string dir = joinPath(root, name);
        if (maxAgeSeconds >= 0.0) {
            const double age = ageSeconds(dir);
            if (age < 0.0 || age < maxAgeSeconds) continue;
        }
        if (removeDirectoryTree(dir)) ++removed;
    }
    return removed;
}

}  // namespace qs
