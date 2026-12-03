// SPDX-License-Identifier: GPL-3.0-or-later
// Windows: where the drawn windows (app/native_dialog.h) can be shown. The
// windows themselves: app/native_manager_win.cpp.
#include "app/native_dialog.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdlib>


namespace urdpc {

namespace {

bool interactive_station()
{
    USEROBJECTFLAGS f{};
    return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &f, sizeof f, nullptr) &&
           (f.dwFlags & WSF_VISIBLE);
}

}  // namespace

bool native_dialogs_available()
{
    static const bool ok = interactive_station() && !std::getenv("URDPC_NO_NATIVE_DIALOGS");
    return ok;
}

}  // namespace urdpc
