// SPDX-License-Identifier: GPL-3.0-or-later
// The VideoToolbox decoder on a real stream: 64x48, three frames (IDR, P,
// IDR), left half RGB E04020, right half 3080C0, made with
//   ffmpeg -f lavfi -i "color=c=0x3080C0:s=64x48:r=10,format=yuv420p"
//          -vf "drawbox=x=0:y=0:w=32:h=48:color=0xE04020:t=fill" -frames:v 3
//          -c:v libx264 -profile:v baseline -preset ultrafast -tune zerolatency
//          -x264-params aud=1:keyint=2 -f h264 s.h264
// The expected samples are what ffmpeg's own decoder gives.
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>

#include <set>

#include <cstdlib>

#include "app/video_decoder.h"
#include "check.h"
#include "codec/h264.h"

using namespace urdpc;

static const char* kStream =
    "000000010910000000016742c00ada11ec0440000003004000000523c489a80000000168ce0fc80000010605ffff4ddc"
    "45e9bde6d948b7962cd820d923eeef78323634202d20636f7265203136352072333232322062333536303561202d2048"
    "2e3236342f4d5045472d342041564320636f646563202d20436f70796c65667420323030332d32303235202d20687474"
    "703a2f2f7777772e766964656f6c616e2e6f72672f783236342e68746d6c202d206f7074696f6e733a2063616261633d"
    "30207265663d31206465626c6f636b3d303a303a3020616e616c7973653d303a30206d653d646961207375626d653d30"
    "207073793d31207073795f72643d312e30303a302e3030206d697865645f7265663d30206d655f72616e67653d313620"
    "6368726f6d615f6d653d31207472656c6c69733d30203878386463743d302063716d3d3020646561647a6f6e653d3231"
    "2c313120666173745f70736b69703d31206368726f6d615f71705f6f66667365743d3020746872656164733d31206c6f"
    "6f6b61686561645f746872656164733d3120736c696365645f746872656164733d30206e723d3020646563696d617465"
    "3d3120696e7465726c616365643d3020626c757261795f636f6d7061743d3020636f6e73747261696e65645f696e7472"
    "613d3020626672616d65733d3020776569676874703d30206b6579696e743d32206b6579696e745f6d696e3d31207363"
    "656e656375743d3020696e7472615f726566726573683d302072633d637266206d62747265653d30206372663d32332e"
    "302071636f6d703d302e36302071706d696e3d302071706d61783d3639207170737465703d342069705f726174696f3d"
    "312e34302061713d3000800000016588843a118a000207b1c00040f63800084949c4628018e000213d1c00043d64ebae"
    "9ebaeba7af000000010930000001419a2013a1b0000000010910000000016742c00ada11ec0440000003004000000523"
    "c489a80000000168ce0fc800000165888203284628000876c700010eb8e00023c527118a00020111c000481a38000980"
    "c9d75d3d75d74f5e";

// Access units, split at the access unit delimiters.
static std::vector<Bytes> access_units(const Bytes& s)
{
    std::vector<Bytes> aus;
    for (const auto& u : split_annexb(s)) {
        if ((u[0] & 0x1F) == kNalAud || aus.empty())
            aus.emplace_back();
        const uint8_t sc[4] = {0, 0, 0, 1};
        aus.back().insert(aus.back().end(), sc, sc + 4);
        aus.back().insert(aus.back().end(), u.begin(), u.end());
    }
    return aus;
}

static bool near(int a, int b) { return std::abs(a - b) <= 2; }

static void check_picture(const DecodedPicture& p)
{
    CHECK(p.kind == DecodedPicture::Kind::CVPixelBuffer && p.width == 64 && p.height == 48);
    if (!p)
        return;
    auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
    // untagged: full range, as RDP has it
    CHECK(CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange && p.full_range);
    CHECK(CVPixelBufferGetIOSurface(pb) != nullptr);  // what the Metal renderer wraps
    CHECK(p.surface != 0 && p.surface == IOSurfaceGetID(CVPixelBufferGetIOSurface(pb)));  // texture cache key
    CHECK(CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    const auto* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const auto* uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    CHECK(near(y[10 * ys + 5], 109) && near(y[10 * ys + 50], 112));
    CHECK(near(uv[5 * uvs + 4], 90) && near(uv[5 * uvs + 5], 201));
    CHECK(near(uv[5 * uvs + 50], 168) && near(uv[5 * uvs + 51], 88));
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}

static void test_decode()
{
    const auto aus = access_units(test::from_hex(kStream));
    CHECK_EQ(aus.size(), 3u);
    std::string err;
    auto d = make_platform_decoder(&err);
    CHECK(d != nullptr);
    if (!d || aus.size() != 3)
        return;
    CHECK(d->name() == "VideoToolbox");
    // nothing before parameter sets: the P frame alone cannot be decoded
    DecodedPicture p;
    CHECK(!d->decode(aus[1], &p) && !p);
    for (const auto& au : aus) {
        CHECK(d->decode(au, &p));
        check_picture(p);
    }
    // released pictures go back to the pool: their surfaces come again,
    // which is what lets the renderer keep its textures
    std::set<uint64_t> surfaces;
    for (int i = 0; i < 40; i++) {
        CHECK(d->decode(aus[0], &p));
        surfaces.insert(p.surface);
        p = {};
    }
    CHECK(surfaces.size() < 10);
    // garbage: an error, no picture; the next IDR recovers
    CHECK(!d->decode(test::from_hex("ffffffff"), &p) && !p);
    CHECK(d->decode(aus[2], &p));
    check_picture(p);
    // parameter sets only: no error, nothing to show
    Bytes ps;
    for (const auto& u : split_annexb(aus[0])) {
        const uint8_t t = u[0] & 0x1F;
        if (t == kNalSps || t == kNalPps) {
            const uint8_t sc[4] = {0, 0, 0, 1};
            ps.insert(ps.end(), sc, sc + 4);
            ps.insert(ps.end(), u.begin(), u.end());
        }
    }
    CHECK(d->decode(ps, &p) && !p);
    // pictures stay valid after the decoder is gone
    CHECK(d->decode(aus[0], &p));
    d.reset();
    check_picture(p);
}

// One IDR picture, 128x96 (big enough for the hardware decoder, which
// reads the range from the SPS alone), Y 10 on the left half and 245 on the
// right, grey chroma, made from raw YUV with
//   ffmpeg -f rawvideo -pix_fmt yuv420p -s 128x96 -i raw.yuv -frames:v 1
//          -c:v libx264 -profile:v baseline -preset ultrafast -qp 4
//          -x264-params fullrange=on|off:colormatrix=bt709:... (or none)
//          -bsf:v filter_units=remove_types=6 -f h264 s.h264
// so the VUI says full range, limited range, or nothing. Y outside 16..235
// shows any conversion: limited to full would make 10 and 245 0 and 255.
static const char* kTaggedFull =
    "000000016742c00ada08369b808680a0000003002000000641e244d40000000168ce016f200000016588843a24c28000f4fc93c9c9c9"
    "090a0003d1d242727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d78";
static const char* kTaggedLimited =
    "000000016742c00ada08369a808080a0000003002000000641e244d40000000168ce016f200000016588843a24c28000f4fc93c9c9c9"
    "090a0003d1d242727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d78";
static const char* kUntagged =
    "000000016742c00ada083684000003000400000300c83c489a800000000168ce016f200000016588843a24c28000f4fc93c9c9c9090a"
    "0003d1d242727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d78";

// the same, full range, tagged colormatrix=smpte170m (BT.601)
static const char* kTagged601 =
    "000000016742c00ada08369b80808320000003002000000641e244d40000000168ce016f200000016588843a24c28000f4fc93c9c9c9"
    "090a0003d1d242727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d78";

// The picture's matrix: the stream's, BT.709 where it says none (the decoder
// alone guesses BT.601 for a picture this small), from the SPS: no
// attachment set per frame.
static void check_matrix(const char* stream, bool want_601)
{
    auto d = make_platform_decoder(nullptr);
    DecodedPicture p;
    CHECK(d && d->decode(test::from_hex(stream), &p) && p);
    if (!p)
        return;
    CHECK(p.bt601 == want_601 && p.tags == DecodedPicture::Tags::Matrix);
    CFDictionaryRef all = CVBufferCopyAttachments(static_cast<CVPixelBufferRef>(p.handle.get()),
                                                  kCVAttachmentMode_ShouldPropagate);
    CHECK(all != nullptr);
    if (!all)
        return;
    const void* m = CFDictionaryGetValue(all, kCVImageBufferYCbCrMatrixKey);
    CHECK(m && CFEqual(m, want_601 ? kCVImageBufferYCbCrMatrix_ITU_R_601_4 : kCVImageBufferYCbCrMatrix_ITU_R_709_2));
    CFRelease(all);
}

static void test_matrix()
{
    check_matrix(kTagged601, true);
    check_matrix(kTaggedFull, false);
    check_matrix(kUntagged, false);
}

// The picture's range, and its values as coded: the decoder converts nothing
// whatever the range, it only says which one the values are in.
static void check_range(const char* stream, VideoRange mode, bool want_full)
{
    auto d = make_platform_decoder(nullptr, mode);
    DecodedPicture p;
    CHECK(d && d->decode(test::from_hex(stream), &p) && p);
    if (!p)
        return;
    auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
    CHECK_EQ(p.full_range, want_full);
    CHECK(CVPixelBufferGetPixelFormatType(pb) == (want_full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                                            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange));
    CHECK(CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    const auto* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    CHECK(near(y[48 * ys + 5], 10) && near(y[48 * ys + 122], 245));
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}

static void test_range()
{
    // auto: the stream's tag, full without one
    check_range(kTaggedFull, VideoRange::Auto, true);
    check_range(kTaggedLimited, VideoRange::Auto, false);
    check_range(kUntagged, VideoRange::Auto, true);
    // --video-range: whatever the stream says
    for (const char* s : {kTaggedFull, kTaggedLimited, kUntagged}) {
        check_range(s, VideoRange::Full, true);
        check_range(s, VideoRange::Limited, false);
    }
}

int main()
{
    test_decode();
    test_range();
    test_matrix();
    return test::result();
}
