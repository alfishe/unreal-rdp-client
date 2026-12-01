// SPDX-License-Identifier: GPL-3.0-or-later
// H.264 bitstream helpers for the platform decoders: Annex B (start codes,
// what RDP carries) to AVCC (length prefixes, what VideoToolbox and
// MediaCodec-style APIs take), with the parameter sets taken out.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

enum : uint8_t {
    kNalSlice = 1,
    kNalIdr = 5,
    kNalSei = 6,
    kNalSps = 7,
    kNalPps = 8,
    kNalAud = 9,
};

// Splits an Annex B stream at its start codes (3 or 4 bytes). Trailing zero
// bytes of each unit are dropped; empty units are skipped. The views point
// into `in`.
std::vector<ByteView> split_annexb(ByteView in);

// An Annex B stream (a file, not RDP's frames, which are one access unit
// each) cut into access units, each with 4-byte start codes. One starts at a
// delimiter, at a parameter set or SEI after a picture's slices, and at a
// slice that begins a picture (first_mb_in_slice 0) after slices.
std::vector<Bytes> split_access_units(ByteView in);

struct AvccAccessUnit
{
    Bytes data;      // every unit except parameter sets and delimiters, 4-byte big-endian lengths
    ByteView sps;    // the last SPS and PPS seen, empty if none; views into the input
    ByteView pps;
    bool idr = false;
};

// False if the input holds no units at all.
bool annexb_to_avcc(ByteView in, AvccAccessUnit* out);

// The video_full_range_flag of an SPS unit (with its NAL header byte, as
// split_annexb gives it): nullopt if the SPS has no video signal type, or is
// cut short or malformed before it.
std::optional<bool> sps_full_range(ByteView sps);

// The matrix_coefficients of an SPS's colour description ([H.264] table
// E-5: 1 BT.709, 5 and 6 BT.601, 2 unspecified, ...): nullopt if the SPS has
// none, or is cut short or malformed before it.
std::optional<uint8_t> sps_matrix(ByteView sps);

// The SPS with its video_full_range_flag set to `full`: changed where the SPS
// has one, a video signal type added to its VUI where it has none, a VUI
// added where it has none; every other field as it was. Empty if the SPS is
// cut short or malformed.
Bytes sps_with_full_range(ByteView sps, bool full);

// The same, and a colour description of only `matrix` (colour_primaries and
// transfer_characteristics 2, unspecified): set where the SPS has one, added
// where it has none. A decoder that tags its pictures from the SPS then
// tags only the matrix.
Bytes sps_with_signal(ByteView sps, bool full, uint8_t matrix);

}  // namespace urdpc
