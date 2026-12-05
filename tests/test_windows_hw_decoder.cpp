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

// the shared device lost (reset by Windows, here taken for lost): the
// decoder on it says it hangs, make_video_decoder's wrapper hands over to a
// decoder on a new shared device, which decodes the same
void test_device_lost()
{
    d3d11::set_gpu_pictures(true);
    std::string err;
    const d3d11::Device* first = d3d11::shared_device(&err);
    CHECK(first != nullptr);
    auto direct = make_d3d11va_decoder(&err, VideoRange::Auto);
    auto d = make_video_decoder(DecoderChoice::Hardware, VideoRange::Auto, &err);
    CHECK(direct && d && d->name().find("D3D11VA") == 0);
    if (!first || !direct || !d) {
        d3d11::set_gpu_pictures(false);
        return;
    }
    CHECK(!direct->hung());
    d3d11::test_lose(*first);
    CHECK(direct->hung());
    const Bytes s = dectest::read_file("h264/high_200x120.h264");
    DecodedPicture p;
    CHECK(!direct->decode(split_access_units(s).front(), &p) && !p);
    const int before = g_gpu_pictures;
    ReadBack r;
    r.d = std::move(d);
    CHECK(dectest::compare(r, "h264/high_200x120.h264") > 0);
    const d3d11::Device* second = d3d11::shared_device(&err);
    std::printf("device lost: then %s, %d pictures on the new device\n", r.name().c_str(),
                g_gpu_pictures - before);
    CHECK(second != nullptr && second != first && !d3d11::lost(*second));
    CHECK(r.name().find("D3D11VA") == 0);  // a new hardware decoder
    CHECK(g_gpu_pictures - before > 10);
    // a picture of the new device is not taken for one of the lost
    if (second) {
        auto again = make_d3d11va_decoder(&err, VideoRange::Auto);
        DecodedPicture q;
        for (const Bytes& au : split_access_units(s))
            if (again && again->decode(au, &q) && q)
                break;
        CHECK(q && q.kind == DecodedPicture::Kind::D3D11);
        if (q && q.kind == DecodedPicture::Kind::D3D11) {
            auto* tex = static_cast<const d3d11::Picture*>(q.handle.get())->texture.Get();
            CHECK(d3d11::made_on(tex, second->dev.Get()));
            CHECK(!d3d11::made_on(tex, first->dev.Get()));
        }
    }
    d3d11::set_gpu_pictures(false);
}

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
    test_device_lost();  // last: the first shared device is gone after it
    return test::result();
}
