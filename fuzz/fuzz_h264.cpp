// SPDX-License-Identifier: GPL-3.0-or-later
// Annex B splitting and the AVCC conversion: every unit must lie inside the
// input, the output must be the units with 4-byte lengths. The SPS reader
// sees the input as one SPS and every unit; a cut SPS gives no answer or the
// same one; one with its range set says it.
#include "codec/h264.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    const ByteView in(data, size);
    const auto units = split_annexb(in);
    for (const auto& u : units)
        if (u.empty() || u.data() < data || u.data() + u.size() > data + size || u.back() == 0)
            __builtin_trap();
    std::vector<uint8_t> sps(data, data + size);
    if (!sps.empty())
        sps[0] = (sps[0] & 0xE0) | kNalSps;
    const auto full = sps_full_range(sps);
    const auto cut = sps_full_range(ByteView(sps).first(sps.size() / 2));
    if (cut && cut != full)
        __builtin_trap();
    for (const auto& u : units)
        (void)sps_full_range(u);
    // the SPS with a range set says that range, and setting it again changes
    // nothing
    for (const bool f : {true, false}) {
        const Bytes t = sps_with_full_range(sps, f);
        if (!t.empty() && (sps_full_range(t) != f || sps_with_full_range(t, f) != t))
            __builtin_trap();
    }
    AvccAccessUnit au;
    if (annexb_to_avcc(in, &au) != !units.empty())
        __builtin_trap();
    size_t off = 0;
    while (off < au.data.size()) {
        if (au.data.size() - off < 4)
            __builtin_trap();
        const size_t len = size_t{au.data[off]} << 24 | size_t{au.data[off + 1]} << 16 |
                           size_t{au.data[off + 2]} << 8 | au.data[off + 3];
        off += 4;
        if (len == 0 || len > au.data.size() - off)
            __builtin_trap();
        const uint8_t type = au.data[off] & 0x1F;
        if (type == kNalSps || type == kNalPps || type == kNalAud)
            __builtin_trap();
        off += len;
    }
    return 0;
}
