// Pure rules behind the device self-healing (v1.5.0): is a device we opened still in the device
// list, and how long to wait before automatic restart attempt N. device_health.h is
// platform-independent, so this needs no audio device.
#include <initializer_list>
#include <string>
#include <vector>
#include "app/device_health.h"
#include "support/check.h"

using namespace qstest;

namespace {

std::vector<qs::AudioDeviceInfo> deviceList(std::initializer_list<const char*> names) {
    std::vector<qs::AudioDeviceInfo> v;
    for (const char* n : names) {
        qs::AudioDeviceInfo d;
        d.name = n;
        v.push_back(d);
    }
    return v;
}

}  // namespace

int main() {
    const std::vector<qs::AudioDeviceInfo> devs = deviceList(
        {"Microphone (Realtek Audio)", "CABLE Input (VB-Audio Virtual Cable)", "Headphones (USB Audio)"});

    // Nothing was opened under an empty name, so it must never count as present (it would make an
    // unopened device look like a device that disappeared).
    QS_CHECK(!qs::devicePresent("", devs), "an empty name must not match any device");
    QS_CHECK(!qs::devicePresent("", std::vector<qs::AudioDeviceInfo>()), "an empty name must not match an empty list");

    // Exact matches only: a device that came back under another name is a different device.
    QS_CHECK(qs::devicePresent("Microphone (Realtek Audio)", devs), "the first device must be found");
    QS_CHECK(qs::devicePresent("CABLE Input (VB-Audio Virtual Cable)", devs), "the middle device must be found");
    QS_CHECK(qs::devicePresent("Headphones (USB Audio)", devs), "the last device must be found");
    QS_CHECK(!qs::devicePresent("Microphone (Realtek Audio) (2)", devs), "a renamed device must not be found");
    QS_CHECK(!qs::devicePresent("Headphones", devs), "a prefix must not be found");
    QS_CHECK(!qs::devicePresent("microphone (realtek audio)", devs), "a different case must not be found");
    QS_CHECK(!qs::devicePresent("HEADPHONES (USB AUDIO)", devs), "a different case must not be found");
    QS_CHECK(!qs::devicePresent("Microphone (Realtek Audio)", std::vector<qs::AudioDeviceInfo>()), "an empty list has nothing");
    QS_INFO("devicePresent: checked %zu devices", devs.size());

    // Restart backoff: 1 s, 3 s, 8 s, then give up (0). Negative input is out of range too.
    QS_CHECK(qs::kMaxRestartAttempts == 3, "kMaxRestartAttempts is %d, expected 3", qs::kMaxRestartAttempts);
    QS_CHECK(qs::restartBackoff(0) == 1.0, "attempt 0 waits %.3f s, expected 1", qs::restartBackoff(0));
    QS_CHECK(qs::restartBackoff(1) == 3.0, "attempt 1 waits %.3f s, expected 3", qs::restartBackoff(1));
    QS_CHECK(qs::restartBackoff(2) == 8.0, "attempt 2 waits %.3f s, expected 8", qs::restartBackoff(2));
    QS_CHECK(qs::restartBackoff(3) == 0.0, "attempt 3 waits %.3f s, expected 0 (give up)", qs::restartBackoff(3));
    QS_CHECK(qs::restartBackoff(-1) == 0.0, "attempt -1 waits %.3f s, expected 0", qs::restartBackoff(-1));
    QS_CHECK(qs::restartBackoff(100) == 0.0, "attempt 100 waits %.3f s, expected 0", qs::restartBackoff(100));

    // The delays must grow: a device that keeps failing gets more time, not less.
    for (int a = 1; a < qs::kMaxRestartAttempts; ++a)
        QS_CHECK(qs::restartBackoff(a) > qs::restartBackoff(a - 1), "attempt %d must wait longer than attempt %d", a, a - 1);

    return qsTestResult();
}
