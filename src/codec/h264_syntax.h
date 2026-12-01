// SPDX-License-Identifier: GPL-3.0-or-later
// H.264 parameter sets and slice headers, every field ([H.264] 7.3.2.1,
// 7.3.2.2, 7.3.3): what a hardware decoder without a parser of its own
// (VA-API) is given with each slice. Frames only in the sense that they are
// parsed in full, interlaced streams included; the decoders refuse what they
// do not decode (fields, slice groups, more than 8 bits, 4:4:4).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

// Scaling lists in the order they are sent (zigzag): 4x4 Y, Cb, Cr intra
// then inter; 8x8 Y intra, Y inter (Cb, Cr: 4:4:4 only).
struct ScalingLists
{
    std::array<std::array<uint8_t, 16>, 6> l4{};
    std::array<std::array<uint8_t, 64>, 6> l8{};
};

struct H264Sps
{
    uint8_t profile_idc = 0;
    uint8_t constraint_flags = 0;  // constraint_set0_flag in the top bit
    uint8_t level_idc = 0;
    uint32_t sps_id = 0;
    uint32_t chroma_format_idc = 1;
    bool separate_colour_plane = false;
    uint32_t bit_depth_luma_minus8 = 0;
    uint32_t bit_depth_chroma_minus8 = 0;
    bool qpprime_y_zero_transform_bypass = false;
    bool scaling_matrix_present = false;
    ScalingLists scaling;  // flat 16 where none is sent
    uint32_t log2_max_frame_num_minus4 = 0;
    uint32_t poc_type = 0;
    uint32_t log2_max_poc_lsb_minus4 = 0;
    bool delta_pic_order_always_zero = false;
    int32_t offset_for_non_ref_pic = 0;
    int32_t offset_for_top_to_bottom_field = 0;
    std::vector<int32_t> offset_for_ref_frame;  // num_ref_frames_in_pic_order_cnt_cycle of them
    uint32_t max_num_ref_frames = 0;
    bool gaps_in_frame_num_allowed = false;
    uint32_t pic_width_in_mbs_minus1 = 0;
    uint32_t pic_height_in_map_units_minus1 = 0;
    bool frame_mbs_only = true;
    bool mb_adaptive_frame_field = false;
    bool direct_8x8_inference = false;
    bool frame_cropping = false;
    uint32_t crop_left = 0, crop_right = 0, crop_top = 0, crop_bottom = 0;  // in crop units
    // VUI's bitstream_restriction: how many pictures may come before one
    // shown earlier; nullopt if the SPS does not say
    std::optional<uint32_t> max_num_reorder_frames;
    std::optional<uint32_t> max_dec_frame_buffering;

    uint32_t max_frame_num() const { return 1u << (log2_max_frame_num_minus4 + 4); }
    uint32_t max_poc_lsb() const { return 1u << (log2_max_poc_lsb_minus4 + 4); }
    uint32_t width_mbs() const { return pic_width_in_mbs_minus1 + 1; }
    uint32_t height_mbs() const { return (pic_height_in_map_units_minus1 + 1) * (frame_mbs_only ? 1 : 2); }
    // the picture shown, after cropping
    uint32_t width() const;
    uint32_t height() const;
};

struct H264Pps
{
    uint32_t pps_id = 0;
    uint32_t sps_id = 0;
    bool entropy_coding_mode = false;  // CABAC
    bool bottom_field_pic_order_in_frame_present = false;
    uint32_t num_slice_groups_minus1 = 0;
    uint32_t num_ref_idx_l0_default_active_minus1 = 0;
    uint32_t num_ref_idx_l1_default_active_minus1 = 0;
    bool weighted_pred = false;
    uint32_t weighted_bipred_idc = 0;
    int32_t pic_init_qp_minus26 = 0;
    int32_t pic_init_qs_minus26 = 0;
    int32_t chroma_qp_index_offset = 0;
    bool deblocking_filter_control_present = false;
    bool constrained_intra_pred = false;
    bool redundant_pic_cnt_present = false;
    bool transform_8x8_mode = false;
    bool scaling_matrix_present = false;
    int32_t second_chroma_qp_index_offset = 0;
    // the lists that apply: the PPS's own, else its SPS's (the fall-backs of
    // table 7-2 applied; parse_pps needs the SPS for them)
    ScalingLists scaling;
};

enum class SliceType : uint8_t { P = 0, B = 1, I = 2, SP = 3, SI = 4 };

struct RefListModification
{
    uint32_t idc = 0;  // modification_of_pic_nums_idc: 0, 1 (short-term), 2 (long-term)
    uint32_t value = 0;  // abs_diff_pic_num_minus1 or long_term_pic_num
};

struct Mmco
{
    uint32_t op = 0;  // memory_management_control_operation 1..6
    uint32_t difference_of_pic_nums_minus1 = 0;
    uint32_t long_term_pic_num = 0;
    uint32_t long_term_frame_idx = 0;
    uint32_t max_long_term_frame_idx_plus1 = 0;
};

struct PredWeights
{
    uint32_t luma_log2_denom = 0;
    uint32_t chroma_log2_denom = 0;
    // per reference index of each list; the defaults where none is sent
    // (weight 2^denom, offset 0), flags as sent
    struct Entry
    {
        bool luma_flag = false;
        int16_t luma_weight = 0, luma_offset = 0;
        bool chroma_flag = false;
        int16_t chroma_weight[2] = {}, chroma_offset[2] = {};
    };
    std::vector<Entry> l[2];
};

struct H264SliceHeader
{
    uint8_t nal_ref_idc = 0;
    uint8_t nal_unit_type = 0;
    uint32_t first_mb_in_slice = 0;
    SliceType slice_type = SliceType::I;
    uint32_t pps_id = 0;
    uint32_t frame_num = 0;
    bool field_pic = false;
    bool bottom_field = false;
    uint32_t idr_pic_id = 0;
    uint32_t poc_lsb = 0;
    int32_t delta_poc_bottom = 0;
    int32_t delta_poc[2] = {};
    uint32_t redundant_pic_cnt = 0;
    bool direct_spatial_mv_pred = false;
    uint32_t num_ref_idx_active_minus1[2] = {};  // the PPS's defaults unless overridden
    std::vector<RefListModification> mods[2];
    bool weights_present = false;
    PredWeights weights;
    // dec_ref_pic_marking
    bool no_output_of_prior_pics = false;
    bool long_term_reference = false;
    bool adaptive_marking = false;
    std::vector<Mmco> mmcos;
    uint32_t cabac_init_idc = 0;
    int32_t slice_qp_delta = 0;
    uint32_t disable_deblocking_filter_idc = 0;
    int32_t slice_alpha_c0_offset_div2 = 0;
    int32_t slice_beta_offset_div2 = 0;
    // where the slice data starts: bits from the start of the unit (its
    // header byte included) in the unescaped RBSP, as VA-API's
    // slice_data_bit_offset (the drivers count the emulation prevention
    // bytes themselves)
    uint32_t header_bits = 0;

    bool idr() const { return nal_unit_type == 5; }
    bool is_b() const { return slice_type == SliceType::B; }
    bool is_p() const { return slice_type == SliceType::P || slice_type == SliceType::SP; }
    bool is_intra() const { return slice_type == SliceType::I || slice_type == SliceType::SI; }
};

// Each takes the unit as split_annexb gives it (header byte first, emulation
// prevention bytes in); nullopt if it is cut short, malformed, or out of the
// ranges [H.264] allows.
std::optional<H264Sps> parse_sps(ByteView unit);
std::optional<H264Pps> parse_pps(ByteView unit, const H264Sps& sps);
// The PPS's sps_id, to find the SPS parse_pps needs.
std::optional<uint32_t> pps_sps_id(ByteView unit);
// The PPS's pps_id, to find the PPS (and through it the SPS) a slice needs.
std::optional<uint32_t> slice_pps_id(ByteView unit);
std::optional<H264SliceHeader> parse_slice_header(ByteView unit, const H264Sps& sps, const H264Pps& pps);

}  // namespace urdpc
