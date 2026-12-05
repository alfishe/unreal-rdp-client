// SPDX-License-Identifier: GPL-3.0-or-later
// Linux's hardware decoders (NVDEC, app/nvdec_decoder.cpp; VA-API,
// app/vaapi_decoder.cpp) against OpenH264 on the test streams
// (decoder_compare.h). Each decoder is skipped where there is none; exits
// 77 (skipped) if neither is here. Then again with their pictures on a
// Vulkan device (as while the Vulkan presenter lives: copied on the GPU,
// vulkan_pictures.h), read back to be compared, where the GPU is the
// Vulkan device's. Last, nvidia-vaapi-driver taken on purpose (it hangs in
// vaSyncSurface, 0.0.8 on driver 580): the decoder must give up in time and
// make_video_decoder's go on with the next one. Then NVDEC made to hang
// (a test hook): the same, and NVDEC is not used again in the process.
#include <stdlib.h>
#include <unistd.h>

#include <dirent.h>

#include <chrono>
#include <fstream>
#include <thread>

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

// the process's threads named `name`
static int threads_named(const std::string& name)
{
    int n = 0;
    if (DIR* d = opendir("/proc/self/task")) {
        while (const dirent* e = readdir(d)) {
            std::ifstream f(std::string("/proc/self/task/") + e->d_name + "/comm");
            std::string comm;
            if (e->d_name[0] != '.' && std::getline(f, comm) && comm == name)
                n++;
        }
        closedir(d);
    }
    return n;
}

// waits up to 1 s for the count of threads named `name` to reach `want`
static int wait_threads_named(const std::string& name, int want)
{
    int n = 0;
    for (int i = 0; i < 100 && (n = threads_named(name)) != want; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return n;
}

// a VA-API decoder's sync thread is found by its name while the decoder
// lives, and ends with it: the check after a hang (none left) means
// something only where the name is there to be found
static void test_sync_thread_named()
{
    std::string err;
    auto d = make_vaapi_decoder(&err, VideoRange::Auto);
    if (!d) {
        std::printf("sync thread name: %s: skipped\n", err.c_str());
        return;
    }
    CHECK(wait_threads_named("urdpc-va-sync", 1) == 1);
    d.reset();
    CHECK(wait_threads_named("urdpc-va-sync", 0) == 0);
    std::printf("sync thread name: found, gone with its decoder\n");
}

// nvidia-vaapi-driver's render node (URDPC_VA_DEVICE takes it) as the
// platform's decoder (no NVDEC): a stream decodes the same as in software,
// whether the driver hangs (then another decoder takes over at the first
// picture, within the deadline) or works; after a hang the node is not
// opened again
static void test_hanging_driver()
{
    std::string node;
    for (int i = 128; i < 192 && node.empty(); i++) {
        const std::string path = "/dev/dri/renderD" + std::to_string(i);
        if (access(path.c_str(), R_OK | W_OK) != 0)
            continue;
        dectest::set_env("URDPC_VA_DEVICE", path.c_str());
        std::string err;
        auto d = make_vaapi_decoder(&err, VideoRange::Auto);
        if (d && d->name().find("VA-API NVDEC driver") != std::string::npos)
            node = path;
    }
    if (node.empty()) {
        dectest::unset_env("URDPC_VA_DEVICE");
        std::printf("nvidia-vaapi-driver: none here: skipped\n");
        return;
    }
    dectest::set_env("URDPC_VA_DEVICE", node.c_str());
    dectest::set_env("URDPC_NO_NVDEC", "1");
    std::string err;
    auto d = make_video_decoder(DecoderChoice::Auto, VideoRange::Auto, &err);
    CHECK(d && d->name().find("VA-API NVDEC driver") != std::string::npos);
    CHECK(wait_threads_named("urdpc-va-sync", 1) == 1);  // the one to be cancelled
    if (d) {
        std::printf("%s\n", d->name().c_str());
        const auto t0 = std::chrono::steady_clock::now();
        dectest::compare(*d, "h264/high_200x120.h264");
        const auto s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0);
        std::printf("  in %d s, then %s\n", static_cast<int>(s.count()), d->name().c_str());
        CHECK(s.count() < 10);
        if (d->name().find("VA-API") == std::string::npos) {  // it hung
            auto again = make_vaapi_decoder(&err, VideoRange::Auto);
            CHECK(!again && err.find("hung") != std::string::npos);
            std::printf("  then: %s\n", err.c_str());
            // the thread stuck in vaSyncSurface was cancelled: none left
            const int left = wait_threads_named("urdpc-va-sync", 0);
            std::printf("  sync threads left: %d\n", left);
            CHECK(left == 0);
        }
    }
    dectest::unset_env("URDPC_NO_NVDEC");
    dectest::unset_env("URDPC_VA_DEVICE");
}

// an NVDEC decoder whose work never ends (URDPC_TEST_NVDEC_HANG, as a
// driver call that never returns) as the platform's (no VA-API): it gives
// up at the deadline, the software decoder takes over at the first picture
// and decodes the same; NVDEC is refused from then on, its thread left in
// the call (not cancelled). Last: NVDEC is gone for the process after it.
static void test_hanging_nvdec()
{
    dectest::set_env("URDPC_TEST_NVDEC_HANG", "1");
    dectest::set_env("URDPC_NO_VAAPI", "1");
    std::string err;
    const int others = threads_named("urdpc-nvdec");  // of NVDEC decoders still alive
    auto d = make_video_decoder(DecoderChoice::Auto, VideoRange::Auto, &err);
    CHECK(d && d->name().find("NVDEC") == 0);
    CHECK(wait_threads_named("urdpc-nvdec", others + 1) == others + 1);
    if (d) {
        const auto t0 = std::chrono::steady_clock::now();
        dectest::compare(*d, "h264/high_200x120.h264");
        const auto s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0);
        std::printf("NVDEC made to hang: in %d s, then %s\n", static_cast<int>(s.count()), d->name().c_str());
        CHECK(s.count() < 10);
        CHECK(d->name().find("NVDEC") == std::string::npos);
        auto again = make_nvdec_decoder(&err, VideoRange::Auto);
        CHECK(!again && err.find("hung") != std::string::npos);
        std::printf("  then: %s\n", err.c_str());
        // the stuck thread stays: CUDA's locks are not left to a cancelled one
        CHECK(threads_named("urdpc-nvdec") == others + 1);
    }
    dectest::unset_env("URDPC_NO_VAAPI");
    dectest::unset_env("URDPC_TEST_NVDEC_HANG");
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
    test_sync_thread_named();
    test_hanging_driver();
    if (nv)
        test_hanging_nvdec();
    return test::result();
}
