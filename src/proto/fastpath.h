// SPDX-License-Identifier: GPL-3.0-or-later
// Fast-path output updates and input events ([MS-RDPBCGR] 2.2.8.1.2,
// 2.2.9.1.2), and the pointer update payloads they share with the slow
// path (2.2.9.1.1.4).
#pragma once

#include <cstdint>
#include <optional>
#include <variant>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

enum : uint8_t {
    kFpUpdateOrders = 0x0,
    kFpUpdateBitmap = 0x1,
    kFpUpdatePalette = 0x2,
    kFpUpdateSynchronize = 0x3,
    kFpUpdateSurfCmds = 0x4,
    kFpUpdatePtrNull = 0x5,
    kFpUpdatePtrDefault = 0x6,
    kFpUpdatePtrPosition = 0x8,
    kFpUpdateColor = 0x9,
    kFpUpdateCached = 0xA,
    kFpUpdatePointer = 0xB,
    kFpUpdateLargePointer = 0xC,
};

struct FastPathUpdate
{
    uint8_t code = 0;
    ByteView data;  // reassembled if fragmented
};

// Parses fast-path output PDUs (TLS: no encryption), reassembling
// fragmented updates across PDUs.
class FastPathParser
{
public:
    explicit FastPathParser(size_t max_update = 16 * 1024 * 1024) : max_(max_update) {}
    // Appends the updates of one PDU to *out. Views stay valid until the
    // next call. Returns false on malformed input or unsupported features
    // (encryption, bulk compression).
    bool parse(ByteView pdu, std::vector<FastPathUpdate>* out);

private:
    size_t max_;
    Bytes frag_;
    uint8_t frag_code_ = 0;
    bool in_frag_ = false;
    std::vector<Bytes> keep_;  // completed fragmented updates of the current PDU
};

// Pointer shapes as the server sends them.
struct PointerShape
{
    uint16_t cache_index = 0;
    uint16_t hot_x = 0;
    uint16_t hot_y = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t xor_bpp = 24;
    ByteView xor_mask;
    ByteView and_mask;
};
// TS_COLORPOINTERATTRIBUTE (xor_bpp 24 for the plain color update).
std::optional<PointerShape> parse_color_pointer(ByteView data, uint16_t xor_bpp);
// TS_POINTERATTRIBUTE: xorBpp + color pointer.
std::optional<PointerShape> parse_new_pointer(ByteView data);
// TS_LARGEPOINTERATTRIBUTE.
std::optional<PointerShape> parse_large_pointer(ByteView data);

// Decodes a pointer shape into top-down premultiplied BGRA (width*height*4).
// Returns false on inconsistent masks.
bool decode_pointer(const PointerShape& p, std::vector<uint8_t>* bgra);

// ---- input ----

enum : uint8_t {
    kKbdRelease = 0x01,
    kKbdExtended = 0x02,
    kKbdExtended1 = 0x04,
};
enum : uint16_t {
    kPtrMove = 0x0800,
    kPtrDown = 0x8000,
    kPtrButton1 = 0x1000,
    kPtrButton2 = 0x2000,
    kPtrButton3 = 0x4000,
    kPtrWheel = 0x0200,
    kPtrHWheel = 0x0400,
    kPtrWheelNegative = 0x0100,
    kPtrXDown = 0x8000,
    kPtrXButton1 = 0x0001,
    kPtrXButton2 = 0x0002,
};

struct InputEvent
{
    enum class Kind : uint8_t { Scancode, Unicode, Mouse, MouseX, Sync, QoeTimestamp };
    Kind kind{};
    uint8_t flags = 0;     // keyboard flags / sync toggle flags
    uint16_t code = 0;     // scancode or UTF-16 unit
    uint16_t pointer_flags = 0;
    uint16_t x = 0;
    uint16_t y = 0;
    uint32_t timestamp = 0;
};
// One fast-path input PDU carrying the events (at most 255).
Bytes fastpath_input_pdu(const std::vector<InputEvent>& events);

}  // namespace urdpc
