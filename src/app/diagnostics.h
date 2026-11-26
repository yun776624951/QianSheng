// "Record 10 s of diagnostics": turns a DiagCapture into WAV files + a text report and a
// short on-screen summary, so problems on a user's PC can be analysed with real data.
#pragma once
#include <string>
#include "audio_engine.h"

namespace qs {

struct DiagSummary {
    bool ok = false;
    float seconds = 0.0f;
    float speechShare = 0.0f;    // frames where the gate was open (someone talking)
    float speechPeakDb = -120.0f;// median microphone peak level while talking
    float voicedShare = 0.0f;    // of the talking frames, how many had a detected pitch
    float inF0 = 0.0f, outF0 = 0.0f, shiftSt = 0.0f;
    std::string folder;          // where the files went ("" if writing failed)
    std::string summary;         // localized, multi-line
};

// headerText: anything worth keeping in report.txt (versions, devices, settings).
DiagSummary saveDiagnostics(const DiagCapture& cap, const std::string& baseDir, const std::string& headerText, bool zh);

}  // namespace qs
