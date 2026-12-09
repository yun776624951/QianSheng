// src/app/crashdump.h
#pragma once
#include <string>

namespace qs {

// Installs the top-level unhandled-exception filter. Dumps (qs-<stamp>.dmp) and a one-line note
// (qs-<stamp>.txt: exception code, address, module) go to dir, which is created when missing. The
// directory is copied into a fixed buffer at install time, so the handler itself neither allocates
// nor takes a lock. Returns false when the filter cannot be installed (non-Windows: always false).
bool installCrashHandler(const std::string& dir);

// Full path of the newest *.dmp in dir, "" when there is none.
std::string newestCrashDump(const std::string& dir);

// Deletes all but the newest keepNewest dumps (and their .txt notes) in dir. Returns the number of files removed.
int cleanCrashDumps(const std::string& dir, int keepNewest);

}  // namespace qs
