// SPDX-License-Identifier: GPL-3.0-or-later
// Builds without a native frontend: SDL's only.
#include "app/frontend.h"
#include "app/presenter.h"

namespace urdpc {

std::unique_ptr<Frontend> make_native_frontend()
{
    return nullptr;
}

bool native_frontend_built()
{
    return false;
}

}  // namespace urdpc
