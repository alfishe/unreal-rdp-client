// SPDX-License-Identifier: GPL-3.0-or-later
// Graphics pipeline PDUs, client side ([MS-RDPEGFX] 2.2.2).
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

constexpr const char* kGfxChannelName = "Microsoft::Windows::RDS::Graphics";

enum : uint16_t {
    kGfxWireToSurface1 = 0x01,
    kGfxWireToSurface2 = 0x02,
    kGfxDeleteEncodingContext = 0x03,
    kGfxSolidFill = 0x04,
    kGfxSurfaceToSurface = 0x05,
    kGfxSurfaceToCache = 0x06,
    kGfxCacheToSurface = 0x07,
    kGfxEvictCacheEntry = 0x08,
    kGfxCreateSurface = 0x09,
    kGfxDeleteSurface = 0x0A,
    kGfxStartFrame = 0x0B,
    kGfxEndFrame = 0x0C,
    kGfxFrameAcknowledge = 0x0D,
    kGfxResetGraphics = 0x0E,
    kGfxMapSurfaceToOutput = 0x0F,
    kGfxCacheImportOffer = 0x10,
    kGfxCacheImportReply = 0x11,
    kGfxCapsAdvertise = 0x12,
    kGfxCapsConfirm = 0x13,
    kGfxMapSurfaceToWindow = 0x15,
    kGfxQoeFrameAcknowledge = 0x16,
    kGfxMapSurfaceToScaledOutput = 0x17,
    kGfxMapSurfaceToScaledWindow = 0x18,
};

enum : uint16_t {
    kCodecUncompressed = 0x0000,
    kCodecCaVideo = 0x0003,  // RemoteFX
    kCodecClearCodec = 0x0008,
    kCodecPlanar = 0x000A,
    kCodecAvc420 = 0x000B,
    kCodecAlpha = 0x000C,
    kCodecAvc444 = 0x000E,
    kCodecAvc444v2 = 0x000F,
    kCodecProgressive = 0x0009,
};

enum : uint32_t {
    kGfxCapVersion8 = 0x00080004,
    kGfxCapVersion81 = 0x00080105,
    kGfxCapVersion10 = 0x000A0002,
    kGfxCapVersion101 = 0x000A0100,
    kGfxCapVersion102 = 0x000A0200,
    kGfxCapVersion103 = 0x000A0301,
    kGfxCapVersion104 = 0x000A0400,
    kGfxCapVersion105 = 0x000A0502,
    kGfxCapVersion106 = 0x000A0600,
    kGfxCapVersion107 = 0x000A0701,
};

enum : uint32_t {
    kGfxCapsThinClient = 0x01,
    kGfxCapsSmallCache = 0x02,
    kGfxCapsAvc420Enabled = 0x10,  // version 8.1
    kGfxCapsAvcDisabled = 0x20,    // version 10.x
    kGfxCapsAvcThinClient = 0x40,
    kGfxCapsScaledMapDisabled = 0x80,
};

struct GfxCapSet
{
    uint32_t version = 0;
    uint32_t flags = 0;
};

constexpr uint32_t kSuspendFrameAcknowledgement = 0xFFFFFFFF;

struct GfxRect
{
    uint16_t left = 0;
    uint16_t top = 0;
    uint16_t right = 0;   // exclusive
    uint16_t bottom = 0;  // exclusive
};

struct GfxPdu
{
    uint16_t cmd = 0;
    ByteView body;  // after RDPGFX_HEADER
};
// Splits decompressed channel data into PDUs. False on a malformed header.
bool split_gfx_pdus(ByteView data, std::vector<GfxPdu>* out);

struct GfxWireToSurface1
{
    uint16_t surface = 0;
    uint16_t codec = 0;
    uint8_t pixel_format = 0;
    GfxRect dest;
    ByteView bitmap;
};
std::optional<GfxWireToSurface1> parse_wire_to_surface1(ByteView body);

struct GfxWireToSurface2
{
    uint16_t surface = 0;
    uint16_t codec = 0;
    uint32_t context = 0;
    uint8_t pixel_format = 0;
    ByteView bitmap;
};
std::optional<GfxWireToSurface2> parse_wire_to_surface2(ByteView body);

struct Avc420Region
{
    GfxRect rect;
    uint8_t qp = 0;
    uint8_t quality = 0;
};
struct Avc420
{
    std::vector<Avc420Region> regions;
    ByteView bitstream;  // H.264 Annex B
};
std::optional<Avc420> parse_avc420(ByteView bitmap);

struct Avc444
{
    uint8_t lc = 0;      // 0: both, 1: luma only, 2: chroma only
    Avc420 stream1;
    std::optional<Avc420> stream2;
};
std::optional<Avc444> parse_avc444(ByteView bitmap);

struct GfxCreateSurface
{
    uint16_t surface = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t pixel_format = 0;
};
std::optional<GfxCreateSurface> parse_create_surface(ByteView body);

struct GfxMapSurfaceToOutput
{
    uint16_t surface = 0;
    uint32_t x = 0;
    uint32_t y = 0;
};
std::optional<GfxMapSurfaceToOutput> parse_map_surface_to_output(ByteView body);

struct GfxMapSurfaceToScaledOutput
{
    uint16_t surface = 0;
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t target_width = 0;
    uint32_t target_height = 0;
};
std::optional<GfxMapSurfaceToScaledOutput> parse_map_surface_to_scaled_output(ByteView body);

struct GfxMonitor
{
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
    uint32_t flags = 0;
};
struct GfxResetGraphics
{
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<GfxMonitor> monitors;
};
std::optional<GfxResetGraphics> parse_reset_graphics(ByteView body);

struct GfxFrameMarker
{
    uint32_t timestamp = 0;  // start frame only
    uint32_t frame_id = 0;
};
std::optional<GfxFrameMarker> parse_start_frame(ByteView body);
std::optional<GfxFrameMarker> parse_end_frame(ByteView body);

struct GfxSolidFill
{
    uint16_t surface = 0;
    uint32_t bgra = 0;
    std::vector<GfxRect> rects;
};
std::optional<GfxSolidFill> parse_solid_fill(ByteView body);

struct GfxSurfaceToSurface
{
    uint16_t src = 0;
    uint16_t dst = 0;
    GfxRect rect;
    std::vector<std::pair<uint16_t, uint16_t>> points;
};
std::optional<GfxSurfaceToSurface> parse_surface_to_surface(ByteView body);

struct GfxSurfaceToCache
{
    uint16_t surface = 0;
    uint64_t key = 0;
    uint16_t slot = 0;
    GfxRect rect;
};
std::optional<GfxSurfaceToCache> parse_surface_to_cache(ByteView body);

struct GfxCacheToSurface
{
    uint16_t slot = 0;
    uint16_t surface = 0;
    std::vector<std::pair<uint16_t, uint16_t>> points;
};
std::optional<GfxCacheToSurface> parse_cache_to_surface(ByteView body);

std::optional<GfxCapSet> parse_caps_confirm(ByteView body);
std::optional<uint16_t> parse_u16_body(ByteView body);  // delete surface, evict cache entry

// client to server (uncompressed, not segmented)
Bytes gfx_caps_advertise(const std::vector<GfxCapSet>& caps);
Bytes gfx_frame_acknowledge(uint32_t queue_depth, uint32_t frame_id, uint32_t total_decoded);
Bytes gfx_qoe_frame_acknowledge(uint32_t frame_id, uint32_t timestamp, uint16_t time_diff_se,
                                uint16_t time_diff_edr);
Bytes gfx_cache_import_offer_empty();

// Capability sets the client offers, newest first. Versions 10 and later
// imply AVC444 unless AVC is disabled altogether (10.1 has no flags at all),
// so a client that decodes AVC420 only offers 8.1 and 8.0.
std::vector<GfxCapSet> default_gfx_caps(bool avc, bool avc444 = true);

}  // namespace urdpc
