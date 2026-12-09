// src/app/diagbundle.h
#pragma once
#include <cstddef>
#include <string>

namespace qs {

struct BundleInput {
    std::string baseDir;       // config directory: logs/, crashes/ and diagnostics/ live here
    std::string appVersion;
    std::string systemInfo;    // free text (English)
    std::string devicesInfo;   // free text
    std::string linkInfo;      // free text
    std::string aiInfo;        // free text
    std::string settingsJson;  // raw QianSheng.json text, "" when there is none
    std::string aiRoot;        // AI root whose logs/ folder is included, "" for none
    std::string userProfile;   // e.g. C:\Users\name; replaced by %USERPROFILE% in every text entry
};

struct BundleResult {
    bool ok = false;
    std::string path;          // the .zip, "" on failure
    std::string error;         // short English reason
    int files = 0;
    std::size_t bytes = 0;     // uncompressed bytes added
};

// Writes <baseDir>/diagnostics/qiansheng-bundle-YYYYMMDD-HHMMSS.zip. Never reads diagnostics/diag-*
// (those hold recordings).
BundleResult createDiagnosticsBundle(const BundleInput& in);

// Replaces every occurrence of userProfile (backslash and forward-slash form) with %USERPROFILE%.
std::string redactUserPaths(const std::string& text, const std::string& userProfile);

}  // namespace qs
