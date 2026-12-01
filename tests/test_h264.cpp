// SPDX-License-Identifier: GPL-3.0-or-later
#include <climits>
#include <optional>

#include "check.h"
#include "codec/h264.h"

using namespace urdpc;

static std::vector<Bytes> split(const char* hex)
{
    const Bytes in = test::from_hex(hex);
    std::vector<Bytes> r;
    for (const auto& u : split_annexb(in))
        r.emplace_back(u.begin(), u.end());
    return r;
}

static void test_split()
{
    // 4-byte and 3-byte start codes
    auto u = split("00000001 6742 000001 68ce 00000001 6588 84");
    CHECK(u.size() == 3 && u[0] == test::from_hex("6742") && u[1] == test::from_hex("68ce") &&
          u[2] == test::from_hex("658884"));
    // leading garbage before the first start code is not a unit
    u = split("ffee 000001 41aa");
    CHECK(u.size() == 1 && u[0] == test::from_hex("41aa"));
    // trailing zeros are dropped, also before the next start code
    u = split("000001 41aa 0000 000001 41bb 000000");
    CHECK(u.size() == 2 && u[0] == test::from_hex("41aa") && u[1] == test::from_hex("41bb"));
    // empty units are skipped
    u = split("000001 000001 00000001 41cc");
    CHECK(u.size() == 1 && u[0] == test::from_hex("41cc"));
    // no start code at all, or too short
    CHECK(split("41aabbcc").empty());
    CHECK(split("").empty());
    CHECK(split("0000").empty());
    CHECK(split("000001").empty());
    // a start code at the very end
    u = split("000001 41 000001");
    CHECK(u.size() == 1 && u[0] == test::from_hex("41"));
    // 00 00 02 and 00 00 03 are not start codes (emulation prevention)
    u = split("000001 41 000003 01 000002");
    CHECK(u.size() == 1 && u[0] == test::from_hex("41 000003 01 000002"));
    // the skip-ahead: a start code right after a byte > 1, at every offset
    for (int pad = 0; pad < 5; pad++) {
        Bytes in(static_cast<size_t>(pad), 0x77);
        const Bytes tail = test::from_hex("000001 4199");
        in.insert(in.end(), tail.begin(), tail.end());
        const auto v = split_annexb(in);
        CHECK(v.size() == 1 && Bytes(v[0].begin(), v[0].end()) == test::from_hex("4199"));
    }
    // start codes overlapping zero runs: 00 00 00 00 01
    u = split("41 00000000 01 42");
    CHECK(u.size() == 1 && u[0] == test::from_hex("42"));  // nothing before the first start code
    u = split("000001 41 00000000 01 42");
    CHECK(u.size() == 2 && u[0] == test::from_hex("41") && u[1] == test::from_hex("42"));
}

// the byte by byte scan split_annexb had before its memchr one: both must cut alike
static std::vector<std::pair<size_t, size_t>> split_reference(const Bytes& in)
{
    std::vector<std::pair<size_t, size_t>> units;  // offset, size
    const size_t n = in.size();
    size_t start = SIZE_MAX;
    auto finish = [&](size_t end) {
        if (start == SIZE_MAX)
            return;
        while (end > start && in[end - 1] == 0)
            end--;
        if (end > start)
            units.emplace_back(start, end - start);
    };
    for (size_t i = 0; i + 3 <= n;) {
        if (in[i] == 0 && in[i + 1] == 0 && in[i + 2] == 1) {
            finish(i);
            i += 3;
            start = i;
        } else {
            i++;
        }
    }
    finish(n);
    return units;
}

static void test_split_like_reference()
{
    // bytes mostly 00 and 01 (start codes, zero runs, 00 00 00 01, back to back), some others
    uint32_t seed = 12345;
    auto next = [&] {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    int differ = 0;
    for (int t = 0; t < 2000; t++) {
        Bytes in(next() % 64);
        for (auto& b : in) {
            const uint32_t r = next() % 8;
            b = static_cast<uint8_t>(r < 4 ? 0 : r < 6 ? 1 : r == 6 ? 3 : next() & 0xFF);
        }
        std::vector<std::pair<size_t, size_t>> got;
        for (const ByteView u : split_annexb(in))
            got.emplace_back(static_cast<size_t>(u.data() - in.data()), u.size());
        differ += got != split_reference(in);
    }
    CHECK(differ == 0);
}

static void test_avcc()
{
    AvccAccessUnit au;
    const Bytes in = test::from_hex("00000001 0910 00000001 6742c01f 00000001 68ce3c80 00000001 06050102 "
                                    "00000001 65888400 33");
    CHECK(annexb_to_avcc(in, &au));
    CHECK(au.idr);
    CHECK(Bytes(au.sps.begin(), au.sps.end()) == test::from_hex("6742c01f"));
    CHECK(Bytes(au.pps.begin(), au.pps.end()) == test::from_hex("68ce3c80"));
    // the delimiter and the parameter sets are left out, the rest is length-prefixed
    CHECK_BYTES(au.data, test::from_hex("00000004 06050102 00000005 6588840033"));
    // a P frame without parameter sets
    const Bytes p = test::from_hex("000001 419a 000001 01ff");  // the views point into the input
    CHECK(annexb_to_avcc(p, &au));
    CHECK(!au.idr && au.sps.empty() && au.pps.empty());
    CHECK_BYTES(au.data, test::from_hex("00000002 419a 00000002 01ff"));
    // the last SPS and PPS win
    const Bytes ps = test::from_hex("000001 6701 000001 6702 000001 6801 000001 6802");
    CHECK(annexb_to_avcc(ps, &au));
    CHECK(au.sps.size() == 2 && au.sps[1] == 0x02 && au.pps.size() == 2 && au.pps[1] == 0x02 && au.data.empty());
    // nal_ref_idc and the forbidden bit do not change the type
    const Bytes ref = test::from_hex("000001 25aa 000001 e7bb 000001 0801");
    CHECK(annexb_to_avcc(ref, &au));
    CHECK(au.idr && au.sps.size() == 2 && au.pps.size() == 2);
    CHECK_BYTES(au.data, test::from_hex("00000002 25aa"));
    // nothing in it: false, and the output is cleared
    au.idr = true;
    CHECK(!annexb_to_avcc(test::from_hex("ffff"), &au));
    CHECK(!au.idr && au.data.empty() && au.sps.empty());
    // a long unit: the length is big-endian over 4 bytes
    Bytes big = test::from_hex("000001 41");
    big.resize(3 + 0x10200, 0x55);
    CHECK(annexb_to_avcc(big, &au));
    CHECK(au.data.size() == 4 + 0x10200 && au.data[0] == 0 && au.data[1] == 1 && au.data[2] == 2 &&
          au.data[3] == 0);
}

// SPS bits written by hand, for what encoders rarely make
struct Bits
{
    Bytes out{0x67};
    int n = 0;
    void bit(uint32_t b)
    {
        if (n % 8 == 0)
            out.push_back(0);
        out.back() |= static_cast<uint8_t>((b & 1) << (7 - n % 8));
        n++;
    }
    void bits(uint32_t v, int k)
    {
        while (k-- > 0)
            bit(v >> k);
    }
    void ue(uint32_t v)
    {
        const uint64_t x = uint64_t{v} + 1;
        int len = 0;
        while ((x >> len) > 1)
            len++;
        bits(0, len);
        bits(static_cast<uint32_t>(x), len + 1);
    }
    void se(int32_t v) { ue(v > 0 ? 2 * static_cast<uint32_t>(v) - 1 : 2 * static_cast<uint32_t>(-v)); }
};

// baseline, pic_order_cnt_type 1 with `cycle` offsets, then a VUI whose
// video signal type says full range
static Bytes sps_poc1(uint32_t cycle)
{
    Bits b;
    b.bits(66, 8);
    b.bits(0xC00A, 16);
    b.ue(0);
    b.ue(0);
    b.ue(1);  // pic_order_cnt_type
    b.bit(0);
    b.se(-2);
    b.se(3);
    b.ue(cycle);
    for (uint32_t i = 0; i < cycle; i++)
        b.se(static_cast<int32_t>(i) - 1);
    b.ue(1);
    b.bit(0);
    b.ue(3);
    b.ue(2);
    b.bit(1);  // frame_mbs_only
    b.bit(1);
    b.bit(0);  // no cropping
    b.bit(1);  // VUI
    b.bit(1);  // aspect ratio: Extended_SAR
    b.bits(255, 8);
    b.bits(0x00070005, 32);
    b.bit(0);  // no overscan info
    b.bit(1);  // video signal type
    b.bits(5, 3);
    b.bit(1);  // full range
    b.bit(1);  // rbsp_stop_one_bit
    return b.out;
}

// High, one 4x4 scaling list whose first delta_scale is `delta` (valid:
// -128..127; the reader must survive any), then the rest plain and a VUI
// that says limited range
static Bytes sps_scaling(int32_t delta)
{
    Bits b;
    b.bits(100, 8);
    b.bits(0x000A, 16);
    b.ue(0);
    b.ue(1);  // chroma_format_idc
    b.ue(0);
    b.ue(0);
    b.bit(0);
    b.bit(1);  // seq_scaling_matrix_present_flag
    b.bit(1);  // list 0 present
    b.se(delta);
    for (int j = 1; j < 16; j++)
        b.se(0);
    b.bits(0, 7);  // lists 1..7 absent
    b.ue(0);
    b.ue(2);  // pic_order_cnt_type 2
    b.ue(1);
    b.bit(0);
    b.ue(3);
    b.ue(2);
    b.bit(1);
    b.bit(1);
    b.bit(0);
    b.bit(1);  // VUI
    b.bit(0);
    b.bit(0);
    b.bit(1);  // video signal type
    b.bits(5, 3);
    b.bit(0);  // limited range
    b.bit(1);
    return b.out;
}

// baseline, pic_order_cnt_type 2, no VUI; with `vui`, the VUI a full range
// tag adds (signal type only); `junk`: a bit after the SPS's last field
static Bytes sps_novui(bool vui, bool junk = false)
{
    Bits b;
    b.bits(66, 8);
    b.bits(0xC00A, 16);
    b.ue(0);
    b.ue(0);
    b.ue(2);
    b.ue(1);
    b.bit(0);
    b.ue(7);
    b.ue(5);
    b.bit(1);
    b.bit(1);
    b.bit(0);
    b.bit(vui);
    if (vui) {
        b.bits(0, 2);  // aspect ratio, overscan
        b.bit(1);
        b.bits(5, 3);
        b.bit(1);      // full range
        b.bits(0, 7);  // colour description .. bitstream restriction
    }
    if (junk)
        b.bit(1);
    b.bit(1);
    return b.out;
}

// a baseline SPS with a video signal type, and a colour description with
// `matrix` if `colour`
static Bytes sps_colour(bool colour, uint8_t matrix, uint8_t primaries = 1, uint8_t transfer = 13, bool full = false)
{
    Bits b;
    b.bits(66, 8);
    b.bits(0xC00A, 16);
    b.ue(0);
    b.ue(0);
    b.ue(2);
    b.ue(1);
    b.bit(0);
    b.ue(7);
    b.ue(5);
    b.bit(1);
    b.bit(1);
    b.bit(0);
    b.bit(1);      // vui
    b.bits(0, 2);  // aspect ratio, overscan
    b.bit(1);      // video signal type
    b.bits(5, 3);
    b.bit(full);  // limited by default
    b.bit(colour);
    if (colour) {
        b.bits(primaries, 8);  // BT.709 by default
        b.bits(transfer, 8);   // sRGB by default
        b.bits(matrix, 8);
    }
    b.bits(0, 5);  // chroma loc .. bitstream restriction
    b.bit(1);
    return b.out;
}

static void test_sps_matrix()
{
    for (const uint8_t m : {1, 2, 5, 6, 0, 255}) {
        const Bytes sps = sps_colour(true, m);
        CHECK(sps_matrix(sps) == m);
        CHECK(sps_full_range(sps) == false);
        for (size_t n = 0; n < sps.size(); n++) {
            const auto got = sps_matrix(ByteView(sps).first(n));
            CHECK(!got || got == m);
        }
    }
    CHECK(sps_matrix(sps_colour(false, 0)) == std::nullopt);
    CHECK(sps_matrix(sps_novui(false)) == std::nullopt);
    CHECK(sps_matrix(sps_novui(true)) == std::nullopt);  // a signal type, no colour description
    CHECK(sps_matrix(Bytes{0x68, 0x01}) == std::nullopt);  // not an SPS
    CHECK(sps_matrix(Bytes{}) == std::nullopt);
}

static void test_sps_full_range()
{
    struct Case
    {
        const char* sps;
        std::optional<bool> full;
    } cases[] = {
        // from x264 (see test_vt_decoder.cpp): baseline, full / limited / no tag
        {"6742c00ada11e9b808680a000003000200000300641e244d40", true},
        {"6742c00ada11e9a808080a000003000200000300641e244d40", false},
        {"6742c00ada11e840000003004000000c83c489a8", std::nullopt},
        // High with scaling matrices (cqm=jvt) and cropping (66x50)
        {"6764000aacb4293c444602d9000003000100000300140f1226a0", true},
        {"6764000aacb4293c444602d4080805000003000100000300140f1226a0", false},
        // High 4:4:4 (chroma_format_idc 3: 12 scaling lists)
        {"67f4000a9196847b016c80000003008000000a078913500", true},
        // interlaced: frame_mbs_only 0
        {"674d4015f4227e5c05b2000003000200000300283e2855400", true},
        // sample aspect ratio 7:5 and overscan info before the signal type
        {"6742c00ada11ec05b2000003000200000300281e244d400", true},
        {"6742c00ada11ec0440000003004000000503c489a80", std::nullopt},
        // High 10
        {"676e000aa6cb423d80b640000003004000000503c489a80", true},
    };
    for (const auto& c : cases) {
        const Bytes sps = test::from_hex(c.sps);
        CHECK(sps_full_range(sps) == c.full);
        // cut anywhere: no reads past the end, and no answer before the flag
        for (size_t n = 0; n < sps.size(); n++) {
            const auto got = sps_full_range(ByteView(sps).first(n));
            CHECK(!got || got == c.full);
        }
    }
    CHECK(sps_full_range(sps_poc1(0)) == true);
    CHECK(sps_full_range(sps_poc1(3)) == true);
    CHECK(sps_full_range(sps_poc1(255)) == true);
    CHECK(sps_full_range(sps_poc1(256)) == std::nullopt);  // over the limit of the standard
    // scaling list deltas, valid and out of range (found by fuzzing: signed
    // overflow in the scale arithmetic)
    for (const int32_t d : {-128, -7, 0, 127, INT32_MAX, INT32_MIN + 1})
        CHECK(sps_full_range(sps_scaling(d)) == false);
    // a scale of 0 ends the list: the 15 zero deltas after it are then read
    // as the rest of the SPS, which comes out different (here: no VUI)
    CHECK(sps_full_range(sps_scaling(-8)) != false);
    // not an SPS, or nothing
    CHECK(sps_full_range(test::from_hex("68ce016f20")) == std::nullopt);
    CHECK(sps_full_range({}) == std::nullopt);
    // ue(v) of more than 32 bits: malformed
    CHECK(sps_full_range(test::from_hex("6742c00a 0000 0000 01ff ffff")) == std::nullopt);
    // emulation prevention byte at the very end
    CHECK(sps_full_range(test::from_hex("6742c00a000003")) == std::nullopt);
}

// fuzz_h264: an SPS whose signal flag sits off a word boundary, where
// libc++'s vector<bool> insert shifted by 64 (UBSan); the range set must
// read back and setting it again change nothing
static void test_sps_signal_unaligned()
{
    const Bytes sps = {0xa7, 0xff, 0xff, 0xff, 0x3f, 0x03, 0xff, 0xff, 0x01};
    for (const bool f : {true, false}) {
        const Bytes t = sps_with_full_range(sps, f);
        if (t.empty())
            continue;
        CHECK(sps_full_range(t) == f);
        CHECK_BYTES(sps_with_full_range(t, f), t);
    }
}

static void test_sps_with_signal()
{
    // a colour description in place: primaries and transfer unspecified, the matrix given
    CHECK_BYTES(sps_with_signal(sps_colour(true, 6), true, 6), sps_colour(true, 6, 2, 2, true));
    CHECK_BYTES(sps_with_signal(sps_colour(true, 2), false, 1), sps_colour(true, 1, 2, 2, false));
    // none: added
    CHECK_BYTES(sps_with_signal(sps_colour(false, 0), false, 1), sps_colour(true, 1, 2, 2, false));
    const Bytes x264 = test::from_hex("6742c00ada11e9b808680a000003000200000300641e244d40");
    const Bytes none = test::from_hex("6742c00ada11e840000003004000000c83c489a8");
    const Bytes sar = test::from_hex("6742c00ada11ec0440000003004000000503c489a80");
    for (const auto* sps : {&x264, &none, &sar}) {
        for (const bool f : {true, false}) {
            for (const uint8_t m : {uint8_t{1}, uint8_t{5}}) {
                const Bytes t = sps_with_signal(*sps, f, m);
                CHECK(sps_full_range(t) == f && sps_matrix(t) == m);
                CHECK_BYTES(sps_with_signal(t, f, m), t);  // twice is once
                for (size_t i = 3; i < t.size(); i++)
                    CHECK(!(t[i - 3] == 0 && t[i - 2] == 0 && t[i - 1] <= 3) || t[i - 1] == 3);
            }
        }
    }
    const Bytes novui = sps_novui(false);
    const Bytes t = sps_with_signal(novui, true, 1);
    CHECK(sps_full_range(t) == true && sps_matrix(t) == 1);
    // the range alone leaves the colour description as it was
    CHECK(sps_matrix(sps_with_full_range(sps_colour(true, 6), true)) == 6);
    // cut short inside the colour description: nothing
    CHECK(sps_with_signal(sps_poc1(256), true, 1).empty());
    CHECK(sps_with_signal({}, true, 1).empty());
}

static void test_sps_with_full_range()
{
    // x264's tagged SPS: the flag changes in place, one bit (b8 / a8), the
    // transfer (68 / 08) stays
    const Bytes full = test::from_hex("6742c00ada11e9b808680a000003000200000300641e244d40");
    const Bytes limited = test::from_hex("6742c00ada11e9a808080a000003000200000300641e244d40");
    CHECK_BYTES(sps_with_full_range(limited, true), test::from_hex("6742c00ada11e9b808080a000003000200000300641e244d40"));
    CHECK_BYTES(sps_with_full_range(full, false), test::from_hex("6742c00ada11e9a808680a000003000200000300641e244d40"));
    CHECK_BYTES(sps_with_full_range(full, true), full);
    // a VUI without the signal type (timing info after it): inserted
    const Bytes none = test::from_hex("6742c00ada11e840000003004000000c83c489a8");
    // the same with SAR and overscan before it
    const Bytes sar = test::from_hex("6742c00ada11ec0440000003004000000503c489a80");
    // no VUI at all: one is added
    const Bytes novui = sps_novui(false);
    CHECK(sps_full_range(novui) == std::nullopt);
    for (const auto* sps : {&none, &sar, &full, &limited, &novui}) {
        for (const bool f : {true, false}) {
            const Bytes t = sps_with_full_range(*sps, f);
            CHECK(sps_full_range(t) == f);
            CHECK(!t.empty() && t[0] == (*sps)[0]);
            // emulation prevention where the new bits need it
            for (size_t i = 3; i < t.size(); i++)
                CHECK(!(t[i - 3] == 0 && t[i - 2] == 0 && t[i - 1] <= 3) || t[i - 1] == 3);
            // twice is once
            CHECK_BYTES(sps_with_full_range(t, f), t);
        }
    }
    // the fields before the VUI stay (profile, level, size...)
    const auto head = [](const Bytes& b) { return Bytes(b.begin(), b.begin() + 6); };
    CHECK_BYTES(head(sps_with_full_range(none, true)), head(none));
    // the added VUI as written by hand: the flags, signal type, the rest 0
    CHECK_BYTES(sps_with_full_range(novui, true), sps_novui(true));
    // the hand-made ones, through every branch of the parser
    for (const uint32_t c : {0u, 3u, 255u})
        CHECK(sps_full_range(sps_with_full_range(sps_poc1(c), false)) == false);
    CHECK(sps_full_range(sps_with_full_range(sps_scaling(INT32_MAX), true)) == true);
    // nothing to set it in
    CHECK(sps_with_full_range(sps_poc1(256), true).empty());
    CHECK(sps_with_full_range(test::from_hex("68ce016f20"), true).empty());
    CHECK(sps_with_full_range({}, true).empty());
    CHECK(sps_with_full_range(ByteView(none).first(4), true).empty());  // cut before the VUI
    // bits after the VUI flag where there should be none: not touched
    CHECK(sps_with_full_range(sps_novui(false, true), true).empty());
    // no stop bit: nothing but zeros after the header
    CHECK(sps_with_full_range(test::from_hex("6700000000"), true).empty());
}

// slices of one picture stay together; a new picture, parameter sets or a
// delimiter start the next access unit
static void test_access_units()
{
    // NAL units: SPS, PPS, IDR slice (first_mb 0), IDR slice (first_mb 1:
    // ue 010), P slice (first_mb 0), SEI, P slice, AUD, P slice
    const Bytes s = test::from_hex("00000001 6742 00000001 68ce 00000165 88aa 00000165 40bb 000001 41 9a"
                                   "000001 06 05 00000001 41 9b 00000001 09 f0 00000001 41 9c");
    const auto aus = split_access_units(s);
    CHECK_EQ(aus.size(), 4u);
    if (aus.size() != 4)
        return;
    CHECK(aus[0] == test::from_hex("000000016742 0000000168ce 0000000165 88aa 0000000165 40bb"));
    CHECK(aus[1] == test::from_hex("00000001419a"));
    CHECK(aus[2] == test::from_hex("000000010605 00000001419b"));
    CHECK(aus[3] == test::from_hex("0000000109f0 00000001419c"));
    CHECK(split_access_units({}).empty());
}

int main()
{
    test_split();
    test_split_like_reference();
    test_access_units();
    test_avcc();
    test_sps_full_range();
    test_sps_matrix();
    test_sps_with_full_range();
    test_sps_with_signal();
    test_sps_signal_unaligned();
    return test::result();
}
