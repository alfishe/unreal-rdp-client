// SPDX-License-Identifier: GPL-3.0-or-later
// Regression: the client was built without a build type, so without
// optimisation (TLS and parsing took twice the time per 4K frame). Every
// build but Debug must be optimised.
#include <cstdio>
#include <cstring>

#ifndef URDPC_BUILD_TYPE
#define URDPC_BUILD_TYPE ""
#endif

int main()
{
#if defined(__OPTIMIZE__) || defined(URDPC_MSVC_OPTIMISED)
    const bool optimised = true;
#else
    const bool optimised = false;
#endif
    const bool debug = std::strcmp(URDPC_BUILD_TYPE, "Debug") == 0;
    if (!optimised && !debug) {
        std::fprintf(stderr, "build type \"%s\" is not optimised\n", URDPC_BUILD_TYPE);
        return 1;
    }
    std::printf("build type %s, %s\n", URDPC_BUILD_TYPE, optimised ? "optimised" : "debug");
    return 0;
}
