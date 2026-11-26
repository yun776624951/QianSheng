// QS-107: the adaptive jitter buffer. 1.0.1 only ever grew it (2 h with a 30 ms stall every 4
// minutes: 13 -> 34 ms, never back). Now it must still absorb periodic stalls, but return to the
// minimum once the system is calm, without causing underruns on the way down.
#include <vector>
#include "app/ring_buffer.h"
#include "support/check.h"

namespace {

struct Sim {
    qs::SpscRing ring;
    qs::DriftReader rd;
    std::vector<float> blk = std::vector<float>(480, 0.1f), out = std::vector<float>(960);
    double capP = 0.010, playP = 0.010 * (1.0 + 0.0004);  // 400 ppm clock offset
    double nextCap = 0.010, nextPlay = 0.015;
    int base = 480 + 144;

    Sim() {
        ring.init(1 << 15);
        rd.init(&ring, base, base + 4800);
    }
    // Runs until time `until`; stalls of `stallLen` seconds start every `every` seconds (0 = none).
    void run(double until, double every, double stallLen, double firstStall) {
        double stallStart = every > 0 ? firstStall : 1e18;
        while (nextPlay < until) {
            const bool late = nextCap >= stallStart && nextCap < stallStart + stallLen;
            const double capAt = late ? stallStart + stallLen : nextCap;
            if (capAt <= nextPlay) {
                ring.write(blk.data(), 480);
                nextCap += capP;
                if (nextCap >= stallStart + stallLen) stallStart += every > 0 ? every : 1e18;
            } else {
                rd.read(out.data(), 480, 2, 1.0f);
                nextPlay += playP;
            }
        }
    }
};

}  // namespace

int main() {
    {
        Sim s;
        s.run(1800.0, 0.0, 0.0, 0.0);
        QS_CHECK(s.rd.underruns() == 0, "calm system: %u underruns", s.rd.underruns());
        QS_CHECK(s.rd.target() == s.base, "calm system: target %d != base %d", s.rd.target(), s.base);
    }
    {
        Sim s;
        int maxTarget = 0;
        for (double t = 600.0; t <= 7200.0; t += 600.0) {
            s.run(t, 240.0, 0.030, 240.0);
            maxTarget = std::max(maxTarget, s.rd.target());
        }
        const unsigned stalledUnderruns = s.rd.underruns();
        QS_INFO("2 h with a 30 ms stall every 4 min: target %d (%.1f ms), max %d, underruns %u", s.rd.target(), s.rd.target() / 48.0, maxTarget,
                stalledUnderruns);
        QS_CHECK(maxTarget <= s.base + 4800, "target exceeded its cap (%d)", maxTarget);
        QS_CHECK(stalledUnderruns <= 25, "%u underruns: the buffer must keep absorbing periodic stalls once adapted", stalledUnderruns);
        // the stalls stop: within 20 minutes the buffer is back near the minimum, without dropouts
        const double calmFrom = s.nextPlay;
        s.run(calmFrom + 1200.0, 0.0, 0.0, 0.0);
        QS_INFO("20 min after the last stall: target %d (%.1f ms), underruns %u", s.rd.target(), s.rd.target() / 48.0, s.rd.underruns());
        QS_CHECK(s.rd.target() <= s.base + 96, "target %d still above base %d + 2 ms", s.rd.target(), s.base);
        QS_CHECK(s.rd.underruns() == stalledUnderruns, "%u new underruns while shrinking", s.rd.underruns() - stalledUnderruns);
    }
    return qsTestResult();
}
