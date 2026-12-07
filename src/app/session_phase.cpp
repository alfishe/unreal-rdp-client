// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/session_phase.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>

namespace urdpc {

std::string phase_file_for_log(const std::string& log_path)
{
    return log_path + ".phase";
}

void report_phase(const char* phase)
{
    static std::mutex mx;
    std::lock_guard lk(mx);
    static std::string last;
    const char* path = std::getenv(kPhaseFileEnv);
    if (!path || !*path || last == phase)
        return;
    last = phase;
    const std::string tmp = std::string(path) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << phase << '\n';
        if (!out.flush())
            return;
    }
    std::remove(path);  // Windows: rename does not replace
    std::rename(tmp.c_str(), path);
}

std::string read_phase(const std::string& path)
{
    std::ifstream in(path);
    std::string phase;
    std::getline(in, phase);
    return phase;
}

}  // namespace urdpc
