// SPDX-License-Identifier: GPL-3.0-or-later
// Linux's hardware decoders (NVDEC, app/nvdec_decoder.cpp; VA-API,
// app/vaapi_decoder.cpp) against OpenH264 on the test streams
// (decoder_compare.h). Each decoder is skipped where there is none; exits
// 77 (skipped) if neither is here. Then again with their pictures on a
// Vulkan device (as while the Vulkan presenter lives: copied on the GPU,
// vulkan_pictures.h), read back to be compared, where the GPU is the
// Vulkan device's.
#include <stdlib.h>
#include <unistd.h>

#include "app/nvdec_decoder.h"
#include "app/vaapi_decoder.h"
#include "app/vulkan_pictures.h"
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

// a decoder whose Vulkan pictures are read back (vk::in_memory), as the
// CPU combiner and measurements read them
class ReadBack : public VideoDecoder
{
public:
    explicit ReadBack(std::unique_ptr<VideoDecoder> d) : d_(std::move(d)) {}
    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        if (!d_->decode(annexb, out))
            return false;
        if (*out) {
            gpu_ += out->kind == DecodedPicture::Kind::Vulkan;
            *out = vk::in_memory(*out);
            CHECK(out->kind == DecodedPicture::Kind::I420);
        }
        return true;
    }
    std::string name() const override { return d_->name(); }
    static inline int gpu_ = 0;  // pictures that were on the device

private:
    std::unique_ptr<VideoDecoder> d_;
};

static std::unique_ptr<VideoDecoder> read_back(std::unique_ptr<VideoDecoder> d)
{
    return d ? std::make_unique<ReadBack>(std::move(d)) : nullptr;
}

// both decoders to the process's Vulkan device: whichever is on its GPU
// copies there (the name says "to Vulkan"), and decodes the same
static void test_to_vulkan(bool nv, bool va)
{
    std::string err;
    if (!vk::instance({}, &err) || !vk::device(VK_NULL_HANDLE, &err)) {
        std::printf("to Vulkan: %s: skipped\n", err.c_str());
        return;
    }
    const vk::Device* d = vk::device_if_made();
    std::printf("to Vulkan on %s (opaque fd %d, DMA-BUF %d)\n", d->name.c_str(), d->external_fd, d->dma_buf);
    vk::set_gpu_pictures(true);
    bool any = false;
    for (int i = 0; i < 2; i++) {
        if (!(i ? va : nv))
            continue;
        auto make = [i](std::string* e) {
            return i ? make_vaapi_decoder(e, VideoRange::Auto) : make_nvdec_decoder(e, VideoRange::Auto);
        };
        auto probe = make(&err);
        if (!probe || probe->name().find("to Vulkan") == std::string::npos) {
            std::printf("%s: not on the Vulkan device's GPU: skipped\n", i ? "VA-API" : "NVDEC");
            continue;
        }
        probe.reset();
        any = true;
        ReadBack::gpu_ = 0;
        try_decoder(i ? "VA-API to Vulkan" : "NVDEC to Vulkan", [&](std::string* e) { return read_back(make(e)); });
        CHECK(ReadBack::gpu_ > 0);
    }
    // the platform's decoder: the one on the Vulkan device's GPU (VA-API's
    // on a laptop's integrated GPU, though NVDEC is there too)
    auto platform = make_platform_decoder(&err);
    CHECK(platform && (platform->name().find("to Vulkan") != std::string::npos) == any);
    if (platform)
        std::printf("platform decoder: %s\n", platform->name().c_str());
    vk::set_gpu_pictures(false);
    // off again: pictures in memory
    auto plain = nv ? make_nvdec_decoder(&err, VideoRange::Auto) : make_vaapi_decoder(&err, VideoRange::Auto);
    CHECK(plain && plain->name().find("to Vulkan") == std::string::npos);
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
    test_to_vulkan(nv, va);
    return test::result();
}
