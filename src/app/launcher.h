// SPDX-License-Identifier: GPL-3.0-or-later
// Connections of the manager as processes of this program.
#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>

#include "app/manager.h"

namespace urdpc {

// The path of the running program; empty when unknown
std::string self_path();

// One manager per user: a lock (flock; LockFileEx on Windows) on a file of the configuration
// directory, with the holder's pid in it. take() fails only while another
// process holds it, its pid then in *holder (0 if unknown); a file that
// cannot be opened leaves the manager unlocked rather than not shown.
class ManagerLock
{
public:
    ManagerLock() = default;
    ManagerLock(const ManagerLock&) = delete;
    ManagerLock& operator=(const ManagerLock&) = delete;
    ~ManagerLock();
    bool take(const std::string& path, int64_t* holder);

private:
#if defined(_WIN32)
    void* file_ = nullptr;  // HANDLE
#else
    int fd_ = -1;
#endif
};

#if !defined(_WIN32)
// Starts this program without arguments, the manager, on its own (another
// running shows itself instead). For a session's window when the app is
// opened again (its icon clicked): else the session, not the manager, comes
// to the front.
bool start_manager();

// Whether a session opened again by SENDER (its bundle id, empty: none, as
// the open command) starts the manager. Not from the Dock: a session's own
// icon there (each process has one) brings that session, and a click on it
// is the same event; not from another of ours (OWN: our bundle id).
bool reopen_starts_manager(const std::string& sender, const std::string& own);

// A session's window brought to the front at the manager's ask, where no
// process may raise another's (Linux): the session keeps a file raise-<pid>
// in DIR (the configuration directory) while it listens; the manager writes
// its activation token there (Wayland's xdg-activation; empty on X11) and
// sends SIGUSR1. Only to a session with the file: one of an older build
// would end at the signal.
class RaiseListener
{
public:
    RaiseListener() = default;
    RaiseListener(const RaiseListener&) = delete;
    RaiseListener& operator=(const RaiseListener&) = delete;
    ~RaiseListener();
    bool start(const std::string& dir);  // the file made (SIGUSR1 handled first)
    std::string take();  // the token asked with, the file emptied
private:
    std::string path_;
};
bool request_raise(const std::string& dir, int64_t pid, const std::string& token);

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
    void focus_other(int64_t pid) override
    {
        if (on_focus)
            on_focus(pid);
    }
    void stop_other(int64_t pid) override;
    // brings a process's windows to the front (set where the platform can)
    std::function<void(int64_t pid)> on_focus;

private:
    std::string program_;
    std::set<int64_t> pids_;
};
#else
// CreateProcess with a console of its own, never shown (output and error to
// the log, standard input from NUL); URDPC_PASSWORD is not passed on. It
// outlives the manager. stop() closes its windows (WM_CLOSE, as a click on
// their close button: the session ends cleanly); one with no window yet
// (still connecting) is ended at once, reported as killed (-1). reap() only
// reports processes it started.
class WinLauncher : public SessionLauncher
{
public:
    explicit WinLauncher(std::string program) : program_(std::move(program)) {}
    ~WinLauncher() override;
    std::optional<int64_t> start(const std::vector<std::string>& args, const std::string& log_path,
                                 std::string* error) override;
    void stop(int64_t handle) override;
    std::vector<Ended> reap() override;
    void focus(int64_t handle) override
    {
        if (procs_.count(handle) && on_focus)
            on_focus(handle);
    }
    void focus_other(int64_t pid) override
    {
        if (on_focus)
            on_focus(pid);
    }
    void stop_other(int64_t pid) override;  // its windows closed; none: nothing
    std::function<void(int64_t pid)> on_focus;

private:
    std::string program_;
    std::map<int64_t, void*> procs_;  // pid: its process handle
    std::set<int64_t> killed_;
};

// One argument quoted for a command line, as the C runtime (and
// CommandLineToArgvW) splits it again.
std::string quote_windows_arg(const std::string& arg);
#endif

}  // namespace urdpc
