// SPDX-License-Identifier: GPL-3.0-or-later
// The CPU codecs on untrusted bitmaps: byte 0 picks the codec, bytes 1-2
// the bitmap's size (1..64 each), the rest is the bitmap. ClearCodec and
// progressive get two bitmaps (split at byte 3's share of the data) through
// one decoder, so the caches and tiles of the first meet the second. Plus
// round trips of the encoders the tests use.
#include <cstdlib>
#include <cstring>
#include <string>

#include "codec/canvas.h"
#include "codec/clear.h"
#include "codec/nscodec.h"
#include "codec/planar.h"
#include "codec/progressive.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    if (size < 4)
        return 0;
    const uint8_t which = data[0] % 5;
    const uint32_t w = data[1] % 64 + 1, h = data[2] % 64 + 1;
    const size_t split = data[3] * (size - 4) / 255;
    const ByteView all(data + 4, size - 4);
    const ByteView first = all.subspan(0, split), second = all.subspan(split);
    std::string err;
    Image im;
    switch (which) {
    case 0:
        if (decode_planar(all, w, h, &im) && (im.width != w || im.height != h || im.px.size() != size_t{w} * h * 4))
            std::abort();
        break;
    case 1:
        if (decode_nscodec(all, w, h, &im) && (im.width != w || im.height != h || im.px.size() != size_t{w} * h * 4))
            std::abort();
        break;
    case 2: {
        ClearDecoder d;
        for (ByteView b : {first, second}) {
            Image io(w, h);
            d.decode(b, &io, &err);
            if (io.px.size() != size_t{w} * h * 4)
                std::abort();
        }
        break;
    }
    case 3: {
        ProgressiveDecoder d;
        Canvas c(w * 2, h * 2);  // up to 2 x 2 tiles
        d.decode(1, first, &c, &err);
        d.decode(1, second, &c, &err);
        break;
    }
    case 4: {
        // RLGR1 and the planar RLE: encoded and decoded back the same
        std::vector<int16_t> v(all.size() / 2);
        for (size_t i = 0; i < v.size(); ++i) {
            int16_t x;
            std::memcpy(&x, all.data() + 2 * i, 2);
            v[i] = x == -32768 ? 0 : x;  // magnitudes up to 32767
        }
        std::vector<int16_t> back(v.size(), 1);
        if (!rfx::rlgr1_decode(rfx::rlgr1_encode(v.data(), v.size()), back.data(), back.size()) || back != v)
            std::abort();
        if (!all.empty()) {
            const uint32_t pw = static_cast<uint32_t>(std::min<size_t>(all.size(), w));
            const uint32_t ph = static_cast<uint32_t>(all.size() / pw);
            Bytes planes{0x30};  // RLE, no alpha
            for (int k = 0; k < 3; ++k) {
                const Bytes p = planar_rle_plane(all.data(), pw, ph);
                planes.insert(planes.end(), p.begin(), p.end());
            }
            if (!decode_planar(planes, pw, ph, &im))
                std::abort();
            for (uint32_t i = 0; i < pw * ph; ++i)
                if (im.px[i * 4 + 2] != all[i])
                    std::abort();
        }
        break;
    }
    }
    return 0;
}
