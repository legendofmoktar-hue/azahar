// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <string>

namespace PerfDiagAndroid {

/// Starts a recording (collects device information and the effective settings first).
bool Start();

/// Stops the recording and writes the three report files into `directory` on a background thread.
/// Returns false if no recording is active. Never blocks the caller or the emulation thread.
bool StopAndExport(const std::string& directory);

/// "idle", "recording", "exporting", "ready" or "error: ...".
std::string Status();

} // namespace PerfDiagAndroid
