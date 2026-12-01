// SPDX-License-Identifier: GPL-3.0-or-later
// RDP core PDUs above MCS: security header, Client Info, licensing,
// capability exchange, connection finalization, share data PDUs and static
// virtual channel chunking ([MS-RDPBCGR] 2.2.1.11 - 2.2.1.22, 2.2.6).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

// ---- security header (TLS: basic header only, no encryption) ----

enum : uint16_t {
    kSecInfoPkt = 0x0040,
    kSecLicensePkt = 0x0080,
};

struct ClientInfo
{
    std::string domain;
    std::string user;
    std::string password;
    std::string alternate_shell;
    std::string working_dir;
    std::string client_address = "0.0.0.0";
    std::string client_dir = "C:\\Windows\\System32\\mstscax.dll";
    uint32_t performance_flags = 0x00000080;  // PERF_ENABLE_FONT_SMOOTHING
    bool autologon = true;
    bool audio = false;  // the client plays the sound (else INFO_NOAUDIOPLAYBACK)
};
// Client Info PDU with its basic security header (MCS user data).
Bytes client_info_pdu(const ClientInfo& info);

// ---- licensing ----

enum class LicenseResult {
    Valid,       // STATUS_VALID_CLIENT: licensing is done
    Unsupported, // the server wants a real license exchange
    Invalid,     // malformed PDU
};
// Parses a licensing PDU including the security header.
LicenseResult parse_license_pdu(ByteView pdu, uint8_t* msg_type = nullptr);

// ---- share control / data ----

enum : uint16_t {
    kPduDemandActive = 0x1,
    kPduConfirmActive = 0x3,
    kPduDeactivateAll = 0x6,
    kPduData = 0x7,
    kPduServerRedirect = 0xA,
};

enum : uint8_t {
    kData2Update = 2,
    kData2Control = 20,
    kData2Pointer = 27,
    kData2Input = 28,
    kData2Synchronize = 31,
    kData2RefreshRect = 33,
    kData2SuppressOutput = 35,
    kData2Shutdown = 36,
    kData2ShutdownDenied = 37,
    kData2SaveSessionInfo = 38,
    kData2FontList = 39,
    kData2FontMap = 40,
    kData2SetKeyboardIndicators = 41,
    kData2SetErrorInfo = 47,
    kData2StatusInfo = 54,
    kData2MonitorLayout = 55,
};

struct ShareControl
{
    uint16_t type = 0;    // low 4 bits of pduType
    uint16_t source = 0;
    ByteView body;        // after the share control header
};
// One PDU may contain several share control PDUs back to back.
bool parse_share_control(Reader& r, ShareControl* out);

struct ShareData
{
    uint32_t share_id = 0;
    uint8_t type2 = 0;
    uint8_t compression = 0;
    ByteView body;
};
bool parse_share_data(ByteView body, ShareData* out);

// ---- capabilities ----

struct DemandActive
{
    uint32_t share_id = 0;
    uint16_t source = 0;
    // selected server capabilities
    uint16_t desktop_width = 0;
    uint16_t desktop_height = 0;
    uint16_t general_extra_flags = 0;
    uint16_t input_flags = 0;
    uint32_t vc_chunk_size = 1600;
    uint32_t multifrag_max = 0;
    uint16_t large_pointer_flags = 0;
    uint32_t surface_cmd_flags = 0;
    uint16_t pointer_cache_size = 0;
    bool has_frame_ack = false;
    std::vector<uint16_t> capability_types;
};
std::optional<DemandActive> parse_demand_active(ByteView body);

struct ClientCapabilities
{
    uint16_t width = 1920;
    uint16_t height = 1080;
    uint32_t keyboard_layout = 0x409;
    uint32_t multifrag_max = 8 * 1024 * 1024;
    uint32_t vc_chunk_size = 16256;
};
// Confirm Active PDU (share control header included).
Bytes confirm_active_pdu(const DemandActive& demand, uint16_t user_id,
                         const ClientCapabilities& caps);

// ---- finalization and data PDUs (share control header included) ----

Bytes share_data_pdu(uint32_t share_id, uint16_t user_id, uint8_t type2, ByteView body);
Bytes synchronize_pdu(uint32_t share_id, uint16_t user_id, uint16_t target);
Bytes control_pdu(uint32_t share_id, uint16_t user_id, uint16_t action);
Bytes font_list_pdu(uint32_t share_id, uint16_t user_id);
Bytes refresh_rect_pdu(uint32_t share_id, uint16_t user_id, uint16_t left, uint16_t top,
                       uint16_t right, uint16_t bottom);
Bytes suppress_output_pdu(uint32_t share_id, uint16_t user_id, bool allow, uint16_t width,
                          uint16_t height);

enum : uint16_t {
    kCtrlRequestControl = 1,
    kCtrlGrantedControl = 2,
    kCtrlDetach = 3,
    kCtrlCooperate = 4,
};

// ---- static virtual channels ----

enum : uint32_t {
    kChannelFlagFirst = 0x01,
    kChannelFlagLast = 0x02,
    kChannelFlagShowProtocol = 0x10,
};

// Splits a channel message into chunks of at most chunk_size bytes, each
// with its CHANNEL_PDU_HEADER.
// What a Set Error Info code ([MS-RDPBCGR] 2.2.5.1.1) means, for the
// codes that end a session normally; empty for others.
std::string error_info_text(uint32_t code);

std::vector<Bytes> channel_chunks(ByteView message, uint32_t chunk_size, uint32_t extra_flags = 0);

// Reassembles chunks into messages.
class ChannelAssembler
{
public:
    explicit ChannelAssembler(size_t max_message = 64 * 1024 * 1024) : max_(max_message) {}
    enum class Result { Incomplete, Complete, Error };
    // On Complete, *message holds the whole message until the next call.
    Result push(ByteView chunk, ByteView* message);

private:
    size_t max_;
    size_t expected_ = 0;
    bool active_ = false;
    Bytes buf_;
};

}  // namespace urdpc
