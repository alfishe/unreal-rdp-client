// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/launcher.h"
#include "app/session_phase.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

extern char** environ;

namespace urdpc {

std::string self_path()
{
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string p(size, '\0');
    if (_NSGetExecutablePath(p.data(), &size) != 0)
        return {};
    p.resize(std::strlen(p.c_str()));
    std::error_code ec;
    const auto canon = std::filesystem::canonical(p, ec);
    return ec ? p : canon.string();
#else
    std::error_code ec;
    const auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : p.string();
#endif
}

std::optional<int64_t> PosixLauncher::start(const std::vector<std::string>& args, const std::string& log_path,
                                            std::string* error)
{
    std::error_code ec;
    const std::filesystem::path lp(log_path);
    if (lp.has_parent_path())
        std::filesystem::create_directories(lp.parent_path(), ec);

    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(program_.c_str()));
    for (const auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    // where it writes its phase for the manager (app/session_phase.h)
    const std::string phase_env = std::string(kPhaseFileEnv) + "=" + phase_file_for_log(log_path);
    std::remove(phase_file_for_log(log_path).c_str());
    std::vector<char*> envp;
    for (char** e = environ; e && *e; e++)
        if (std::strncmp(*e, "URDPC_PASSWORD=", 15) != 0 && std::strncmp(*e, "URDPC_PHASE_FILE=", 17) != 0)
            envp.push_back(*e);
    envp.push_back(const_cast<char*>(phase_env.c_str()));
    envp.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#if defined(POSIX_SPAWN_SETSID)
    flags |= POSIX_SPAWN_SETSID;
#else
    flags |= POSIX_SPAWN_SETPGROUP;
#endif
#if defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;  // nothing of ours but 0, 1, 2
#endif
    posix_spawnattr_setflags(&attr, flags);
    sigset_t none, def;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigemptyset(&def);
    for (const int s : {SIGPIPE, SIGINT, SIGTERM, SIGHUP, SIGCHLD})
        sigaddset(&def, s);
    posix_spawnattr_setsigdefault(&attr, &def);

    pid_t pid = 0;
    const int rc = posix_spawn(&pid, program_.c_str(), &fa, &attr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        if (error)
            *error = "Could not start " + program_ + ": " + std::strerror(rc);
        return std::nullopt;
    }
    pids_.insert(pid);
    return pid;
}

void PosixLauncher::stop(int64_t handle)
{
    if (pids_.count(handle))
        ::kill(static_cast<pid_t>(handle), SIGTERM);
}

std::vector<SessionLauncher::Ended> PosixLauncher::reap()
{
    std::vector<Ended> ended;
    for (auto it = pids_.begin(); it != pids_.end();) {
        int status = 0;
        const pid_t r = ::waitpid(static_cast<pid_t>(*it), &status, WNOHANG);
        if (r == 0 || (r < 0 && errno == EINTR)) {
            ++it;
            continue;
        }
        // ended, or no longer ours to wait for (ECHILD)
        const int code = r > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        ended.push_back({*it, code});
        it = pids_.erase(it);
    }
    return ended;
}

}  // namespace urdpc
