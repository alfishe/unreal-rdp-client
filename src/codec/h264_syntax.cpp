// SPDX-License-Identifier: GPL-3.0-or-later
#include "codec/h264_syntax.h"

#include <algorithm>

namespace urdpc {
namespace {

// The RBSP of (the start of) a unit: emulation prevention bytes taken out.
Bytes rbsp(ByteView unit, size_t max_in = SIZE_MAX)
{
    Bytes out;
    const size_t n = std::min(unit.size(), max_in);
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t b = unit[i];
        if (zeros >= 2 && b == 3) {
            zeros = 0;
            continue;
        }
        zeros = b == 0 ? zeros + 1 : 0;
        out.push_back(b);
    }
    return out;
}

// Bits of an RBSP. Reads past the end give zeros and set `bad`.
class Bits
{
public:
    explicit Bits(const Bytes& d) : d_(d) {}
    bool bad = false;
    size_t pos = 0;

    uint32_t u1()
    {
        if (pos >= d_.size() * 8) {
            bad = true;
            return 0;
        }
        const uint32_t b = (d_[pos / 8] >> (7 - pos % 8)) & 1;
        pos++;
        return b;
    }
    uint32_t u(int n)
    {
        uint32_t v = 0;
        while (n-- > 0)
            v = v << 1 | u1();
        return v;
    }
    bool flag() { return u1() != 0; }
    uint32_t ue()
    {
        int zeros = 0;
        while (!u1()) {
            if (bad || ++zeros > 31) {
                bad = true;
                return 0;
            }
        }
        return static_cast<uint32_t>((uint64_t{1} << zeros) - 1 + u(zeros));
    }
    // a ue() at most `max`, else bad
    uint32_t ue(uint32_t max)
    {
        const uint32_t v = ue();
        if (v > max)
            bad = true;
        return v;
    }
    int32_t se()
    {
        const int64_t k = ue();
        return static_cast<int32_t>(k & 1 ? k / 2 + 1 : -(k / 2));
    }
    int32_t se(int32_t min, int32_t max)
    {
        const int32_t v = se();
        if (v < min || v > max)
            bad = true;
        return v;
    }
    // more_rbsp_data(): anything before the stop bit
    bool more_data() const
    {
        size_t last = d_.size();
        while (last > 0 && d_[last - 1] == 0)
            last--;
        if (last == 0)
            return false;
        const uint8_t b = d_[last - 1];
        int trailing = 0;
        while (!((b >> trailing) & 1))
            trailing++;
        const size_t stop = (last - 1) * 8 + static_cast<size_t>(7 - trailing);
        return pos < stop;
    }

private:
    const Bytes& d_;
};

// [H.264] tables 7-3 and 7-4, in zigzag order
constexpr std::array<uint8_t, 16> kDefault4Intra = {6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42};
constexpr std::array<uint8_t, 16> kDefault4Inter = {10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34};
constexpr std::array<uint8_t, 64> kDefault8Intra = {
    6,  10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25,
    25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31,
    31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42};
constexpr std::array<uint8_t, 64> kDefault8Inter = {
    9,  13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22,
    22, 22, 22, 22, 22, 22, 24, 24, 24, 24, 24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27,
    27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35};

ScalingLists flat_lists()
{
    ScalingLists s;
    for (auto& l : s.l4)
        l.fill(16);
    for (auto& l : s.l8)
        l.fill(16);
    return s;
}

// scaling_list(): false if it says "use the default list"
template <size_t N>
bool scaling_list(Bits& r, std::array<uint8_t, N>& list)
{
    int last = 8, next = 8;
    for (size_t j = 0; j < N; j++) {
        if (next != 0) {
            next = (last + r.se(-128, 127) + 256) % 256;
            if (j == 0 && next == 0)
                return false;
        }
        list[j] = static_cast<uint8_t>(next == 0 ? last : next);
        last = list[j];
    }
    return true;
}

// The lists of an SPS (fallback rule A) or a PPS (rule A, or B from its
// SPS's lists if the SPS sent any): `count` of them are in the stream.
void scaling_lists(Bits& r, int count, ScalingLists& s, const ScalingLists* rule_b)
{
    for (int i = 0; i < 12; i++) {
        const bool present = i < count && r.flag();
        if (i < 6) {
            auto& l = s.l4[static_cast<size_t>(i)];
            if (present && scaling_list(r, l))
                continue;
            if (present)
                l = i < 3 ? kDefault4Intra : kDefault4Inter;
            else if (i == 0 || i == 3)
                l = rule_b ? rule_b->l4[static_cast<size_t>(i)] : (i == 0 ? kDefault4Intra : kDefault4Inter);
            else
                l = s.l4[static_cast<size_t>(i - 1)];
        } else {
            const int k = i - 6;
            auto& l = s.l8[static_cast<size_t>(k)];
            if (present && scaling_list(r, l))
                continue;
            if (present)
                l = k % 2 == 0 ? kDefault8Intra : kDefault8Inter;
            else if (k < 2)
                l = rule_b ? rule_b->l8[static_cast<size_t>(k)] : (k == 0 ? kDefault8Intra : kDefault8Inter);
            else
                l = s.l8[static_cast<size_t>(k - 2)];
        }
    }
}

void hrd_parameters(Bits& r)
{
    const uint32_t cpb_cnt = r.ue(31) + 1;
    r.u(4);  // bit_rate_scale
    r.u(4);  // cpb_size_scale
    for (uint32_t i = 0; i < cpb_cnt && !r.bad; i++) {
        r.ue();  // bit_rate_value_minus1
        r.ue();  // cpb_size_value_minus1
        r.u1();  // cbr_flag
    }
    r.u(20);  // the four delay and offset lengths, 5 bits each
}

// the VUI as far as the bitstream restriction; false if it is cut short
bool vui(Bits& r, H264Sps& s)
{
    if (r.flag()) {  // aspect_ratio_info_present_flag
        if (r.u(8) == 255)
            r.u(32);  // sar_width, sar_height
    }
    if (r.flag())  // overscan_info_present_flag
        r.u1();
    if (r.flag()) {  // video_signal_type_present_flag
        r.u(4);      // video_format, video_full_range_flag
        if (r.flag())
            r.u(24);  // colour description
    }
    if (r.flag()) {  // chroma_loc_info_present_flag
        r.ue();
        r.ue();
    }
    if (r.flag()) {  // timing_info_present_flag
        r.u(32);
        r.u(32);
        r.u1();
    }
    const bool nal_hrd = r.flag();
    if (nal_hrd)
        hrd_parameters(r);
    const bool vcl_hrd = r.flag();
    if (vcl_hrd)
        hrd_parameters(r);
    if (nal_hrd || vcl_hrd)
        r.u1();  // low_delay_hrd_flag
    r.u1();      // pic_struct_present_flag
    if (r.flag()) {  // bitstream_restriction_flag
        r.u1();
        r.ue();
        r.ue();
        r.ue();
        r.ue();
        const uint32_t reorder = r.ue(16);
        const uint32_t buffering = r.ue(16);
        if (r.bad)
            return false;
        s.max_num_reorder_frames = reorder;
        s.max_dec_frame_buffering = buffering;
    }
    return !r.bad;
}

void pred_weight_table(Bits& r, const H264Sps& sps, H264SliceHeader& h)
{
    PredWeights& w = h.weights;
    const bool chroma = !sps.separate_colour_plane && sps.chroma_format_idc != 0;
    w.luma_log2_denom = r.ue(7);
    if (chroma)
        w.chroma_log2_denom = r.ue(7);
    for (int list = 0; list < (h.is_b() ? 2 : 1); list++) {
        auto& entries = w.l[list];
        entries.resize(h.num_ref_idx_active_minus1[list] + 1);
        for (auto& e : entries) {
            e.luma_weight = static_cast<int16_t>(1 << w.luma_log2_denom);
            e.luma_flag = r.flag();
            if (e.luma_flag) {
                e.luma_weight = static_cast<int16_t>(r.se(-128, 127));
                e.luma_offset = static_cast<int16_t>(r.se(-128, 127));
            }
            e.chroma_weight[0] = e.chroma_weight[1] = static_cast<int16_t>(1 << w.chroma_log2_denom);
            if (chroma) {
                e.chroma_flag = r.flag();
                if (e.chroma_flag)
                    for (int j = 0; j < 2; j++) {
                        e.chroma_weight[j] = static_cast<int16_t>(r.se(-128, 127));
                        e.chroma_offset[j] = static_cast<int16_t>(r.se(-128, 127));
                    }
            }
        }
    }
}

std::optional<H264SliceHeader> slice_header(const Bytes& d, const H264Sps& sps, const H264Pps& pps)
{
    Bits r(d);
    H264SliceHeader h;
    r.u1();  // forbidden_zero_bit
    h.nal_ref_idc = static_cast<uint8_t>(r.u(2));
    h.nal_unit_type = static_cast<uint8_t>(r.u(5));
    if (h.nal_unit_type != 1 && h.nal_unit_type != 5)
        return std::nullopt;
    h.first_mb_in_slice = r.ue();
    const uint32_t type = r.ue(9);
    h.slice_type = static_cast<SliceType>(type % 5);
    h.pps_id = r.ue(255);
    if (r.bad || h.pps_id != pps.pps_id || pps.sps_id != sps.sps_id)
        return std::nullopt;
    if (h.idr() && !h.is_intra())
        return std::nullopt;
    if (sps.separate_colour_plane)
        r.u(2);  // colour_plane_id
    h.frame_num = r.u(static_cast<int>(sps.log2_max_frame_num_minus4 + 4));
    if (!sps.frame_mbs_only) {
        h.field_pic = r.flag();
        if (h.field_pic)
            h.bottom_field = r.flag();
    }
    if (h.idr())
        h.idr_pic_id = r.ue(65535);
    if (sps.poc_type == 0) {
        h.poc_lsb = r.u(static_cast<int>(sps.log2_max_poc_lsb_minus4 + 4));
        if (pps.bottom_field_pic_order_in_frame_present && !h.field_pic)
            h.delta_poc_bottom = r.se();
    }
    if (sps.poc_type == 1 && !sps.delta_pic_order_always_zero) {
        h.delta_poc[0] = r.se();
        if (pps.bottom_field_pic_order_in_frame_present && !h.field_pic)
            h.delta_poc[1] = r.se();
    }
    if (pps.redundant_pic_cnt_present)
        h.redundant_pic_cnt = r.ue(127);
    if (h.is_b())
        h.direct_spatial_mv_pred = r.flag();
    h.num_ref_idx_active_minus1[0] = pps.num_ref_idx_l0_default_active_minus1;
    h.num_ref_idx_active_minus1[1] = pps.num_ref_idx_l1_default_active_minus1;
    const uint32_t max_idx = h.field_pic ? 31 : 15;
    if (h.is_p() || h.is_b()) {
        if (r.flag()) {  // num_ref_idx_active_override_flag
            h.num_ref_idx_active_minus1[0] = r.ue(max_idx);
            if (h.is_b())
                h.num_ref_idx_active_minus1[1] = r.ue(max_idx);
        }
        if (h.num_ref_idx_active_minus1[0] > max_idx || h.num_ref_idx_active_minus1[1] > max_idx)
            return std::nullopt;
    }
    // ref_pic_list_modification()
    for (int list = 0; list < 2; list++) {
        if (list == 0 ? h.is_intra() : !h.is_b())
            continue;
        if (!r.flag())
            continue;
        for (;;) {
            RefListModification m;
            m.idc = r.ue(3);
            if (r.bad || m.idc == 3)
                break;
            m.value = r.ue();
            h.mods[list].push_back(m);
            if (h.mods[list].size() > max_idx + 1u) {
                r.bad = true;
                break;
            }
        }
    }
    if ((pps.weighted_pred && h.is_p()) || (pps.weighted_bipred_idc == 1 && h.is_b())) {
        h.weights_present = true;
        pred_weight_table(r, sps, h);
    }
    if (h.nal_ref_idc != 0) {  // dec_ref_pic_marking()
        if (h.idr()) {
            h.no_output_of_prior_pics = r.flag();
            h.long_term_reference = r.flag();
        } else {
            h.adaptive_marking = r.flag();
            while (h.adaptive_marking && !r.bad) {
                Mmco m;
                m.op = r.ue(6);
                if (m.op == 0)
                    break;
                if (m.op == 1 || m.op == 3)
                    m.difference_of_pic_nums_minus1 = r.ue();
                if (m.op == 2)
                    m.long_term_pic_num = r.ue();
                if (m.op == 3 || m.op == 6)
                    m.long_term_frame_idx = r.ue(31);
                if (m.op == 4)
                    m.max_long_term_frame_idx_plus1 = r.ue(32);
                h.mmcos.push_back(m);
                if (h.mmcos.size() > 66)
                    r.bad = true;
            }
        }
    }
    if (pps.entropy_coding_mode && !h.is_intra())
        h.cabac_init_idc = r.ue(2);
    h.slice_qp_delta = r.se(-87, 87);
    if (h.slice_type == SliceType::SP || h.slice_type == SliceType::SI) {
        if (h.slice_type == SliceType::SP)
            r.u1();  // sp_for_switch_flag
        r.se();      // slice_qs_delta
    }
    if (pps.deblocking_filter_control_present) {
        h.disable_deblocking_filter_idc = r.ue(2);
        if (h.disable_deblocking_filter_idc != 1) {
            h.slice_alpha_c0_offset_div2 = r.se(-6, 6);
            h.slice_beta_offset_div2 = r.se(-6, 6);
        }
    }
    if (pps.num_slice_groups_minus1 > 0)
        return std::nullopt;  // slice_group_change_cycle: slice groups are not decoded
    if (r.bad)
        return std::nullopt;
    h.header_bits = static_cast<uint32_t>(r.pos);
    return h;
}

}  // namespace

uint32_t H264Sps::width() const
{
    const uint32_t chroma = separate_colour_plane ? 0 : chroma_format_idc;
    const uint32_t unit_x = chroma == 1 || chroma == 2 ? 2 : 1;
    const uint32_t w = width_mbs() * 16;
    const uint32_t crop = frame_cropping ? unit_x * (crop_left + crop_right) : 0;
    return crop < w ? w - crop : w;
}

uint32_t H264Sps::height() const
{
    const uint32_t chroma = separate_colour_plane ? 0 : chroma_format_idc;
    const uint32_t unit_y = (chroma == 1 ? 2 : 1) * (frame_mbs_only ? 1 : 2);
    const uint32_t h = height_mbs() * 16;
    const uint32_t crop = frame_cropping ? unit_y * (crop_top + crop_bottom) : 0;
    return crop < h ? h - crop : h;
}

std::optional<H264Sps> parse_sps(ByteView unit)
{
    if (unit.empty() || (unit[0] & 0x1F) != 7)
        return std::nullopt;
    const Bytes d = rbsp(unit);
    Bits r(d);
    r.u(8);  // the unit's header
    H264Sps s;
    s.profile_idc = static_cast<uint8_t>(r.u(8));
    s.constraint_flags = static_cast<uint8_t>(r.u(8));
    s.level_idc = static_cast<uint8_t>(r.u(8));
    s.sps_id = r.ue(31);
    s.scaling = flat_lists();
    switch (s.profile_idc) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139:
    case 134: case 135:
        s.chroma_format_idc = r.ue(3);
        if (s.chroma_format_idc == 3)
            s.separate_colour_plane = r.flag();
        s.bit_depth_luma_minus8 = r.ue(6);
        s.bit_depth_chroma_minus8 = r.ue(6);
        s.qpprime_y_zero_transform_bypass = r.flag();
        s.scaling_matrix_present = r.flag();
        if (s.scaling_matrix_present)
            scaling_lists(r, s.chroma_format_idc != 3 ? 8 : 12, s.scaling, nullptr);
        break;
    default: break;
    }
    s.log2_max_frame_num_minus4 = r.ue(12);
    s.poc_type = r.ue(2);
    if (s.poc_type == 0) {
        s.log2_max_poc_lsb_minus4 = r.ue(12);
    } else if (s.poc_type == 1) {
        s.delta_pic_order_always_zero = r.flag();
        s.offset_for_non_ref_pic = r.se();
        s.offset_for_top_to_bottom_field = r.se();
        const uint32_t n = r.ue(255);
        for (uint32_t i = 0; i < n && !r.bad; i++)
            s.offset_for_ref_frame.push_back(r.se());
    }
    s.max_num_ref_frames = r.ue(16);
    s.gaps_in_frame_num_allowed = r.flag();
    s.pic_width_in_mbs_minus1 = r.ue(1023);
    s.pic_height_in_map_units_minus1 = r.ue(1023);
    s.frame_mbs_only = r.flag();
    if (!s.frame_mbs_only)
        s.mb_adaptive_frame_field = r.flag();
    s.direct_8x8_inference = r.flag();
    s.frame_cropping = r.flag();
    if (s.frame_cropping) {
        s.crop_left = r.ue();
        s.crop_right = r.ue();
        s.crop_top = r.ue();
        s.crop_bottom = r.ue();
    }
    if (r.bad)
        return std::nullopt;
    if (r.flag()) {  // vui_parameters_present_flag
        H264Sps with_vui = s;
        if (vui(r, with_vui))
            s = with_vui;  // a VUI cut short is left out, the SPS stands
    }
    return s;
}

std::optional<uint32_t> pps_sps_id(ByteView unit)
{
    if (unit.empty() || (unit[0] & 0x1F) != 8)
        return std::nullopt;
    const Bytes d = rbsp(unit, 16);
    Bits r(d);
    r.u(8);
    r.ue();
    const uint32_t id = r.ue(31);
    return r.bad ? std::nullopt : std::optional<uint32_t>(id);
}

std::optional<uint32_t> slice_pps_id(ByteView unit)
{
    if (unit.empty() || ((unit[0] & 0x1F) != 1 && (unit[0] & 0x1F) != 5))
        return std::nullopt;
    const Bytes d = rbsp(unit, 32);
    Bits r(d);
    r.u(8);
    r.ue();
    r.ue();
    const uint32_t id = r.ue(255);
    return r.bad ? std::nullopt : std::optional<uint32_t>(id);
}

std::optional<H264Pps> parse_pps(ByteView unit, const H264Sps& sps)
{
    if (unit.empty() || (unit[0] & 0x1F) != 8)
        return std::nullopt;
    const Bytes d = rbsp(unit);
    Bits r(d);
    r.u(8);
    H264Pps p;
    p.pps_id = r.ue(255);
    p.sps_id = r.ue(31);
    if (r.bad || p.sps_id != sps.sps_id)
        return std::nullopt;
    p.entropy_coding_mode = r.flag();
    p.bottom_field_pic_order_in_frame_present = r.flag();
    p.num_slice_groups_minus1 = r.ue(7);
    if (p.num_slice_groups_minus1 > 0)
        return std::nullopt;  // slice groups (Extended profile): not decoded, their syntax not parsed
    p.num_ref_idx_l0_default_active_minus1 = r.ue(31);
    p.num_ref_idx_l1_default_active_minus1 = r.ue(31);
    p.weighted_pred = r.flag();
    p.weighted_bipred_idc = r.u(2);
    p.pic_init_qp_minus26 = r.se(-26 - 6 * static_cast<int32_t>(sps.bit_depth_luma_minus8), 25);
    p.pic_init_qs_minus26 = r.se(-26, 25);
    p.chroma_qp_index_offset = r.se(-12, 12);
    p.deblocking_filter_control_present = r.flag();
    p.constrained_intra_pred = r.flag();
    p.redundant_pic_cnt_present = r.flag();
    p.second_chroma_qp_index_offset = p.chroma_qp_index_offset;
    p.scaling = sps.scaling;
    if (!r.bad && r.more_data()) {
        p.transform_8x8_mode = r.flag();
        p.scaling_matrix_present = r.flag();
        if (p.scaling_matrix_present) {
            const int count = 6 + (p.transform_8x8_mode ? (sps.chroma_format_idc != 3 ? 2 : 6) : 0);
            p.scaling = flat_lists();
            scaling_lists(r, count, p.scaling, sps.scaling_matrix_present ? &sps.scaling : nullptr);
        }
        p.second_chroma_qp_index_offset = r.se(-12, 12);
    }
    if (r.bad)
        return std::nullopt;
    return p;
}

std::optional<H264SliceHeader> parse_slice_header(ByteView unit, const H264Sps& sps, const H264Pps& pps)
{
    // the header is in the first bytes; the whole unit only if it is longer
    const size_t first = 4096;
    if (auto h = slice_header(rbsp(unit, first), sps, pps))
        return h;
    if (unit.size() <= first)
        return std::nullopt;
    return slice_header(rbsp(unit), sps, pps);
}

}  // namespace urdpc
