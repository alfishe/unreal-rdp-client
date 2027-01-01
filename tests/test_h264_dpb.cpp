// SPDX-License-Identifier: GPL-3.0-or-later
// codec/h264_syntax.h on the test streams (the fields their encoder was
// told to use), on damaged input; and codec/h264_dpb.h on made up pictures:
// the sliding window, list order and its wrap, list modifications,
// long-term frames and every memory management operation, frame_num gaps,
// the three kinds of picture order count, and the output order. The streams
// themselves are decoded with these by VA-API in test_linux_hw_decoders.
#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "codec/h264.h"
#include "codec/h264_dpb.h"
#include "codec/h264_syntax.h"

using namespace urdpc;

namespace {

Bytes read_file(const std::string& name)
{
    Bytes b;
    FILE* f = std::fopen((std::string(URDPC_TEST_DATA_DIR) + "/" + name).c_str(), "rb");
    if (!f)
        return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
}

// A stream's parameter sets and slice headers, in order.
struct Parsed
{
    std::vector<H264Sps> sps;
    std::vector<H264Pps> pps;
    std::vector<H264SliceHeader> slices;
    std::vector<size_t> unit_bits;  // each slice unit's size in bits
    int failed = 0;
};

Parsed parse(const std::string& file)
{
    Parsed p;
    const Bytes s = read_file(file);
    CHECK(!s.empty());
    for (const ByteView u : split_annexb(s)) {
        const int type = u[0] & 0x1F;
        if (type == kNalSps) {
            auto v = parse_sps(u);
            v ? p.sps.push_back(*v) : void(p.failed++);
        } else if (type == kNalPps) {
            auto v = p.sps.empty() ? std::nullopt : parse_pps(u, p.sps.back());
            v ? p.pps.push_back(*v) : void(p.failed++);
        } else if (type == kNalSlice || type == kNalIdr) {
            auto v = p.sps.empty() || p.pps.empty() ? std::nullopt : parse_slice_header(u, p.sps.back(), p.pps.back());
            if (v) {
                p.slices.push_back(*v);
                p.unit_bits.push_back(u.size() * 8);
            } else {
                p.failed++;
            }
        }
    }
    return p;
}

void test_streams()
{
    {
        // 200x120: 8 rows of macroblocks, cropped by 8
        const Parsed p = parse("h264/high_200x120.h264");
        CHECK(p.failed == 0 && !p.sps.empty() && p.sps[0].width() == 200 && p.sps[0].height() == 120);
        CHECK(p.sps[0].profile_idc == 100 && p.sps[0].frame_cropping);
    }
    {
        const Parsed p = parse("h264dpb/refs4_weightp.h264");
        CHECK(p.failed == 0 && p.sps[0].max_num_ref_frames == 4 && p.pps[0].weighted_pred);
        int idr = 0, weighted = 0, ok_bits = 0;
        for (size_t i = 0; i < p.slices.size(); i++) {
            idr += p.slices[i].idr() && p.slices[i].first_mb_in_slice == 0;
            weighted += p.slices[i].weights_present;
            ok_bits += p.slices[i].header_bits > 8 && p.slices[i].header_bits < p.unit_bits[i];
        }
        CHECK(idr == 2 && weighted > 0 && ok_bits == static_cast<int>(p.slices.size()));
        CHECK(p.sps[0].max_num_reorder_frames && *p.sps[0].max_num_reorder_frames == 0);
    }
    {
        // x264's "jvt": the defaults, each list sent as "use the default"
        const Parsed p = parse("h264dpb/cqm_jvt.h264");
        CHECK(p.failed == 0 && !p.sps[0].scaling_matrix_present && p.pps[0].scaling_matrix_present);
        const ScalingLists& s = p.pps[0].scaling;
        CHECK(s.l4[0][0] == 6 && s.l4[0][15] == 42 && s.l4[3][0] == 10 && s.l4[3][15] == 34);
        CHECK(s.l8[0][0] == 6 && s.l8[0][63] == 42 && s.l8[1][0] == 9 && s.l8[1][63] == 35);
    }
    {
        // lists of its own: intra 4x4 from 6 to 40, inter 8x8 from 9 to 65
        const Parsed p = parse("h264dpb/cqm_custom.h264");
        CHECK(p.failed == 0);
        const ScalingLists& s = p.pps[0].scaling;
        CHECK(s.l4[0][0] == 6 && s.l4[0][15] == 40 && s.l4[1] == s.l4[0] && s.l4[2] == s.l4[0]);
        CHECK(s.l8[1][0] == 9 && s.l8[1][63] == 65);
    }
    {
        // CAVLC, 3 slices a picture of 300 macroblocks
        const Parsed p = parse("h264dpb/slices_cavlc.h264");
        CHECK(p.failed == 0 && !p.pps[0].entropy_coding_mode && p.slices.size() == 90);
        CHECK(p.slices[0].first_mb_in_slice == 0 && p.slices[1].first_mb_in_slice == 100 &&
              p.slices[2].first_mb_in_slice == 200 && p.slices[3].first_mb_in_slice == 0);
    }
    {
        const Parsed p = parse("h264dpb/bpyramid.h264");
        int b = 0, mods = 0, mmcos = 0;
        for (const auto& h : p.slices) {
            b += h.is_b();
            mods += !h.mods[0].empty() || !h.mods[1].empty();
            mmcos += !h.mmcos.empty();
        }
        CHECK(p.failed == 0 && b == 21 && p.sps[0].max_num_reorder_frames && *p.sps[0].max_num_reorder_frames >= 1);
        std::printf("bpyramid: %d B slices, %d with list modifications, %d with memory management\n", b, mods, mmcos);
    }
}

void test_damaged()
{
    const Bytes s = read_file("h264dpb/refs4_weightp.h264");
    const auto units = split_annexb(s);
    const ByteView sps_unit = units[1];  // after the delimiter
    CHECK((sps_unit[0] & 0x1F) == kNalSps);
    // cut short anywhere: refused or parsed, never more
    for (size_t n = 1; n < sps_unit.size(); n++)
        (void)parse_sps(ByteView(sps_unit.data(), n));
    CHECK(!parse_sps(ByteView(sps_unit.data(), 4)));
    const auto sps = parse_sps(sps_unit);
    CHECK(sps.has_value());
    // every bit of a PPS and of a slice header flipped in turn
    for (const ByteView u : units) {
        const int type = u[0] & 0x1F;
        if (type != kNalPps && type != kNalIdr)
            continue;
        const size_t n = std::min<size_t>(u.size(), 64);
        for (size_t bit = 8; bit < n * 8; bit++) {
            Bytes b(u.begin(), u.end());
            b[bit / 8] ^= static_cast<uint8_t>(0x80 >> (bit % 8));
            if (type == kNalPps) {
                (void)parse_pps(b, *sps);
            } else {
                H264Pps pps;
                pps.sps_id = sps->sps_id;
                (void)parse_slice_header(b, *sps, pps);
            }
        }
    }
}

// --- made up pictures ---

H264Sps sps_with(uint32_t refs, uint32_t poc_type = 2)
{
    H264Sps s;
    s.profile_idc = 100;
    s.level_idc = 40;
    s.log2_max_frame_num_minus4 = 0;  // 16
    s.poc_type = poc_type;
    s.log2_max_poc_lsb_minus4 = 0;    // 16
    s.max_num_ref_frames = refs;
    s.pic_width_in_mbs_minus1 = 19;
    s.pic_height_in_map_units_minus1 = 14;
    return s;
}

H264SliceHeader slice(SliceType t, uint32_t frame_num, bool ref = true, bool idr = false)
{
    H264SliceHeader h;
    h.slice_type = t;
    h.frame_num = frame_num;
    h.nal_ref_idc = ref ? 1 : 0;
    h.nal_unit_type = idr ? 5 : 1;
    return h;
}

// decodes a picture into `surface`: false if the DPB refuses it
bool picture(H264Dpb& d, const H264Sps& s, const H264SliceHeader& h, int surface)
{
    if (!d.begin(s, h, surface))
        return false;
    d.end();
    return true;
}

std::vector<uint32_t> ref_frame_nums(const H264Dpb& d)
{
    std::vector<uint32_t> v;
    for (const auto* f : d.references())
        v.push_back(f->frame_num);
    return v;
}

std::vector<int> list_surfaces(const H264Dpb& d, const H264SliceHeader& h, int which = 0)
{
    std::vector<const H264Dpb::Frame*> l0, l1;
    CHECK(d.lists(h, &l0, &l1));
    std::vector<int> v;
    for (const auto* f : which ? l1 : l0)
        v.push_back(f ? f->surface : -1);
    return v;
}

void test_sliding_window()
{
    H264Dpb d;
    const H264Sps s = sps_with(2);
    CHECK(!picture(d, s, slice(SliceType::P, 0), 0));  // not an IDR picture first
    CHECK(picture(d, s, slice(SliceType::I, 0, true, true), 0));
    for (uint32_t n = 1; n <= 3; n++)
        CHECK(picture(d, s, slice(SliceType::P, n), static_cast<int>(n)));
    CHECK((ref_frame_nums(d) == std::vector<uint32_t>{2, 3}));
    CHECK(!d.holds(0) && !d.holds(1) && d.holds(2) && d.holds(3));
}

void test_list_order_and_wrap()
{
    H264Dpb d;
    const H264Sps s = sps_with(4);
    CHECK(picture(d, s, slice(SliceType::I, 0, true, true), 0));
    // frame_num 1..15, 0, 1: surfaces by frame_num, the second round + 16
    for (uint32_t i = 1; i <= 16; i++)
        CHECK(picture(d, s, slice(SliceType::P, i % 16), static_cast<int>(i)));
    // now frame_num 1: the references are 0 (surface 16), 15, 14, 13
    H264SliceHeader h = slice(SliceType::P, 1);
    h.num_ref_idx_active_minus1[0] = 4;
    CHECK(d.begin(s, h, 17));
    CHECK((list_surfaces(d, h) == std::vector<int>{16, 15, 14, 13, -1}));
    // modifications: picture 1 - 3 (wraps to 14), then +2 (16 = 0 of this round)
    H264SliceHeader m = h;
    m.num_ref_idx_active_minus1[0] = 3;
    m.mods[0] = {{0, 2}, {1, 1}};
    CHECK((list_surfaces(d, m) == std::vector<int>{14, 16, 15, 13}));
    // a picture that is not there
    H264SliceHeader bad = h;
    bad.mods[0] = {{0, 5}};
    std::vector<const H264Dpb::Frame*> l0, l1;
    CHECK(!d.lists(bad, &l0, &l1));
    d.end();
}

void test_long_term()
{
    H264Dpb d;
    const H264Sps s = sps_with(4);
    CHECK(picture(d, s, slice(SliceType::I, 0, true, true), 0));
    // frame 1 becomes long-term 0 itself (operation 6)
    H264SliceHeader h1 = slice(SliceType::P, 1);
    h1.adaptive_marking = true;
    h1.mmcos = {{6, 0, 0, 0, 0}};
    CHECK(picture(d, s, h1, 1));
    CHECK(picture(d, s, slice(SliceType::P, 2), 2));
    // frame 3 makes frame 2 (picture number 3 - 1 - 0) long-term 1 (operation 3)
    H264SliceHeader h3 = slice(SliceType::P, 3);
    h3.adaptive_marking = true;
    h3.mmcos = {{3, 0, 0, 1, 0}};
    CHECK(picture(d, s, h3, 3));
    // the list: short-term (3, 0) by picture number, then long-term 0 (1), 1 (2)
    H264SliceHeader p = slice(SliceType::P, 4);
    p.num_ref_idx_active_minus1[0] = 3;
    CHECK(d.begin(s, p, 4));
    CHECK((list_surfaces(d, p) == std::vector<int>{3, 0, 1, 2}));
    // long-term picture 1 first
    H264SliceHeader m = p;
    m.mods[0] = {{2, 1}};
    CHECK((list_surfaces(d, m) == std::vector<int>{2, 3, 0, 1}));
    // frame 4 by the sliding window: frame 0 goes (the oldest short-term)
    d.end();
    // operation 2: long-term 0 (frame 1) goes
    H264SliceHeader h5 = slice(SliceType::P, 5);
    h5.adaptive_marking = true;
    h5.mmcos = {{2, 0, 0, 0, 0}};
    CHECK(picture(d, s, h5, 5));
    CHECK((ref_frame_nums(d) == std::vector<uint32_t>{2, 3, 4, 5}));
    // operation 4: no long-term frame index above -1 (all long-term go)
    H264SliceHeader h6 = slice(SliceType::P, 6);
    h6.adaptive_marking = true;
    h6.mmcos = {{4, 0, 0, 0, 0}, {1, 2, 0, 0, 0}};  // and frame 3 (6 - 2 - 1)
    CHECK(picture(d, s, h6, 6));
    CHECK((ref_frame_nums(d) == std::vector<uint32_t>{4, 5, 6}));
}

void test_mmco5_and_poc()
{
    // order counts of type 0, wrapping: lsb 0, 4, 8, 12, 0 (16), 4 (20)
    H264Dpb d;
    const H264Sps s = sps_with(2, 0);
    const uint32_t lsbs[] = {0, 4, 8, 12, 0, 4};
    for (uint32_t i = 0; i < 6; i++) {
        H264SliceHeader h = slice(i ? SliceType::P : SliceType::I, i, true, i == 0);
        h.poc_lsb = lsbs[i];
        CHECK(d.begin(s, h, static_cast<int>(i % 4)));
        CHECK(d.current().top_poc == static_cast<int32_t>(4 * i));
        d.end();
    }
    // operation 5: every reference goes, the picture's count is 0 after it
    // and its frame_num 0, so frame_num 1 is no gap
    H264SliceHeader h5 = slice(SliceType::P, 6);
    h5.poc_lsb = 8;  // 24
    h5.adaptive_marking = true;
    h5.mmcos = {{5, 0, 0, 0, 0}};
    CHECK(d.begin(s, h5, 2));
    d.end();
    CHECK((ref_frame_nums(d) == std::vector<uint32_t>{0}));
    H264SliceHeader after = slice(SliceType::P, 1);
    after.poc_lsb = 2;
    CHECK(d.begin(s, after, 3));
    CHECK(d.current().top_poc == 2);
    d.end();

    // type 1: two reference frames a cycle, offsets 2 and 4; non-reference -1
    H264Dpb d1;
    H264Sps s1 = sps_with(2, 1);
    s1.offset_for_ref_frame = {2, 4};
    s1.offset_for_non_ref_pic = -1;
    s1.offset_for_top_to_bottom_field = 1;
    CHECK(d1.begin(s1, slice(SliceType::I, 0, true, true), 0));
    CHECK(d1.current().top_poc == 0 && d1.current().bottom_poc == 1);
    d1.end();
    // frame 1, reference: abs 1 -> 2; frame 2 reference: abs 2 -> 6; frame 3 reference: 8
    const int32_t want[] = {2, 6, 8};
    for (uint32_t n = 1; n <= 3; n++) {
        CHECK(d1.begin(s1, slice(SliceType::P, n), static_cast<int>(n % 3)));
        CHECK(d1.current().top_poc == want[n - 1]);
        d1.end();
    }
    // frame 4, not a reference: abs 4 - 1 = 3 -> 8, plus offset_for_non_ref_pic: 7
    CHECK(d1.begin(s1, slice(SliceType::B, 4, false), 1));
    CHECK(d1.current().top_poc == 7);
    d1.end();

    // type 2: twice the frame number, one less for non-reference frames
    H264Dpb d2;
    const H264Sps s2 = sps_with(2, 2);
    CHECK(picture(d2, s2, slice(SliceType::I, 0, true, true), 0));
    CHECK(d2.begin(s2, slice(SliceType::P, 1), 1));
    CHECK(d2.current().top_poc == 2);
    d2.end();
    CHECK(d2.begin(s2, slice(SliceType::P, 2, false), 2));
    CHECK(d2.current().top_poc == 3);
    d2.end();
}

void test_gaps()
{
    const H264Sps strict = sps_with(4);
    H264Dpb a;
    CHECK(picture(a, strict, slice(SliceType::I, 0, true, true), 0));
    CHECK(!a.begin(strict, slice(SliceType::P, 3), 1));  // frames 1 and 2 missing: not allowed

    H264Sps s = sps_with(4);
    s.gaps_in_frame_num_allowed = true;
    H264Dpb d;
    CHECK(picture(d, s, slice(SliceType::I, 0, true, true), 0));
    CHECK(picture(d, s, slice(SliceType::P, 3), 1));
    // the frames left out take their places in the window, but are no references to decode from
    CHECK((ref_frame_nums(d) == std::vector<uint32_t>{0, 3}));
    H264SliceHeader h = slice(SliceType::P, 4);
    h.num_ref_idx_active_minus1[0] = 3;
    CHECK(d.begin(s, h, 2));
    CHECK((list_surfaces(d, h) == std::vector<int>{1, -1, -1, 0}));
    d.end();
}

void test_output_order()
{
    // I0 P4 B2 P8 B6, the stream says one may come early: shown 0 2 4 6
    H264Sps s = sps_with(2, 0);
    s.log2_max_poc_lsb_minus4 = 4;
    s.max_num_reorder_frames = 1;
    H264Dpb d;
    struct Pic
    {
        SliceType t;
        uint32_t frame_num, poc;
        bool ref;
    } pics[] = {{SliceType::I, 0, 0, true}, {SliceType::P, 1, 4, true}, {SliceType::B, 2, 2, false},
                {SliceType::P, 2, 8, true}, {SliceType::B, 3, 6, false}};
    std::vector<int> shown;
    for (int i = 0; i < 5; i++) {
        H264SliceHeader h = slice(pics[i].t, pics[i].frame_num, pics[i].ref, i == 0);
        h.poc_lsb = pics[i].poc;
        CHECK(d.begin(s, h, i));
        if (pics[i].t == SliceType::B) {
            // B lists: before the picture, nearest first; list 1 after it
            h.num_ref_idx_active_minus1[0] = h.num_ref_idx_active_minus1[1] = 1;
            const auto l0 = list_surfaces(d, h, 0), l1 = list_surfaces(d, h, 1);
            CHECK(l0.size() == 2 && l1.size() == 2 && l0[0] == l1[1] && l0[1] == l1[0]);
        }
        d.end();
        for (int o : d.take_output())
            shown.push_back(o);
    }
    CHECK((shown == std::vector<int>{0, 2, 1, 4}));
    CHECK((d.flush() == std::vector<int>{3}));

    // nothing said and no B slices: shown as decoded
    H264Sps quiet = sps_with(2, 2);
    H264Dpb q;
    CHECK(picture(q, quiet, slice(SliceType::I, 0, true, true), 0));
    CHECK((q.take_output() == std::vector<int>{0}));
    CHECK(picture(q, quiet, slice(SliceType::P, 1), 1));
    CHECK((q.take_output() == std::vector<int>{1}) && q.reorder_depth() == 0);
    // a B slice: held back as the buffer allows from then on
    CHECK(picture(q, quiet, slice(SliceType::B, 2, false), 2));
    CHECK(q.reorder_depth() > 0);
    // reset: nothing kept, an IDR picture needed
    q.reset();
    CHECK(q.take_output().empty() && !q.holds(1) && !q.begin(quiet, slice(SliceType::P, 3), 3));
}

// The surfaces said to be enough are: streams of any order and marking never
// find every one of them held, and say so tightly (RDP's streams few).
void test_surfaces()
{
    H264Sps rdp = sps_with(1);
    rdp.level_idc = 51;
    rdp.pic_width_in_mbs_minus1 = 159;  // 2560x1440
    rdp.pic_height_in_map_units_minus1 = 89;
    rdp.max_num_reorder_frames = 0;
    CHECK(H264Dpb::surfaces(rdp) == 2);
    rdp.max_num_ref_frames = 2;  // AVC444's two views in one stream
    CHECK(H264Dpb::surfaces(rdp) == 3);
    rdp.max_num_reorder_frames.reset();  // says nothing: the level's buffer, 184320 / 14400
    CHECK(H264Dpb::surfaces(rdp) == 13);
    H264Sps most = sps_with(16);
    CHECK(H264Dpb::surfaces(most) == 17);

    uint32_t seed = 1;
    auto rnd = [&](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) % n;
    };
    for (int stream = 0; stream < 400; stream++) {
        H264Sps s = sps_with(1 + rnd(5), 0);
        s.log2_max_poc_lsb_minus4 = 6;
        s.gaps_in_frame_num_allowed = true;
        if (rnd(3))
            s.max_num_reorder_frames = rnd(4);
        if (rnd(2))
            s.max_dec_frame_buffering = s.max_num_ref_frames + rnd(3);
        const uint32_t count = H264Dpb::surfaces(s);
        H264Dpb d;
        uint32_t frame_num = 0, most_held = 0;
        for (uint32_t i = 0; i < 200; i++) {
            const bool idr = i == 0 || rnd(50) == 0, ref = idr || rnd(4) != 0;
            if (idr)
                frame_num = 0;
            H264SliceHeader h = slice(idr ? SliceType::I : rnd(3) ? SliceType::P : SliceType::B, frame_num, ref, idr);
            h.poc_lsb = idr ? 0 : (2 * i + rnd(8)) % 1024;
            // a long-term picture; as many as leave one place for the others
            // ([H.264] 8.2.5.3 wants a short-term one for the window to drop)
            if (const uint32_t longs = std::min(s.max_num_ref_frames - 1, 2u); !idr && ref && longs && rnd(6) == 0) {
                h.adaptive_marking = true;
                h.mmcos = {{4, 0, 0, longs, 0}, {6, 0, 0, rnd(longs), 0}};
            }
            int free = -1;
            uint32_t held = 0;
            for (uint32_t k = 0; k < count; k++) {
                if (d.holds(static_cast<int>(k)))
                    held++;
                else
                    free = static_cast<int>(k);
            }
            most_held = std::max(most_held, held);
            CHECK(free >= 0);
            if (free < 0 || !d.begin(s, h, free))
                break;
            d.end();
            (void)d.take_output();
            if (ref)
                frame_num = (frame_num + 1 + (rnd(20) == 0)) % 16;
        }
        CHECK(most_held < count);
    }
}

}  // namespace

int main()
{
    test_streams();
    test_damaged();
    test_sliding_window();
    test_list_order_and_wrap();
    test_long_term();
    test_mmco5_and_poc();
    test_gaps();
    test_output_order();
    test_surfaces();
    return test::result();
}
