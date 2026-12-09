#pragma once
#include <string>
#include <vector>
#include "audio_engine.h"   // AudioDeviceInfo

namespace qs {

// True when `name` is one of the listed devices (exact match).
inline bool devicePresent(const std::string& name, const std::vector<AudioDeviceInfo>& list) {
    for (const auto& d : list) if (d.name == name) return true;
    return false;
}

// Seconds to wait before automatic restart attempt `attempt` (0-based): 1, 3, 8; 0 = give up.
constexpr int kMaxRestartAttempts = 3;
inline double restartBackoff(int attempt) {
    static const double kDelays[kMaxRestartAttempts] = {1.0, 3.0, 8.0};
    return attempt >= 0 && attempt < kMaxRestartAttempts ? kDelays[attempt] : 0.0;
}

}  // namespace qs
