// SPDX-License-Identifier: GPL-3.0-or-later
// SIGINT, SIGTERM and SIGHUP as a clean quit. A thread waits for them (they
// are blocked in every thread started after start()) and runs the handler a
// session set; with none set, or at a second signal, the process ends at once
// (exit code 128 + the signal, as the default action would report).
//
// SDL's own handlers must be off (SDL_HINT_NO_SIGNAL_HANDLERS): they turn the
// signal into an SDL quit event, which the native frontend never reads.
//
// Windows: the console's events instead (SetConsoleCtrlHandler), on a thread
// the system starts: Ctrl+C as SIGINT, Ctrl+Break as SIGBREAK, the console
// closed, a log off or a shutdown as SIGTERM. For those three the process
// ends when the handler returns: it waits for the session to end
// (set_handler(nullptr)), 4.5 s at most.
#pragma once

#include <functional>

namespace urdpc {

namespace quit_signals {

// First thing in main(), before any thread is started. False if it could not
// be set up.
bool start();
// The signal that asked to quit, 0 if none.
int received();
// Any thread: what a signal does while a session runs (null: the process
// ends). Returns after a handler running now has returned.
void set_handler(std::function<void()> handler);
// POSIX: SIGUSR1, a window asked to the front (RaiseListener): HANDLER runs
// on the signal's thread; with none set the signal is ignored
void set_raise_handler(std::function<void()> handler);

}  // namespace quit_signals

}  // namespace urdpc
