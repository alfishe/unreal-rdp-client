// SPDX-License-Identifier: GPL-3.0-or-later
// No native presenter on this platform yet:
// SDL's renderer presents.
#include "app/presenter.h"

namespace urdpc {

std::unique_ptr<Presenter> make_native_presenter(SDL_Window*, NativeMode, std::string* err)
{
    *err = "no native presenter on this platform";
    return nullptr;
}

SDL_WindowFlags native_presenter_window_flag()
{
    return 0;
}

bool native_presenter_shows_memory()
{
    return false;
}

std::unique_ptr<Presenter> make_view_presenter(NativeView, NativeMode, std::string* err)
{
    *err = "no native presenter on this platform";
    return nullptr;
}

}  // namespace urdpc
