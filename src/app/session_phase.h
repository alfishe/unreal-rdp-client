// SPDX-License-Identifier: GPL-3.0-or-later
// Where a connection started by the manager is: the session process writes
// its phase to a file (URDPC_PHASE_FILE, set by the launcher next to the
// connection's log), the manager shows it. Without it the manager knew only
// that the process ran, and said "Connected" while it waited for the
// system's firewall, the password or the certificate question.
#pragma once

#include <string>

namespace urdpc {

// "connecting": reaching the server, its certificate checked, logging in;
// "certificate": the user is asked about a changed certificate;
// "login": the login form is open; "connected": the desktop shows.
inline constexpr const char* kPhaseConnecting = "connecting";
inline constexpr const char* kPhaseCertificate = "certificate";
inline constexpr const char* kPhaseLogin = "login";
inline constexpr const char* kPhaseConnected = "connected";

inline constexpr const char* kPhaseFileEnv = "URDPC_PHASE_FILE";

// The phase file of a connection's log
std::string phase_file_for_log(const std::string& log_path);

// The session process: its phase, to URDPC_PHASE_FILE if set (written whole,
// renamed into place); nothing otherwise
void report_phase(const char* phase);

// The manager: a connection's phase; empty when none was written yet
std::string read_phase(const std::string& path);

}  // namespace urdpc
