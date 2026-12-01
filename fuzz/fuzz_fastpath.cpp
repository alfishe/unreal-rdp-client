// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/fastpath.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    const ByteView b(data, size);
    FastPathParser p;
    std::vector<FastPathUpdate> out;
    p.parse(b, &out);
    std::vector<uint8_t> bgra;
    for (auto s : {parse_new_pointer(b), parse_large_pointer(b), parse_color_pointer(b, 24)})
        if (s)
            decode_pointer(*s, &bgra);
    return 0;
}
