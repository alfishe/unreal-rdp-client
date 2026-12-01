// SPDX-License-Identifier: GPL-3.0-or-later
#include "codec/h264.h"

#include <cstring>

namespace urdpc {

std::vector<ByteView> split_annexb(ByteView in)
{
    std::vector<ByteView> units;
    const size_t n = in.size();
    size_t start = SIZE_MAX;  // first byte of the current unit
    size_t i = 0;
    auto finish = [&](size_t end) {
        if (start == SIZE_MAX)
            return;
        while (end > start && in[end - 1] == 0)  // trailing_zero_8bits and the 4th start code byte
            end--;
        if (end > start)
            units.push_back(in.subspan(start, end - start));
    };
    // a start code 00 00 01 found by its 01 (memchr: vector compares; coded slices have a 01
    // byte every 256 or so), then the two zeros before it
    const uint8_t* base = in.data();
    i = 2;
    while (i < n) {
        const void* p = std::memchr(base + i, 1, n - i);
        if (!p)
            break;
        i = static_cast<size_t>(static_cast<const uint8_t*>(p) - base);
        if (base[i - 1] == 0 && base[i - 2] == 0) {
            finish(i - 2);
            start = i + 1;
            i += 3;  // the next start code begins at start or later: its 01 two further
        } else {
            i++;
        }
    }
    finish(n);
    return units;
}

bool annexb_to_avcc(ByteView in, AvccAccessUnit* out)
{
    *out = {};
    const auto units = split_annexb(in);
    if (units.empty())
        return false;
    size_t total = 0;
    for (const auto& u : units)
        total += 4 + u.size();
    out->data.reserve(total);
    for (const auto& u : units) {
        switch (u[0] & 0x1F) {
        case kNalSps:
            out->sps = u;
            continue;
        case kNalPps:
            out->pps = u;
            continue;
        case kNalAud:
            continue;
        case kNalIdr:
            out->idr = true;
            break;
        default:
            break;
        }
        const auto len = static_cast<uint32_t>(u.size());
        out->data.push_back(static_cast<uint8_t>(len >> 24));
        out->data.push_back(static_cast<uint8_t>(len >> 16));
        out->data.push_back(static_cast<uint8_t>(len >> 8));
        out->data.push_back(static_cast<uint8_t>(len));
        out->data.insert(out->data.end(), u.begin(), u.end());
    }
    return true;
}

namespace {

// The RBSP of a unit: emulation prevention bytes (00 00 03) taken out.
Bytes unescape(ByteView in)
{
    Bytes out;
    out.reserve(in.size());
    int zeros = 0;
    for (const uint8_t b : in) {
        if (zeros >= 2 && b == 3) {
            zeros = 0;
            continue;
        }
        zeros = b == 0 ? zeros + 1 : 0;
        out.push_back(b);
    }
    return out;
}

// The other way: 03 before any 00, 01, 02 or 03 that follows 00 00.
Bytes escape(ByteView rbsp)
{
    Bytes out;
    out.reserve(rbsp.size() + rbsp.size() / 64 + 1);
    int zeros = 0;
    for (const uint8_t b : rbsp) {
        if (zeros >= 2 && b <= 3) {
            out.push_back(3);
            zeros = 0;
        }
        zeros = b == 0 ? zeros + 1 : 0;
        out.push_back(b);
    }
    return out;
}

// Bits of an RBSP. Reads past the end give zeros and set `bad`.
class BitReader
{
public:
    explicit BitReader(const Bytes& d) : d_(d) {}
    bool bad = false;
    size_t pos = 0;  // in bits

    uint32_t bit()
    {
        if (pos >= d_.size() * 8) {
            bad = true;
            return 0;
        }
        const uint32_t b = (d_[pos / 8] >> (7 - pos % 8)) & 1;
        pos++;
        return b;
    }
    uint32_t bits(int n)
    {
        uint32_t v = 0;
        while (n-- > 0)
            v = v << 1 | bit();
        return v;
    }
    // ue(v), at most 32 bits of value; longer codes are malformed
    uint32_t ue()
    {
        int zeros = 0;
        while (!bit()) {
            if (bad || ++zeros > 31) {
                bad = true;
                return 0;
            }
        }
        return static_cast<uint32_t>((uint64_t{1} << zeros) - 1 + bits(zeros));
    }
    // se(v); 64 bits: the codes of ue() up to 2^32 - 2 map to +-2^31
    int64_t se()
    {
        const int64_t k = ue();
        return k & 1 ? k / 2 + 1 : -(k / 2);
    }

private:
    const Bytes& d_;
};

void skip_scaling_list(BitReader& r, int size)
{
    int64_t last = 8;
    int64_t next = 8;
    for (int j = 0; j < size && !r.bad; j++) {
        if (next != 0)
            next = ((last + r.se()) % 256 + 256) % 256;  // delta_scale is -128..127 when valid
        last = next == 0 ? last : next;
    }
}

// Where the range is said in an SPS's RBSP (header byte excluded), as bit
// positions.
struct VuiPos
{
    size_t vui_flag = 0;     // vui_parameters_present_flag
    bool vui = false;
    size_t signal_flag = 0;  // video_signal_type_present_flag, if vui
    bool signal = false;
    size_t full_flag = 0;    // video_full_range_flag, if signal
};

// [H.264] 7.3.2.1.1 seq_parameter_set_data up to E.1.1's video_signal_type.
std::optional<VuiPos> locate(const Bytes& rbsp)
{
    BitReader r(rbsp);
    VuiPos v;
    const uint32_t profile = r.bits(8);
    r.bits(16);  // constraint flags, level_idc
    r.ue();      // seq_parameter_set_id
    switch (profile) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139:
    case 134: case 135: {
        const uint32_t chroma = r.ue();
        if (chroma == 3)
            r.bit();  // separate_colour_plane_flag
        r.ue();       // bit_depth_luma_minus8
        r.ue();       // bit_depth_chroma_minus8
        r.bit();      // qpprime_y_zero_transform_bypass_flag
        if (r.bit())  // seq_scaling_matrix_present_flag
            for (int i = 0; i < (chroma != 3 ? 8 : 12) && !r.bad; i++)
                if (r.bit())
                    skip_scaling_list(r, i < 6 ? 16 : 64);
        break;
    }
    default:
        break;
    }
    r.ue();  // log2_max_frame_num_minus4
    const uint32_t poc_type = r.ue();
    if (poc_type == 0) {
        r.ue();  // log2_max_pic_order_cnt_lsb_minus4
    } else if (poc_type == 1) {
        r.bit();  // delta_pic_order_always_zero_flag
        r.se();   // offset_for_non_ref_pic
        r.se();   // offset_for_top_to_bottom_field
        const uint32_t cycle = r.ue();
        if (cycle > 255)
            return std::nullopt;
        for (uint32_t i = 0; i < cycle && !r.bad; i++)
            r.se();
    }
    r.ue();   // max_num_ref_frames
    r.bit();  // gaps_in_frame_num_value_allowed_flag
    r.ue();   // pic_width_in_mbs_minus1
    r.ue();   // pic_height_in_map_units_minus1
    if (!r.bit())  // frame_mbs_only_flag
        r.bit();   // mb_adaptive_frame_field_flag
    r.bit();       // direct_8x8_inference_flag
    if (r.bit())   // frame_cropping_flag
        for (int i = 0; i < 4; i++)
            r.ue();
    v.vui_flag = r.pos;
    v.vui = r.bit();
    if (v.vui) {
        if (r.bit() && r.bits(8) == 255)  // aspect_ratio_info_present_flag, aspect_ratio_idc: Extended_SAR
            r.bits(32);                   // sar_width, sar_height
        if (r.bit())                      // overscan_info_present_flag
            r.bit();                      // overscan_appropriate_flag
        v.signal_flag = r.pos;
        v.signal = r.bit();
        if (v.signal) {
            r.bits(3);  // video_format
            v.full_flag = r.pos;
            r.bit();
        }
    }
    if (r.bad)
        return std::nullopt;
    return v;
}

bool get_bit(const Bytes& d, size_t i) { return (d[i / 8] >> (7 - i % 8)) & 1; }

}  // namespace

std::optional<bool> sps_full_range(ByteView sps)
{
    if (sps.empty() || (sps[0] & 0x1F) != kNalSps)
        return std::nullopt;
    const Bytes rbsp = unescape(sps.subspan(1));
    const auto v = locate(rbsp);
    if (!v || !v->signal)
        return std::nullopt;
    return get_bit(rbsp, v->full_flag);
}

std::optional<uint8_t> sps_matrix(ByteView sps)
{
    if (sps.empty() || (sps[0] & 0x1F) != kNalSps)
        return std::nullopt;
    const Bytes rbsp = unescape(sps.subspan(1));
    const auto v = locate(rbsp);
    if (!v || !v->signal)
        return std::nullopt;
    BitReader r(rbsp);
    r.pos = v->full_flag + 1;
    if (!r.bit())  // colour_description_present_flag
        return std::nullopt;
    r.bits(16);  // colour_primaries, transfer_characteristics
    const uint32_t m = r.bits(8);
    if (r.bad)
        return std::nullopt;
    return static_cast<uint8_t>(m);
}

std::vector<Bytes> split_access_units(ByteView in)
{
    std::vector<Bytes> aus;
    bool slices = false;  // the access unit being built has slices
    for (const ByteView u : split_annexb(in)) {
        const uint8_t type = u[0] & 0x1F;
        const bool vcl = type == kNalSlice || type == kNalIdr;
        // first_mb_in_slice is ue(v): 0 is the single bit 1
        const bool starts_picture = vcl && u.size() > 1 && (u[1] & 0x80) != 0;
        const bool before_picture = type == kNalAud || type == kNalSps || type == kNalPps || type == kNalSei ||
                                    (type >= 14 && type <= 18);
        if (aus.empty() || type == kNalAud || (slices && (before_picture || starts_picture))) {
            aus.emplace_back();
            slices = false;
        }
        static constexpr uint8_t kStart[4] = {0, 0, 0, 1};
        aus.back().insert(aus.back().end(), kStart, kStart + 4);
        aus.back().insert(aus.back().end(), u.begin(), u.end());
        slices = slices || vcl;
    }
    return aus;
}

namespace {

void put_bits(std::vector<bool>* b, size_t at, uint32_t v, int n)
{
    for (int i = 0; i < n; i++)
        (*b)[at + static_cast<size_t>(i)] = (v >> (n - 1 - i)) & 1;
}

void push_bits(std::vector<bool>* b, uint32_t v, int n)
{
    for (int i = n - 1; i >= 0; i--)
        b->push_back((v >> i) & 1);
}

// sps_with_full_range, and the colour description where `matrix` is given
// `remove` bits at `at` replaced by `bits`. Not vector<bool>::insert/erase:
// libc++'s unaligned bit copy in them shifts by 64 (LLVM 23, found by
// fuzz_h264 under UBSan), undefined and on arm64 a wrong mask.
void splice_bits(std::vector<bool>* b, size_t at, size_t remove, const std::vector<bool>& bits)
{
    std::vector<bool> out;
    out.reserve(b->size() - remove + bits.size() + 32);
    for (size_t i = 0; i < at; i++)
        out.push_back((*b)[i]);
    for (const bool x : bits)
        out.push_back(x);
    for (size_t i = at + remove; i < b->size(); i++)
        out.push_back((*b)[i]);
    b->swap(out);
}

Bytes rewrite_signal(ByteView sps, bool full, std::optional<uint8_t> matrix)
{
    if (sps.empty() || (sps[0] & 0x1F) != kNalSps)
        return {};
    const Bytes rbsp = unescape(sps.subspan(1));
    const auto v = locate(rbsp);
    if (!v)
        return {};
    // the bits before rbsp_stop_one_bit
    size_t end = rbsp.size() * 8;
    while (end > 0 && !get_bit(rbsp, end - 1))
        end--;
    if (end == 0)
        return {};
    end--;
    std::vector<bool> b;
    b.reserve(end + 32);
    for (size_t i = 0; i < end; i++)
        b.push_back(get_bit(rbsp, i));
    // video_signal_type_present_flag 1, video_format 5 (unspecified), the
    // range, the colour description if asked for
    std::vector<bool> colour;  // primaries 2, transfer 2, the matrix
    if (matrix) {
        push_bits(&colour, 2, 8);
        push_bits(&colour, 2, 8);
        push_bits(&colour, *matrix, 8);
    }
    std::vector<bool> signal{true, true, false, true, full, matrix.has_value()};
    splice_bits(&signal, signal.size(), 0, colour);
    if (v->signal) {
        if (v->full_flag >= end)
            return {};
        b[v->full_flag] = full;
        if (matrix) {
            const size_t flag = v->full_flag + 1;  // colour_description_present_flag
            if (flag >= end)
                return {};
            if (b[flag]) {
                if (flag + 24 >= end)
                    return {};
                put_bits(&b, flag + 1, 2, 8);
                put_bits(&b, flag + 9, 2, 8);
                put_bits(&b, flag + 17, *matrix, 8);
            } else {
                b[flag] = true;
                splice_bits(&b, flag + 1, 0, colour);
            }
        }
    } else if (v->vui) {
        if (v->signal_flag >= end)
            return {};
        splice_bits(&b, v->signal_flag, 1, signal);
    } else {
        if (v->vui_flag + 1 != end)  // the VUI flag is the SPS's last field
            return {};
        b[v->vui_flag] = true;
        b.push_back(false);  // aspect_ratio_info_present_flag
        b.push_back(false);  // overscan_info_present_flag
        splice_bits(&b, b.size(), 0, signal);
        // chroma_loc_info, timing_info, nal_hrd, vcl_hrd, pic_struct,
        // bitstream_restriction: none
        for (int i = 0; i < 6; i++)
            b.push_back(false);
    }
    b.push_back(true);  // rbsp_stop_one_bit
    while (b.size() % 8)
        b.push_back(false);
    Bytes out(b.size() / 8, 0);
    for (size_t i = 0; i < b.size(); i++)
        if (b[i])
            out[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
    Bytes nal{sps[0]};
    const Bytes esc = escape(out);
    nal.insert(nal.end(), esc.begin(), esc.end());
    return nal;
}

}  // namespace

Bytes sps_with_full_range(ByteView sps, bool full)
{
    return rewrite_signal(sps, full, std::nullopt);
}

Bytes sps_with_signal(ByteView sps, bool full, uint8_t matrix)
{
    return rewrite_signal(sps, full, matrix);
}

}  // namespace urdpc
