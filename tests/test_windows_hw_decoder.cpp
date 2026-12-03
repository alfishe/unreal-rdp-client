// SPDX-License-Identifier: GPL-3.0-or-later
// Windows' hardware decoder (D3D11VA, app/d3d11va_decoder.cpp) against
// OpenH264 on the test streams (decoder_compare.h), both ways it hands
// pictures out: copied into memory, and on the GPU for the D3D11 presenter
// (d3d11::gpu_pictures(): textures of the shared device, read back here).
// Exits 77 (skipped) where the GPU does not decode H.264 this way.
#include "app/d3d11_device.h"
#include "app/d3d11va_decoder.h"
#include "decoder_compare.h"

using namespace urdpc;
using dectest::try_decoder;

namespace {

int g_gpu_pictures = 0;

// the decoder's GPU pictures, read back for the comparison
struct ReadBack : VideoDecoder
{
    std::unique_ptr<VideoDecoder> d;
    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        DecodedPicture p;
        const bool ok = d->decode(annexb, &p);
        *out = {};
        if (p) {
            CHECK(p.kind == DecodedPicture::Kind::D3D11);
            g_gpu_pictures += p.kind == DecodedPicture::Kind::D3D11;
            *out = d3d11::in_memory(p);
            CHECK(out->kind == DecodedPicture::Kind::I420);
        }
        return ok;
    }
    std::string name() const override { return d->name() + ", pictures on the GPU"; }
};

}  // namespace

int main()
{
    // off for A/B: the software decoder decodes
    dectest::set_env("URDPC_NO_D3D11VA", "1");
    std::string err;
    CHECK(!make_d3d11va_decoder(&err, VideoRange::Auto) && !err.empty());
    CHECK(!make_platform_decoder(&err));
    dectest::unset_env("URDPC_NO_D3D11VA");
    if (!try_decoder("D3D11VA", [](std::string* e) { return make_d3d11va_decoder(e, VideoRange::Auto); }))
        return test::result() ? test::result() : 77;
    auto p = make_platform_decoder(&err);
    CHECK(p && p->name().find("D3D11VA") == 0);
    // pictures on the GPU: the same
    d3d11::set_gpu_pictures(true);
    try_decoder("D3D11VA on the GPU", [](std::string* e) -> std::unique_ptr<VideoDecoder> {
        auto d = make_d3d11va_decoder(e, VideoRange::Auto);
        if (!d)
            return nullptr;
        auto r = std::make_unique<ReadBack>();
        r->d = std::move(d);
        return r;
    });
    d3d11::set_gpu_pictures(false);
    std::printf("%d pictures on the GPU\n", g_gpu_pictures);
    CHECK(g_gpu_pictures > 100);
    return test::result();
}
