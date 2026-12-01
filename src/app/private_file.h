// SPDX-License-Identifier: GPL-3.0-or-later
// Files of the user's settings: read whole, written whole and atomically.
#pragma once

#include <optional>
#include <string>

namespace urdpc {

// The whole file; nullopt when missing, unreadable or over max_bytes.
std::optional<std::string> read_file(const std::string& path, size_t max_bytes);

// Writes a temporary file readable by the user only (0600 where there are
// such modes) and renames it over path, creating the directories. A reader
// sees the old file or the new one, never a part.
bool write_private_file(const std::string& path, const std::string& data);

}  // namespace urdpc
