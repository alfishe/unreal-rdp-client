// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/quit_signals.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <utility>

#include <csignal>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#else
#include <unistd.h>
#endif

namespace urdpc {

namespace quit_signals {

namespace {

std::atomic<int> g_received{0};
std::mutex g_mu;
std::function<void()> g_handler;
std::function<void()> g_raise;
#if defined(_WIN32)
std::condition_variable g_cleared;  // set_handler(nullptr): the session is over
#endif

}  // namespace

int received()
{
    return g_received.load();
}

void set_handler(std::function<void()> handler)
{
    {
        std::lock_guard lock(g_mu);
        g_handler = std::move(handler);
    }
#if defined(_WIN32)
    g_cleared.notify_all();
#endif
}

void set_raise_handler(std::function<void()> handler)
{
    std::lock_guard lock(g_mu);
    g_raise = std::move(handler);
}

#if defined(_WIN32)

namespace {

BOOL WINAPI on_console_event(DWORD type)
{
    int sig = SIGTERM;  // the console closed, a log off, a shutdown
    if (type == CTRL_C_EVENT)
        sig = SIGINT;
    else if (type == CTRL_BREAK_EVENT)
        sig = SIGBREAK;
    int none = 0;
    if (!g_received.compare_exchange_strong(none, sig))
        _exit(128 + sig);  // the second: the clean quit hangs
    std::unique_lock lock(g_mu);
    if (!g_handler)
        _exit(128 + sig);  // no session to end cleanly
    g_handler();
    if (sig == SIGTERM) {
        // the process ends when this returns: wait for the session to end
        // (the system allows 5 s after a close, more at a log off)
        g_cleared.wait_for(lock, std::chrono::milliseconds(4500), [] { return !g_handler; });
    }
    return TRUE;
}

}  // namespace

bool start()
{
    static std::once_flag once;
    bool ok = true;
    std::call_once(once, [&ok] { ok = SetConsoleCtrlHandler(on_console_event, TRUE) != 0; });
    return ok;
}

#else

bool start()
{
    static std::once_flag once;
    bool ok = true;
    std::call_once(once, [&ok] {
        sigset_t set;
        sigemptyset(&set);
        for (const int s : {SIGINT, SIGTERM, SIGHUP, SIGUSR1})
            sigaddset(&set, s);
        // blocked here and in every thread started from now on: only the
        // waiting thread takes them
        if (pthread_sigmask(SIG_BLOCK, &set, nullptr) != 0) {
            ok = false;
            return;
        }
        std::thread([set] {
            for (;;) {
                int sig = 0;
                if (sigwait(&set, &sig) != 0)
                    continue;
                if (sig == SIGUSR1) {
                    std::lock_guard lock(g_mu);
                    if (g_raise)
                        g_raise();
                    continue;
                }
                int none = 0;
                if (!g_received.compare_exchange_strong(none, sig))
                    _exit(128 + sig);  // the second: the clean quit hangs
                std::lock_guard lock(g_mu);
                if (!g_handler)
                    _exit(128 + sig);  // no session to end cleanly
                g_handler();
            }
        }).detach();
    });
    return ok;
}

#endif

}  // namespace quit_signals

}  // namespace urdpc
