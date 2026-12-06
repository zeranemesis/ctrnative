// A crash report: what the host wrote last, kept as it runs, and put in a file when the game stops for a reason that
// is not the player's (a crash, a broken game, a call the host does not have). CTRN_NO_REPORT=1: none.
#pragma once

#include <string>

namespace host::report {

// from here on the host's output is also kept (its last lines); rom and module name the game in the report
void start(const std::string& rom, const std::string& module);
// the report written into CTRN_REPORT_DIR (default: rapports-plantage beside the saves folder, or in the current
// folder); its path, empty when none was written. Safe to call from the crash handler.
std::string write(const std::string& reason);
// the output still on its way written out and the original output put back: before the process ends
void finish();

} // namespace host::report
