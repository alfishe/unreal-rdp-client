// SPDX-License-Identifier: GPL-3.0-or-later
// Builds without the SDL frontend (URDPC_FRONTEND=native): the native one only.
#include "app/frontend.h"
#include "app/presenter.h"

namespace urdpc {

std::unique_ptr<Frontend> make_sdl_frontend(bool)
{
    return nullptr;
}

bool sdl_frontend_built()
{
    return false;
}

}  // namespace urdpc
