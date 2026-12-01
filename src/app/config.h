// SPDX-License-Identifier: GPL-3.0-or-later
// Settings of the urdpc app that hold for every connection.
//
// File urdpc.conf in config_dir(), lines "key = value", '#' starts a
// comment:
//   trust-any-certificate = true   never check server certificates (home
//                                  networks with self-signed ones)
// The command line overrides the file.
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace urdpc {

struct Settings
{
    std::optional<bool> trust_any_certificate;
};

// $URDPC_CONFIG_DIR, else the platform's place: macOS ~/Library/Application
// Support/urdpc, Windows %APPDATA%\urdpc, others $XDG_CONFIG_HOME/urdpc or
// ~/.config/urdpc.
std::string config_dir();

// Reads the file; a missing file gives empty settings. Unknown keys and bad
// values are reported in *warnings and skipped.
Settings load_settings(const std::string& path, std::vector<std::string>* warnings);
Settings parse_settings(const std::string& text, std::vector<std::string>* warnings);

}  // namespace urdpc
