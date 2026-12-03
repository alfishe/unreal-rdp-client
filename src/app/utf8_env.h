// SPDX-License-Identifier: GPL-3.0-or-later
// Strings from the system in UTF-8, as the rest of the client takes them.
//
// Windows: urdpc.exe's manifest makes UTF-8 the process code page, but only
// Windows 10 1903 and later honour that; earlier (Windows Server 2016 is
// 1607) the narrow APIs speak the system's ANSI code page. There the C
// runtime is switched to UTF-8 file names (use_utf8_file_names: fopen,
// streams and std::filesystem then take UTF-8 paths), and the environment
// and the command line are read as UTF-16 and converted. Elsewhere these
// are what the system gives.
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace urdpc {

// Call first in main, before any thread. Windows without a UTF-8 process
// code page: the C runtime's character type (and with it its file names)
// UTF-8; nothing else changes (numbers keep their "C" format).
void use_utf8_file_names();

// the environment variable `name`, UTF-8; nullopt if unset
std::optional<std::string> env_utf8(const char* name);

// the program's arguments, UTF-8 (Windows: from the UTF-16 command line,
// whatever `argv` was made with)
std::vector<std::string> args_utf8(int argc, char** argv);

#if defined(_WIN32)
std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);
#endif

}  // namespace urdpc
