// SPDX-License-Identifier: GPL-3.0-or-later
// Connections of the manager as processes of this program.
#pragma once

#include <functional>
#include <set>
#include <string>

#include "app/manager.h"

namespace urdpc {

// The path of the running program; empty when unknown
std::string self_path();

#if !defined(_WIN32)
// posix_spawn in a session of its own (it outlives the manager and a closed
// terminal), standard input from /dev/null, output and error to the log;
// URDPC_PASSWORD is not passed on. stop() sends SIGTERM; reap() only waits
// for processes it started.
class PosixLauncher : public SessionLauncher
{
public:
    explicit PosixLauncher(std::string program) : program_(std::move(program)) {}
    std::optional<int64_t> start(const std::vector<std::string>& args, const std::string& log_path,
                                 std::string* error) override;
    void stop(int64_t handle) override;
    std::vector<Ended> reap() override;
    void focus(int64_t handle) override
    {
        if (pids_.count(handle) && on_focus)
            on_focus(handle);
    }
    // brings a process's windows to the front (set where the platform can)
    std::function<void(int64_t pid)> on_focus;

private:
    std::string program_;
    std::set<int64_t> pids_;
};
#endif

}  // namespace urdpc
