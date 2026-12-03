// SPDX-License-Identifier: GPL-3.0-or-later
// PreciseWaker's waits on Windows (precise_waker.h).
#include "app/precise_waker.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>

#include <intrin.h>

namespace urdpc::win_wait {

struct Timer
{
    HANDLE timer = nullptr;
    HANDLE poked = nullptr;  // auto reset
    bool period = false;     // timeBeginPeriod(1) taken
};

Timer* open(bool* precise)
{
    auto* t = new Timer;
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    t->timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif
    *precise = t->timer != nullptr;
    if (!t->timer) {
        // before Windows 10 1803: a plain timer, the system's period at 1 ms
        t->timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        t->period = timeBeginPeriod(1) == TIMERR_NOERROR;
    }
    t->poked = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return t;
}

void close(Timer* t)
{
    if (!t)
        return;
    if (t->timer)
        CloseHandle(t->timer);
    if (t->poked)
        CloseHandle(t->poked);
    if (t->period)
        timeEndPeriod(1);
    delete t;
}

void wait(Timer* t, int64_t ns)
{
    if (ns <= 0)
        return;
    if (!t->timer || !t->poked) {
        Sleep(1);  // no handles (out of resources): at least not a busy loop
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -(ns + 99) / 100;  // relative, 100 ns units
    if (!SetWaitableTimer(t->timer, &due, 0, nullptr, nullptr, FALSE)) {
        Sleep(1);
        return;
    }
    const HANDLE both[2] = {t->poked, t->timer};
    WaitForMultipleObjects(2, both, FALSE, INFINITE);
    CancelWaitableTimer(t->timer);
}

void poke(Timer* t)
{
    if (t && t->poked)
        SetEvent(t->poked);
}

void spin_pause() { _mm_pause(); }

bool boost_this_thread() { return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) != 0; }

bool boosted(void* thread_handle)
{
    return GetThreadPriority(static_cast<HANDLE>(thread_handle)) == THREAD_PRIORITY_TIME_CRITICAL;
}

}  // namespace urdpc::win_wait
