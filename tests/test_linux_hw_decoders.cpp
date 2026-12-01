// SPDX-License-Identifier: GPL-3.0-or-later
// Linux's hardware decoders (NVDEC, app/nvdec_decoder.cpp; VA-API,
// app/vaapi_decoder.cpp) against OpenH264 on the test streams
// (decoder_compare.h). Each decoder is skipped where there is none; exits
// 77 (skipped) if neither is here.
#include <stdlib.h>
#include <unistd.h>

#include "app/nvdec_decoder.h"
#include "app/vaapi_decoder.h"
#include "decoder_compare.h"

using namespace urdpc;
using dectest::try_decoder;

// A GPU whose VA-API driver does not load: vaInitialize fails, and the
// display it was asked of must still be given back (vaTerminate). The leak
// shows in URDPC_SANITIZE builds, LeakSanitizer fails the test at exit.
static void test_failed_init_released()
{
    if (access("/dev/dri/renderD128", R_OK | W_OK) != 0)
        return;
    setenv("LIBVA_DRIVER_NAME", "urdpc-test-none", 1);
    for (int i = 0; i < 3; i++) {
        std::string err;
        CHECK(!make_vaapi_decoder(&err, VideoRange::Auto));
        CHECK(!err.empty());
    }
    unsetenv("LIBVA_DRIVER_NAME");
}

int main()
{
    test_failed_init_released();
    // nvidia-vaapi-driver's vendor strings (its backends), skipped by the scan
    CHECK(vaapi_is_nvdec_wrapper("VA-API NVDEC driver [egl backend]"));
    CHECK(vaapi_is_nvdec_wrapper("VA-API NVDEC driver [direct backend]"));
    CHECK(!vaapi_is_nvdec_wrapper("Intel iHD driver for Intel(R) Gen Graphics - 24.1.0"));
    CHECK(!vaapi_is_nvdec_wrapper("Mesa Gallium driver 24.0.9 for AMD Radeon RX 6600"));
    const bool nv = try_decoder("NVDEC", [](std::string* e) { return make_nvdec_decoder(e, VideoRange::Auto); });
    const bool va = try_decoder("VA-API", [](std::string* e) { return make_vaapi_decoder(e, VideoRange::Auto); });
    if (!nv && !va)
        return 77;
    // the platform's decoder: NVDEC first, else VA-API
    std::string err;
    auto p = make_platform_decoder(&err);
    CHECK(p && p->name().find(nv ? "NVDEC" : "VA-API") == 0);
    return test::result();
}
