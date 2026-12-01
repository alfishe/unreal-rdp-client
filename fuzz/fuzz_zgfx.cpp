// SPDX-License-Identifier: GPL-3.0-or-later
// Decoder robustness plus an encoder/decoder round trip on the same input.
#include <cstdlib>
#include <cstring>

#include "proto/zgfx.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    const ByteView b(data, size);
    ZgfxDecoder d(1 << 22);
    Bytes out;
    d.decompress(b, &out);

    ZgfxEncoder enc;
    ZgfxDecoder dec;
    Bytes back;
    for (int i = 0; i < 2; i++) {  // second pass hits the shared history
        if (!dec.decompress(enc.compress(b), &back) || back.size() != size ||
            (size && std::memcmp(back.data(), data, size) != 0))
            std::abort();
    }
    return 0;
}
