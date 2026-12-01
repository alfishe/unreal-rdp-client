// SPDX-License-Identifier: GPL-3.0-or-later
// FFmpeg's decoder (app/lavc_decoder.cpp, the urdpc-lavc library) against
// OpenH264 on the test streams (decoder_compare.h), with and without slice
// threads; that the software choice takes it, URDPC_NO_LAVC turns it off,
// and its pictures outlive the decoder. Where the build has the library
// (URDPC_LAVC_BUILT) it must load; elsewhere the test is skipped (77).
#include "app/lavc_decoder.h"
#include "decoder_compare.h"

using namespace urdpc;

int main()
{
    std::string err;
    auto probe = make_lavc_decoder(&err);
#ifdef URDPC_LAVC_BUILT
    CHECK(probe != nullptr);
#endif
    if (!probe) {
        std::printf("FFmpeg: %s: skipped\n", err.c_str());
        return 77;
    }
    set_software_surfaces(false);  // I420, so the pictures compare
    dectest::try_decoder("FFmpeg", [](std::string* e) { return make_lavc_decoder(e); });
    dectest::set_env("URDPC_LAVC_THREADS", "1");
    dectest::try_decoder("FFmpeg, one thread", [](std::string* e) { return make_lavc_decoder(e); });
    dectest::unset_env("URDPC_LAVC_THREADS");

    // a picture held after its decoder is gone (the presenter holds it)
    {
        auto d = make_lavc_decoder(&err);
        DecodedPicture keep;
        for (const Bytes& au : split_access_units(dectest::read_file("h264/high_200x120.h264"))) {
            DecodedPicture p;
            CHECK(d->decode(au, &p));
            if (p)
                keep = p;
        }
        d.reset();
        CHECK(keep && keep.planar() && keep.width == 200);
        uint32_t sum = 0;
        for (uint32_t y = 0; keep.planar() && y < keep.height; y++)
            sum += keep.planar()->plane[0][static_cast<size_t>(y) * keep.planar()->stride[0]];
        CHECK(sum > 0);
    }
    // damaged input: refused, and the next IDR picture recovers
    {
        auto d = make_lavc_decoder(&err);
        const auto aus = split_access_units(dectest::read_file("h264/high_200x120.h264"));
        DecodedPicture p;
        Bytes junk = {0, 0, 0, 1, 0x65, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x13, 0x37};
        (void)d->decode(junk, &p);
        int pictures = 0;
        for (const Bytes& au : aus) {
            if (d->decode(au, &p) && p)
                pictures++;
        }
        CHECK(pictures > 0);
    }

    // the software choice: FFmpeg's, OpenH264 with URDPC_NO_LAVC
    auto sw = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    CHECK(sw && sw->name().find("FFmpeg") == 0);
    dectest::set_env("URDPC_NO_LAVC", "1");
    sw = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    CHECK(sw && sw->name().find("OpenH264") == 0);
    dectest::unset_env("URDPC_NO_LAVC");
    auto c = make_video_decoder(DecoderChoice::SoftwareC, VideoRange::Auto, &err);
    CHECK(c && c->name().find("OpenH264") == 0);
    return test::result();
}
