// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/dvc.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    DvcClient::Handlers h;
    h.on_create = [](uint32_t, const std::string&) { return true; };
    h.on_data = [](uint32_t, ByteView) {};
    h.on_close = [](uint32_t) {};
    DvcClient d(h, 1 << 20);
    std::vector<Bytes> rep;
    // input: sequence of [len u8][message]
    size_t off = 0;
    while (off < size) {
        const size_t n = std::min<size_t>(size - off - 1, data[off]);
        if (!d.on_message(ByteView(data + off + 1, n), &rep))
            break;
        off += 1 + n;
    }
    return 0;
}
