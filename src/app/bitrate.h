// SPDX-License-Identifier: GPL-3.0-or-later
// Bit rate for display: kbit/s below 1 Mbit/s, so a slow stream does not
// read as zero.
#pragma once

#include <cstdint>
#include <string>

namespace urdpc {

// `bytes` received over `ms` milliseconds, as "850 kbit/s" or "7.3 Mbit/s".
std::string format_bitrate(uint64_t bytes, uint64_t ms);

}  // namespace urdpc
