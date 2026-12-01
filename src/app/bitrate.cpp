// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/bitrate.h"

#include <cstdio>

namespace urdpc {

std::string format_bitrate(uint64_t bytes, uint64_t ms)
{
    const double bits_per_s = ms ? static_cast<double>(bytes) * 8 * 1000 / static_cast<double>(ms) : 0.0;
    char s[32];
    if (bits_per_s < 999.5e3)
        std::snprintf(s, sizeof s, "%.0f kbit/s", bits_per_s / 1e3);
    else
        std::snprintf(s, sizeof s, "%.1f Mbit/s", bits_per_s / 1e6);
    return s;
}

}  // namespace urdpc
